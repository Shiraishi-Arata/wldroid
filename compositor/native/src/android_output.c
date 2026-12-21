/*
 * android_output.c — wlroots output implementation for Android
 *
 * Buffers must come from the AHB allocator and are presented zero-copy via
 * ASurfaceTransaction_setBuffer. There is no CPU presentation fallback.
 *
 * Frame pacing uses a wl_event_loop timer that fires every ~16 ms (60 Hz).
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <android/log.h>
#include <android/native_window.h>
#include <android/surface_control.h>
#include <android/hardware_buffer.h>
#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/interfaces/wlr_output.h>
#include <wlr/types/wlr_output.h>
#include <wlr/util/log.h>

#include "android_backend.h"
#include "android_output.h"
#include "ahb_allocator.h"
#include <drm_fourcc.h>

#define LOG_TAG "AndroidOutput"
#define LOGI(...) __android_log_print(ANDROID_LOG_INFO, LOG_TAG, __VA_ARGS__)
#define LOGD(...) __android_log_print(ANDROID_LOG_DEBUG, LOG_TAG, __VA_ARGS__)

/* ------------------------------------------------------------------ */
/* Forward declarations                                                */
/* ------------------------------------------------------------------ */
static bool output_test(struct wlr_output *wlr_output,
                        const struct wlr_output_state *state);
static bool output_commit(struct wlr_output *wlr_output,
                          const struct wlr_output_state *state);
static void output_destroy(struct wlr_output *wlr_output);

static const struct wlr_output_impl output_impl = {
    .set_cursor = NULL,
    .move_cursor = NULL,
    .destroy = output_destroy,
    .test = output_test,
    .commit = output_commit,
    .get_gamma_size = NULL,
    .get_cursor_formats = NULL,
    .get_cursor_sizes = NULL,
    .get_primary_formats = NULL,
};

/* ------------------------------------------------------------------ */
/* Helpers                                                             */
/* ------------------------------------------------------------------ */

static int64_t now_ns(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000000000ll + ts.tv_nsec;
}

/* If SurfaceFlinger stops completing transactions (hidden surface, display
 * off, dead consumer), stop waiting forever and keep rendering. */
#define PRESENT_STALL_NS (250 * 1000000ll)

/* One presented buffer, kept locked until SurfaceFlinger has latched a newer
 * one.  Entries live in android_output.held_buffers, oldest first, and are
 * only ever touched on the compositor event-loop thread. */
struct android_held_buffer {
    struct wl_list link;
    struct wlr_buffer *buffer;
    int64_t presented_ns;
};

/* Runs on an arbitrary thread, possibly after the output is gone: only the
 * ref-counted tracker may be touched here. */
static void present_complete(void *context, ASurfaceTransactionStats *stats) {
    (void)stats;
    struct android_present_tracker *tracker = context;
    atomic_fetch_sub_explicit(&tracker->in_flight, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&tracker->completed, 1, memory_order_relaxed);
    atomic_store_explicit(&tracker->last_complete_ns, now_ns(),
                          memory_order_relaxed);
    if (atomic_fetch_sub_explicit(&tracker->refs, 1, memory_order_acq_rel) == 1) {
        free(tracker);
    }
}

/* Release buffers the display can no longer be reading.  A buffer is safe to
 * release once a newer one has been latched: the queue is FIFO, so pop the
 * oldest entry for every completed transaction.  The newest entry is always
 * kept.  A stalled consumer falls back to releasing entries older than
 * PRESENT_STALL_NS so the swapchain cannot deadlock.  With @all, release
 * everything (detach/destroy). */
static void release_held_buffers(struct android_output *output, bool all) {
    struct android_present_tracker *tracker = output->present_tracker;
    int64_t now = now_ns();

    while (!wl_list_empty(&output->held_buffers)) {
        struct android_held_buffer *held =
            wl_container_of(output->held_buffers.next, held, link);

        if (!all) {
            if (output->held_buffer_count <= 1)
                break;
            bool completed = tracker && atomic_load_explicit(
                &tracker->completed, memory_order_relaxed) > 0;
            bool stalled = now - held->presented_ns >= PRESENT_STALL_NS;
            if (!completed && !stalled)
                break;
            if (completed)
                atomic_fetch_sub_explicit(&tracker->completed, 1,
                                          memory_order_relaxed);
        }

        wl_list_remove(&held->link);
        wlr_buffer_unlock(held->buffer);
        free(held);
        output->held_buffer_count--;
    }

    if (all && tracker) {
        /* Completions still in flight belong to the detached generation; do
         * not let them release buffers of the next one early. */
        atomic_store_explicit(&tracker->completed, 0, memory_order_relaxed);
    }
}

