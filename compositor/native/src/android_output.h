/*
 * android_output.h — wlroots output backed by ANativeWindow
 *
 * Uses ASurfaceTransaction when available (API 29+) for zero-copy buffer
 * presentation via AHardwareBuffer, with an ANativeWindow_lock/memcpy
 * fallback for CPU-rendered buffers.
 */
#ifndef ANDROID_OUTPUT_H
#define ANDROID_OUTPUT_H

#include <android/native_window.h>
#include <stdatomic.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_output.h>

/* Forward declaration — full definition in android_backend.h */
struct android_backend;

#define ANDROID_DEFAULT_REFRESH (60 * 1000) /* 60 Hz in mHz */

/* Shared with ASurfaceTransaction completion callbacks, which run on an
 * arbitrary thread and may outlive the output.  refs starts at one for the
 * output; every in-flight transaction adds one more. */
struct android_present_tracker {
    atomic_int refs;
    atomic_int in_flight;
    /* Transactions SurfaceFlinger has completed (latched) but whose buffer
     * has not been released back to the swapchain yet. */
    atomic_int completed;
    atomic_llong last_complete_ns;
};

struct android_output {
    struct wlr_output wlr_output;    /* MUST be first member */
    struct android_backend *backend;
    struct wl_list link;             /* android_backend.outputs */

    ANativeWindow *native_window;
    /* ASurfaceControl handle — NULL when SurfaceControl API is unavailable. */
    void *surface_control;

    struct wl_event_source *frame_timer;
    int frame_delay_ms;              /* 1000 / 60 ≈ 16 ms */
    bool presenting;                /* false while detached/paused */
    /* Drop the transparent "modeset" buffer wlroots attaches when the output
     * is re-enabled: it would flash a cleared frame on every resume. */
    bool skip_next_empty;

    /* Presented buffers in presentation order, kept locked until a newer
     * buffer has been latched by SurfaceFlinger (or a stall timeout). */
    struct wl_list held_buffers;
    int held_buffer_count;

    /* Tracks ASurfaceTransaction completions for frame pacing. */
    struct android_present_tracker *present_tracker;
};

/**
 * Create an output that presents to @window.
 * The output is added to @backend->outputs but is not signalled until
 * wlr_backend_start().
 */
struct wlr_output *android_output_create(struct android_backend *backend,
                                         ANativeWindow *window);


/**
 * Detach the native window from the output (pause rendering).
 * Disarms the frame timer, disables the wlr_output, and releases
 * the ANativeWindow + ASurfaceControl.  Must be called on the
 * compositor event-loop thread.
 */
void android_output_detach_window(struct android_output *output);

/**
 * Attach a new native window to the output (resume rendering).
 * Acquires @window, recreates ASurfaceControl, re-enables the
 * wlr_output, and re-arms the frame timer.  Must be called on the
 * compositor event-loop thread.
 */
void android_output_attach_window(struct android_output *output,
                                  ANativeWindow *window);

#endif /* ANDROID_OUTPUT_H */