/**
 * Present a buffer from our AHB allocator via ASurfaceTransaction (zero-copy).
 * Returns true on success, false if the path is unavailable.
 */
static bool commit_ahb_surface_control(struct android_output *output,
                                       struct ahb_buffer *abuf, bool track) {
    ASurfaceControl *sc = (ASurfaceControl *)output->surface_control;
    if (!sc) {
        return false;
    }

    ASurfaceTransaction *txn = ASurfaceTransaction_create();
    if (!txn) {
        return false;
    }

    /* Only track when the caller also queued the buffer for release: the
     * completion counter must match the held-buffer list one-to-one. */
    struct android_present_tracker *tracker = track ? output->present_tracker : NULL;
    if (tracker) {
        atomic_fetch_add_explicit(&tracker->refs, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&tracker->in_flight, 1, memory_order_relaxed);
        ASurfaceTransaction_setOnComplete(txn, tracker, present_complete);
    }

    ASurfaceTransaction_setBuffer(txn, sc, abuf->ahb, -1 /* no fence */);
    ASurfaceTransaction_setVisibility(txn, sc,
                                      1 /* ASURFACE_TRANSACTION_VISIBILITY_SHOW */);
    ASurfaceTransaction_apply(txn);
    ASurfaceTransaction_delete(txn);
    return true;
}

/* ------------------------------------------------------------------ */
/* Frame timer                                                         */
/* ------------------------------------------------------------------ */

static int frame_timer_handler(void *data) {
    struct android_output *output = data;
    static int timer_count = 0;

    release_held_buffers(output, false);
    if (++timer_count <= 5 || timer_count % 60 == 0) {
        LOGD("frame_timer_handler #%d: enabled=%d, frame_pending=%d",
             timer_count, output->wlr_output.enabled,
             output->wlr_output.frame_pending);
    }

    /* Pace to SurfaceFlinger: one frame in flight at a time.  Without this the
     * compositor renders every 16 ms into a buffer queue that SF drains at its
     * own rate, dropping and reordering frames (visible flicker). */
    bool ready = true;
    struct android_present_tracker *tracker = output->present_tracker;
    if (tracker) {
        int in_flight = atomic_load_explicit(&tracker->in_flight,
                                             memory_order_relaxed);
        int64_t last = atomic_load_explicit(&tracker->last_complete_ns,
                                           memory_order_relaxed);
        if (in_flight > 0 && now_ns() - last < PRESENT_STALL_NS)
            ready = false;
    }

    if (output->presenting && ready)
        wlr_output_send_frame(&output->wlr_output);
    /* Re-arm only while the output is attached; detach disarms the timer and
     * must not be undone by an in-flight handler. */
    if (output->presenting && output->wlr_output.enabled)
        wl_event_source_timer_update(output->frame_timer, output->frame_delay_ms);
    return 0;
}

/* ------------------------------------------------------------------ */
/* wlr_output_impl                                                     */
/* ------------------------------------------------------------------ */

static bool output_test(struct wlr_output *wlr_output,
                        const struct wlr_output_state *state) {
    (void)wlr_output;
    (void)state;
    /* Accept all state changes. The Android backend handles BUFFER, MODE,
     * and ENABLED in output_commit; other fields (RENDER_FORMAT, DAMAGE,
     * GAMMA_LUT, etc.) are managed by wlroots internally and don't need
     * backend validation. Rejecting unknown bits caused swapchain test
     * failures — wlr_scene_output_build_state sets bits beyond the three
     * we originally accepted. */
    return true;
}

static bool output_commit(struct wlr_output *wlr_output,
                          const struct wlr_output_state *state) {
    struct android_output *output =
        wl_container_of(wlr_output, output, wlr_output);

    if (!output_test(wlr_output, state)) {
        return false;
    }

    /* When the native window is detached (paused), skip buffer presentation
     * but still accept the commit so wlroots state tracking stays consistent. */
    if (!output->native_window) {
        return true;
    }

    static int commit_count = 0;
    if (++commit_count <= 10) {
        LOGI("output_commit #%d: committed=0x%x (enabled=%d, mode=%d, buffer=%d)",
             commit_count,
             state->committed,
             !!(state->committed & WLR_OUTPUT_STATE_ENABLED),
             !!(state->committed & WLR_OUTPUT_STATE_MODE),
             !!(state->committed & WLR_OUTPUT_STATE_BUFFER));
    }

    if (state->committed & WLR_OUTPUT_STATE_BUFFER) {
        struct wlr_buffer *buffer = state->buffer;

        /* wlroots attaches a transparent buffer to light up a re-enabled
         * output.  Presenting it clears the screen for one frame; skip it and
         * keep the last content visible until the real redraw arrives. */
        if (output->skip_next_empty &&
            !(state->committed & WLR_OUTPUT_STATE_DAMAGE)) {
            output->skip_next_empty = false;
            wl_event_source_timer_update(output->frame_timer,
                                        output->frame_delay_ms);
            return true;
        }
        output->skip_next_empty = false;

        /* Keep the presented buffer locked until SurfaceFlinger latches a
         * newer one: releasing it now lets the swapchain reuse it while the
         * display may still be scanning it out (black flash / tearing). */
        struct android_held_buffer *held = malloc(sizeof(*held));
        if (held) {
            held->buffer = wlr_buffer_lock(buffer);
            held->presented_ns = now_ns();
        }

        struct ahb_buffer *abuf = ahb_buffer_try_from_wlr(buffer);
        if (!abuf || !commit_ahb_surface_control(output, abuf, held != NULL)) {
            if (held) {
                wlr_buffer_unlock(held->buffer);
                free(held);
            }
            wlr_log(WLR_ERROR, "Hardware AHB presentation failed");
            return false;
        }

        if (held) {
            wl_list_insert(output->held_buffers.prev, &held->link);
            output->held_buffer_count++;
        }

        static int present_count = 0;
        if (++present_count <= 5 || present_count % 60 == 0) {
            LOGI("Buffer presented #%d: %dx%d (zero_copy)", present_count,
                 buffer->width, buffer->height);
        }

        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        struct wlr_output_event_present event = {
            .output = wlr_output,
            .commit_seq = wlr_output->commit_seq + 1,
            .presented = true,
            .when = now,
            .refresh = output->frame_delay_ms * 1000000,
        };
        wlr_output_send_present(wlr_output, &event);
    }

    if (output->presenting)
        wl_event_source_timer_update(output->frame_timer, output->frame_delay_ms);
    return true;
}

static void output_destroy(struct wlr_output *wlr_output) {
    struct android_output *output =
        wl_container_of(wlr_output, output, wlr_output);

    wl_list_remove(&output->link);

    if (output->frame_timer) {
        wl_event_source_remove(output->frame_timer);
    }

    release_held_buffers(output, true);

    if (output->present_tracker) {
        if (atomic_fetch_sub_explicit(&output->present_tracker->refs, 1,
                                     memory_order_acq_rel) == 1) {
            free(output->present_tracker);
        }
        output->present_tracker = NULL;
    }

    if (output->surface_control) {
        ASurfaceControl_release((ASurfaceControl *)output->surface_control);
    }

    if (output->native_window) {
        ANativeWindow_release(output->native_window);
    }

    /* Destroy the wl_output global, swapchains and remaining addons before
     * the wrapper goes away.  wlr_output_destroy() expects the impl destroy
     * callback to do this. */
    wlr_output_finish(wlr_output);

    free(output);
}

/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

void android_output_detach_window(struct android_output *output) {
    /* Stop presenting first: the disable commit below must not re-arm the
     * frame timer. */
    output->presenting = false;
    wl_event_source_timer_update(output->frame_timer, 0);

    release_held_buffers(output, true);

    /* Disable the wlr_output. */
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, false);
    wlr_output_commit_state(&output->wlr_output, &state);
    wlr_output_state_finish(&state);

    /* Release ASurfaceControl if present. */
    if (output->surface_control) {
        ASurfaceControl_release((ASurfaceControl *)output->surface_control);
        output->surface_control = NULL;
    }

    /* Release ANativeWindow. */
    if (output->native_window) {
        ANativeWindow_release(output->native_window);
        output->native_window = NULL;
    }

    LOGI("Output detached (window released, frame timer disarmed)");
}

void android_output_attach_window(struct android_output *output,
                                  ANativeWindow *window) {
    /* Acquire new window reference. */
    ANativeWindow_acquire(window);
    output->native_window = window;

    /* Recreate ASurfaceControl for zero-copy presentation. */
    output->surface_control =
        ASurfaceControl_createFromWindow(window, "coder-compositor");
    if (!output->surface_control) {
        LOGI("ASurfaceControl unavailable on resume; no buffer can be presented");
    }

    /* Buffers are presented through ASurfaceControl; reconfiguring the
     * SurfaceView producer here destroys its Surface and makes the display
     * blink, so the window geometry is left alone. */

    /* Re-enable the wlr_output. */
    output->presenting = true;
    output->skip_next_empty = true;
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    wlr_output_commit_state(&output->wlr_output, &state);
    wlr_output_state_finish(&state);

    /* Re-arm frame timer. */
    wl_event_source_timer_update(output->frame_timer, output->frame_delay_ms);

    LOGI("Output attached: %dx%d, frame_delay=%dms",
         output->wlr_output.width, output->wlr_output.height,
         output->frame_delay_ms);
}

struct wlr_output *android_output_create(struct android_backend *backend,
                                         ANativeWindow *window) {
    struct android_output *output = calloc(1, sizeof(*output));
    if (!output) {
        wlr_log(WLR_ERROR, "Failed to allocate android_output");
        return NULL;
    }

    int width = ANativeWindow_getWidth(window);
    int height = ANativeWindow_getHeight(window);

    /* Build initial output state with the window's native resolution. */
    struct wlr_output_state initial_state;
    wlr_output_state_init(&initial_state);
    wlr_output_state_set_custom_mode(&initial_state, width, height,
                                     ANDROID_DEFAULT_REFRESH);

    struct wl_event_loop *loop =
        wl_display_get_event_loop(backend->wl_display);

    wlr_output_init(&output->wlr_output, &backend->backend, &output_impl,
                     loop, &initial_state);
    wlr_output_state_finish(&initial_state);

    /* Override the default render format. wlroots defaults to DRM_FORMAT_XRGB8888
     * but Android's AHardwareBuffer only supports ABGR8888 (R8G8B8A8_UNORM) byte
     * order. Without this, every swapchain allocation fails and no frames render. */
    output->wlr_output.render_format = DRM_FORMAT_ABGR8888;
    LOGI("Render format set to DRM_FORMAT_ABGR8888 (0x%08x)", DRM_FORMAT_ABGR8888);

    wlr_output_set_name(&output->wlr_output, "ANDROID-1");

    output->backend = backend;
    output->native_window = window;
    ANativeWindow_acquire(window);  /* Take our own reference */
    /* Frame interval is tunable for experiments: WLDROID_FRAME_MS (default 60 Hz). */
    const char *frame_ms = getenv("WLDROID_FRAME_MS");
    output->frame_delay_ms = frame_ms ? atoi(frame_ms) : (1000 / 60);
    if (output->frame_delay_ms < 1)
        output->frame_delay_ms = 1;
    output->presenting = true;
    wl_list_init(&output->held_buffers);

    output->present_tracker = calloc(1, sizeof(*output->present_tracker));
    if (output->present_tracker) {
        atomic_init(&output->present_tracker->refs, 1);
        atomic_init(&output->present_tracker->in_flight, 0);
        atomic_init(&output->present_tracker->completed, 0);
        atomic_init(&output->present_tracker->last_complete_ns, now_ns());
    }

    /* Try to create an ASurfaceControl for zero-copy buffer presentation. */
    output->surface_control =
        ASurfaceControl_createFromWindow(window, "coder-compositor");
    if (!output->surface_control) {
        LOGI("ASurfaceControl unavailable for this window; presentation will "
             "fail until it is recreated");
    }

    /* Frame timer — fires once per frame interval. */
    output->frame_timer =
        wl_event_loop_add_timer(loop, frame_timer_handler, output);
    /* Arm the timer to kick off the first frame.
     * wl_event_loop_add_timer() creates disarmed timers — without this,
     * the frame loop never starts because output_commit() (which re-arms
     * the timer) is only reached via the frame callback path. */
    wl_event_source_timer_update(output->frame_timer, output->frame_delay_ms);
    LOGI("Frame timer armed: delay=%dms, output=%p",
         output->frame_delay_ms, (void *)output);

    /* Add to backend output list. */
    wl_list_insert(&backend->outputs, &output->link);

    /* If backend is already started, emit the signal immediately. */
    if (backend->started) {
        wl_signal_emit_mutable(&backend->backend.events.new_output,
                               &output->wlr_output);
    }

    LOGI("Android output created: %dx%d @ %d mHz",
         width, height, ANDROID_DEFAULT_REFRESH);
    return &output->wlr_output;
}
