/*
 * compositor_server.c — Main Wayland compositor server
 *
 * Sets up:
 *   - Android backend + output bound to an ANativeWindow
 *   - AHardwareBuffer allocator
 *   - GLES2 renderer (GPU, with pixman fallback)
 *   - wlroots scene graph, output layout, XDG shell, seat
 *
 * The event loop runs on whatever thread calls compositor_server_run();
 * the JNI bridge spawns a dedicated pthread for this.
 */
/* pipe2() on Android bionic requires _GNU_SOURCE. */
#define _GNU_SOURCE
#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <fcntl.h>
#include <android/log.h>
#include "ahb_registry.h"
#include "ahb_registry_receiver.h"
#include <android/native_window.h>

#include <wayland-server-core.h>
#include <wlr/backend.h>
#include <wlr/render/allocator.h>
#include <wlr/render/swapchain.h>
#include <wlr/render/wlr_renderer.h>
#include <wlr/types/wlr_compositor.h>
#include <wlr/types/wlr_output.h>
#include <wlr/types/wlr_output_layout.h>
#include <wlr/types/wlr_scene.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/types/wlr_xdg_shell.h>
#include <wlr/types/wlr_subcompositor.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_data_control_v1.h>
#include <wlr/types/wlr_viewporter.h>
#include <wlr/types/wlr_xdg_decoration_v1.h>
#include <wlr/types/wlr_fractional_scale_v1.h>
#include <wlr/types/wlr_single_pixel_buffer_v1.h>
#include <wlr/types/wlr_xdg_output_v1.h>
#include <wlr/types/wlr_primary_selection_v1.h>
#include <wlr/types/wlr_cursor_shape_v1.h>
#include <wlr/types/wlr_cursor.h>
#include <wlr/types/wlr_xcursor_manager.h>
#include <wlr/types/wlr_pointer.h>
#include <wlr/types/wlr_buffer.h>
#include <wlr/util/log.h>

#include <wlr/config.h>
#include <wlr/render/gles2.h>
#include <wlr/render/drm_format_set.h>

/* linux-dmabuf-v1 — advertised with the driver's Vulkan format set */
#include <wlr/types/wlr_linux_dmabuf_v1.h>
#include <sys/sysmacros.h>    /* makedev() */
#include <drm_fourcc.h>       /* DRM_FORMAT_*, DRM_FORMAT_MOD_INVALID */
#if defined(__aarch64__)
#include <arm_neon.h>
#endif

#define LOGI_COMP(...) __android_log_print(ANDROID_LOG_INFO, "Compositor", __VA_ARGS__)

#include "android_backend.h"
#include "android_output.h"
#include "ahb_allocator.h"
#include "compositor_server.h"
#include "clipboard_handler.h"
#include "input_handler.h"
#include "text_input_handler.h"

#if WLR_HAS_XWAYLAND
#include <wlr/xwayland.h>
#include "xwayland_surface.h"
#endif

#define LOG_TAG "CompositorServer"

/* ------------------------------------------------------------------ */
/* Client tracking                                                     */
/* ------------------------------------------------------------------ */

struct client_destroy_wrapper {
    struct wl_listener listener;
    struct compositor_server *server;
};

static void handle_client_destroyed(struct wl_listener *listener, void *data) {
    (void)data;
    struct client_destroy_wrapper *wrapper =
        wl_container_of(listener, wrapper, listener);
    int count = __atomic_sub_fetch(&wrapper->server->client_count, 1, __ATOMIC_SEQ_CST);
    wlr_log(WLR_INFO, "Client disconnected (count: %d)", count);
    wl_list_remove(&wrapper->listener.link);
    free(wrapper);
}

static void handle_client_created(struct wl_listener *listener, void *data) {
    struct compositor_server *server =
        wl_container_of(listener, server, client_created);
    struct wl_client *client = data;

    struct client_destroy_wrapper *wrapper = calloc(1, sizeof(*wrapper));
    if (!wrapper) {
        wlr_log(WLR_ERROR, "Failed to allocate client destroy wrapper");
        return;  // Don't increment — we can't track this client
    }

    int count = __atomic_add_fetch(&server->client_count, 1, __ATOMIC_SEQ_CST);
    wlr_log(WLR_INFO, "Client connected (count: %d)", count);

    wrapper->server = server;
    wrapper->listener.notify = handle_client_destroyed;
    wl_client_add_destroy_listener(client, &wrapper->listener);
}

/* ------------------------------------------------------------------ */
/* Built-in cursor                                                     */
/* ------------------------------------------------------------------ */

/*
 * Android ships no XCursor theme, so wlr_cursor_set_xcursor() would leave
 * the pointer invisible. Render a classic arrow into a small buffer and
 * hand it to the cursor as a fallback image.
 */

static bool cursor_point_in_polygon(float px, float py,
                                    const float *poly, int count) {
    bool inside = false;
    for (int i = 0, j = count - 1; i < count; j = i++) {
        float xi = poly[i * 2], yi = poly[i * 2 + 1];
        float xj = poly[j * 2], yj = poly[j * 2 + 1];
        if (((yi > py) != (yj > py)) &&
            (px < (xj - xi) * (py - yi) / (yj - yi) + xi)) {
            inside = !inside;
        }
    }
    return inside;
}

static struct wlr_buffer *create_builtin_cursor_buffer(
        struct wlr_allocator *allocator) {
    enum { CURSOR_SIZE = 24, SUBSAMPLES = 4 };
    /* Arrow tip at the top-left, straight left edge, notched tail. */
    static const float arrow[] = {
        1.0f, 1.0f,
        1.0f, 19.0f,
        5.5f, 15.0f,
        8.5f, 23.0f,
        12.0f, 21.0f,
        9.0f, 13.0f,
        15.0f, 13.0f,
    };
    enum { ARROW_POINTS = sizeof(arrow) / (2 * sizeof(arrow[0])) };

    /* Same outline scaled towards the centroid: the white core. */
    float core[ARROW_POINTS * 2];
    float cx = 0.0f, cy = 0.0f;
    for (int i = 0; i < ARROW_POINTS; i++) {
        cx += arrow[i * 2];
        cy += arrow[i * 2 + 1];
    }
    cx /= ARROW_POINTS;
    cy /= ARROW_POINTS;
    for (int i = 0; i < ARROW_POINTS; i++) {
        core[i * 2] = cx + (arrow[i * 2] - cx) * 0.65f;
        core[i * 2 + 1] = cy + (arrow[i * 2 + 1] - cy) * 0.65f;
    }

    uint64_t modifiers[1] = { DRM_FORMAT_MOD_LINEAR };
    struct wlr_drm_format format = {
        .format = DRM_FORMAT_ABGR8888,
        .len = 1,
        .capacity = 1,
        .modifiers = modifiers,
    };
    struct wlr_buffer *buffer =
        wlr_allocator_create_buffer(allocator, CURSOR_SIZE, CURSOR_SIZE, &format);
    if (!buffer) {
        wlr_log(WLR_ERROR, "cursor: failed to allocate fallback buffer");
        return NULL;
    }

    void *data = NULL;
    uint32_t buffer_format = 0;
    size_t stride = 0;
    if (!wlr_buffer_begin_data_ptr_access(buffer,
            WLR_BUFFER_DATA_PTR_ACCESS_WRITE, &data, &buffer_format, &stride)) {
        wlr_buffer_drop(buffer);
        return NULL;
    }

    for (int y = 0; y < CURSOR_SIZE; y++) {
        uint8_t *row = (uint8_t *)data + (size_t)y * stride;
        for (int x = 0; x < CURSOR_SIZE; x++) {
            int outline_hits = 0, core_hits = 0;
            for (int sy = 0; sy < SUBSAMPLES; sy++) {
                for (int sx = 0; sx < SUBSAMPLES; sx++) {
                    float px = x + (sx + 0.5f) / SUBSAMPLES;
                    float py = y + (sy + 0.5f) / SUBSAMPLES;
                    if (cursor_point_in_polygon(px, py, arrow, ARROW_POINTS))
                        outline_hits++;
                    if (cursor_point_in_polygon(px, py, core, ARROW_POINTS))
                        core_hits++;
                }
            }
            enum { SAMPLES = SUBSAMPLES * SUBSAMPLES };
            float coverage = (float)outline_hits / SAMPLES;
            float value = core_hits * 2 >= outline_hits ? 1.0f : 0.0f;
            /* Premultiplied RGBA, byte order R,G,B,A for ABGR8888. */
            uint8_t premul = (uint8_t)(value * coverage * 255.0f + 0.5f);
            uint8_t alpha = (uint8_t)(coverage * 255.0f + 0.5f);
            uint8_t *pixel = row + (size_t)x * 4;
            pixel[0] = premul;
            pixel[1] = premul;
            pixel[2] = premul;
            pixel[3] = alpha;
        }
    }

    wlr_buffer_end_data_ptr_access(buffer);
    return buffer;
}

static void cursor_set_default_image(struct compositor_server *server);

static void cursor_clear_surface_tracking(struct compositor_server *server) {
    if (!server) return;
    if (server->cursor_surface_destroy_listener_registered) {
        wl_list_remove(&server->cursor_surface_destroy.link);
        wl_list_init(&server->cursor_surface_destroy.link);
        server->cursor_surface_destroy_listener_registered = false;
    }
    server->cursor_surface = NULL;
}

static void on_cursor_surface_destroy(struct wl_listener *listener,
                                      void *data) {
    (void)data;
    struct compositor_server *server =
        wl_container_of(listener, server, cursor_surface_destroy);
    if (server->cursor_surface_destroy_listener_registered) {
        wl_list_remove(&server->cursor_surface_destroy.link);
        wl_list_init(&server->cursor_surface_destroy.link);
        server->cursor_surface_destroy_listener_registered = false;
    }
    server->cursor_surface = NULL;
    /* wlroots unsets the image when the surface dies; restore the default. */
    cursor_set_default_image(server);
}

/* Restore the compositor's fallback cursor image. */
static void cursor_set_default_image(struct compositor_server *server) {
    if (!server || !server->cursor) return;

    cursor_clear_surface_tracking(server);

    if (server->cursor_theme_loaded && server->xcursor_manager &&
        wlr_xcursor_manager_get_xcursor(server->xcursor_manager,
                                        "default", 1) != NULL) {
        wlr_cursor_set_xcursor(server->cursor,
                               server->xcursor_manager, "default");
        return;
    }

    struct wlr_buffer *buffer =
        create_builtin_cursor_buffer(server->allocator);
    if (!buffer) {
        wlr_log(WLR_ERROR, "cursor: failed to create built-in cursor image");
        return;
    }
    /* Hotspot: the arrow tip, one pixel in from the corner. */
    wlr_cursor_set_buffer(server->cursor, buffer, 1, 1, 1);
    wlr_buffer_drop(buffer);
}

static bool cursor_request_is_valid(struct compositor_server *server,
                                    struct wlr_seat_client *seat_client,
                                    uint32_t serial,
                                    const char *request_name) {
    if (!server || !server->seat || !server->cursor || !seat_client)
        return false;
    if (seat_client != server->seat->pointer_state.focused_client)
        return false;
    if (!wlr_seat_client_validate_event_serial(seat_client, serial)) {
        wlr_log(WLR_DEBUG, "cursor: ignoring %s with invalid serial %u",
                request_name, serial);
        return false;
    }
    return true;
}

/* Map missing shapes to the closest cursor available in the built-in theme. */
static const char *cursor_shape_fallback_name(
        enum wp_cursor_shape_device_v1_shape shape) {
    switch (shape) {
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_POINTER:
        return "pointer";
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_PROGRESS:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_WAIT:
        return "wait";
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_TEXT:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_VERTICAL_TEXT:
        return "text";
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRAB:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_GRABBING:
        return "grabbing";
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_EW_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_COL_RESIZE:
        return "e-resize";
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NS_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ROW_RESIZE:
        return "n-resize";
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NESW_RESIZE:
        return "ne-resize";
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NWSE_RESIZE:
        return "nw-resize";
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_E_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_N_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NE_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_NW_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_S_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SE_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_SW_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_W_RESIZE:
    case WP_CURSOR_SHAPE_DEVICE_V1_SHAPE_ALL_SCROLL:
        return wlr_cursor_shape_v1_name(shape);
    default:
        return "default";
    }
}

static void cursor_set_shape(struct compositor_server *server,
                             enum wp_cursor_shape_device_v1_shape shape) {
    if (!server || !server->cursor) return;

    const char *name = wlr_cursor_shape_v1_name(shape);
    if (!server->xcursor_manager ||
        wlr_xcursor_manager_get_xcursor(server->xcursor_manager, name, 1) ==
            NULL) {
        name = cursor_shape_fallback_name(shape);
        if (!server->xcursor_manager ||
            wlr_xcursor_manager_get_xcursor(server->xcursor_manager,
                                            name, 1) == NULL) {
            name = "default";
        }
        if (!server->xcursor_manager ||
            wlr_xcursor_manager_get_xcursor(server->xcursor_manager,
                                            name, 1) == NULL) {
            cursor_set_default_image(server);
            return;
        }
    }

    cursor_clear_surface_tracking(server);
    wlr_cursor_set_xcursor(server->cursor, server->xcursor_manager, name);
}

/* wl_pointer.set_cursor: clients set their own surface or hide the cursor. */
static void on_cursor_request_set_cursor(struct wl_listener *listener,
                                         void *data) {
    struct compositor_server *server =
        wl_container_of(listener, server, cursor_request_set_cursor);
    struct wlr_seat_pointer_request_set_cursor_event *event = data;

    if (!cursor_request_is_valid(server, event->seat_client, event->serial,
                                 "wl_pointer.set_cursor"))
        return;

    cursor_clear_surface_tracking(server);
    if (event->surface) {
        wlr_cursor_set_surface(server->cursor, event->surface,
                               event->hotspot_x, event->hotspot_y);
        server->cursor_surface = event->surface;
        server->cursor_surface_destroy.notify = on_cursor_surface_destroy;
        wl_signal_add(&event->surface->events.destroy,
                      &server->cursor_surface_destroy);
        server->cursor_surface_destroy_listener_registered = true;
    } else {
        wlr_cursor_unset_image(server->cursor);
    }
}

/* wp_cursor_shape_device_v1.set_shape: map the requested shape to a cursor. */
static void on_cursor_request_set_shape(struct wl_listener *listener,
                                        void *data) {
    struct compositor_server *server =
        wl_container_of(listener, server, cursor_request_set_shape);
    struct wlr_cursor_shape_manager_v1_request_set_shape_event *event = data;

    if (event->device_type !=
            WLR_CURSOR_SHAPE_MANAGER_V1_DEVICE_TYPE_POINTER)
        return;
    if (!cursor_request_is_valid(server, event->seat_client, event->serial,
                                 "wp_cursor_shape_device_v1.set_shape"))
        return;

    cursor_set_shape(server, event->shape);
}

/* When the pointer leaves every surface, do not keep a client's hidden cursor. */
static void on_pointer_focus_change(struct wl_listener *listener, void *data) {
    struct compositor_server *server =
        wl_container_of(listener, server, pointer_focus_change);
    struct wlr_seat_pointer_focus_change_event *event = data;

    if (event->new_surface == NULL)
        cursor_set_default_image(server);
}

/* ------------------------------------------------------------------ */
/* Event handlers                                                      */
/* ------------------------------------------------------------------ */

static void on_new_output(struct wl_listener *listener, void *data) {
    struct compositor_server *server =
        wl_container_of(listener, server, new_output);
    struct wlr_output *wlr_output = data;

    /* Enable the output BEFORE initializing the renderer.
     * wlr_output_init_render() sets up the swapchain, but the initial
     * enable commit triggers output_ensure_buffer() which tries to
     * create the swapchain too early. When renderer is NULL,
     * output_ensure_buffer returns true immediately, allowing the
     * enable commit to succeed cleanly. */
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_enabled(&state, true);
    bool commit_ok = wlr_output_commit_state(wlr_output, &state);
    wlr_output_state_finish(&state);
    LOGI_COMP("Enable commit (before init_render): ok=%d, enabled=%d, width=%d, height=%d",
              commit_ok, wlr_output->enabled, wlr_output->width, wlr_output->height);

    /* Now init the renderer + allocator for this output. */
    wlr_output_init_render(wlr_output, server->allocator, server->renderer);
    LOGI_COMP("Renderer initialized for output");

    /* Add to the output layout (at automatic position). */
    struct wlr_output_layout_output *lo =
        wlr_output_layout_add_auto(server->output_layout, wlr_output);

    /* Create the scene output. */
    server->scene_output = wlr_scene_output_create(server->scene, wlr_output);
    wlr_scene_output_layout_add_output(server->scene_output_layout, lo,
                                       server->scene_output);

    server->output = wlr_output;

    /* Register frame + request_state listeners. */
    wl_signal_add(&wlr_output->events.frame, &server->output_frame);
    wl_signal_add(&wlr_output->events.request_state,
                  &server->output_request_state);
    LOGI_COMP("Frame listener registered on output %s", wlr_output->name);

    wlr_output_create_global(wlr_output, server->wl_display);

    LOGI_COMP("Output configured: %s", wlr_output->name);
}

struct direct_scanout_candidate {
    int count;
    struct wlr_scene_buffer *buffer;
    int x, y;
    struct { int x, y, w, h; } extra[4];
};

static void direct_scanout_iterator(struct wlr_scene_buffer *buffer,
                                    int sx, int sy, void *data) {
    struct direct_scanout_candidate *cand = data;
    cand->count++;
    if (cand->count == 1) {
        cand->buffer = buffer;
        cand->x = sx;
        cand->y = sy;
    } else if (cand->count <= 5) {
        cand->extra[cand->count - 2].x = sx;
        cand->extra[cand->count - 2].y = sy;
        cand->extra[cand->count - 2].w = buffer->dst_width;
        cand->extra[cand->count - 2].h = buffer->dst_height;
    }
}

/* Row copy for matching 32-bpp formats; returns false if any pixel is
 * non-opaque (byte 3 of each pixel is the alpha channel in both
 * ARGB8888 and ABGR8888 memory layouts). */
static bool copy_check_opaque(void *dst, size_t dst_stride, const void *src,
                              size_t src_stride, int width, int height) {
    bool opaque = true;
    for (int y = 0; y < height; y++) {
        const uint8_t *s = (const uint8_t *)src + (size_t)y * src_stride;
        uint8_t *d = (uint8_t *)dst + (size_t)y * dst_stride;
        int x = width;
#if defined(__aarch64__)
        const uint32x4_t alpha_mask = vdupq_n_u32(0xFF000000u);
        for (; x >= 4; x -= 4) {
            uint32x4_t v = vld1q_u32((const uint32_t *)s);
            if (opaque)
                opaque = vminvq_u32(vceqq_u32(vandq_u32(v, alpha_mask), alpha_mask)) != 0;
            vst1q_u32((uint32_t *)d, v);
            s += 16;
            d += 16;
        }
#endif
        for (; x > 0; x--) {
            if (s[3] != 0xFF)
                opaque = false;
            memcpy(d, s, 4);
            s += 4;
            d += 4;
        }
    }
    return opaque;
}

/* BGRA -> RGBA swizzle (wl_shm ARGB8888/XRGB8888 -> AHB R8G8B8A8).
 * Returns false if a pixel with non-opaque alpha is found while checking. */
static bool copy_swizzle_rb(void *dst, size_t dst_stride, const void *src,
                            size_t src_stride, int width, int height, bool check_alpha) {
    bool opaque = true;
    for (int y = 0; y < height; y++) {
        const uint8_t *s = (const uint8_t *)src + (size_t)y * src_stride;
        uint8_t *d = (uint8_t *)dst + (size_t)y * dst_stride;
        int x = width;
#if defined(__aarch64__)
        const uint8x16_t tbl = {2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15};
        const uint32x4_t alpha_mask = vdupq_n_u32(0xFF000000u);
        for (; x >= 4; x -= 4) {
            uint8x16_t v = vld1q_u8(s);
            if (check_alpha && opaque) {
                uint32x4_t a = vandq_u32(vreinterpretq_u32_u8(v), alpha_mask);
                opaque = vminvq_u32(vceqq_u32(a, alpha_mask)) != 0;
            }
            vst1q_u8(d, vqtbl1q_u8(v, tbl));
            s += 16;
            d += 16;
        }
#endif
        for (; x > 0; x--) {
            if (check_alpha && s[3] != 0xFF)
                opaque = false;
            d[0] = s[2];
            d[1] = s[1];
            d[2] = s[0];
            d[3] = s[3];
            s += 4;
            d += 4;
        }
    }
    return opaque;
}

/* When the scene is exactly one opaque, unscaled, full-output client buffer,
 * blit it straight into the output buffer and present that. Skips the whole
 * renderer (compositing plus driver submit) for the common fullscreen case.
 * Returns false when the normal scene render must be used instead. */
static int dscan_trace = 14;
#define DSCAN_TRACE(...) do { if (dscan_trace > 0) { dscan_trace--; LOGI_COMP(__VA_ARGS__); } } while (0)

static bool try_direct_scanout(struct compositor_server *server) {
    struct wlr_output *output = server->output;
    struct wlr_scene_output *scene_output = server->scene_output;
    if (!output || !scene_output || !output->enabled || output->swapchain == NULL)
        return false;

    struct direct_scanout_candidate cand = {0};
    wlr_scene_output_for_each_buffer(scene_output, direct_scanout_iterator, &cand);

    static int dbg_left = 8;
    if (dbg_left > 0 && cand.count > 0) {
        dbg_left--;
        LOGI_COMP("direct-scanout check: count=%d x=%d y=%d opaque=%d opacity=%.2f dst=%dx%d src=%.0fx%.0f@%.0f,%.0f out=%dx%d",
                  cand.count, cand.x, cand.y,
                  cand.buffer ? (int)cand.buffer->WLR_PRIVATE.buffer_is_opaque : -1,
                  cand.buffer ? cand.buffer->opacity : -1.0f,
                  cand.buffer ? cand.buffer->dst_width : 0,
                  cand.buffer ? cand.buffer->dst_height : 0,
                  cand.buffer ? cand.buffer->src_box.width : 0,
                  cand.buffer ? cand.buffer->src_box.height : 0,
                  cand.buffer ? cand.buffer->src_box.x : 0,
                  cand.buffer ? cand.buffer->src_box.y : 0,
                  output->width, output->height);
    }

    static int multi_left = 6;
    if (cand.count > 1 && multi_left > 0) {
        multi_left--;
        LOGI_COMP("dscan: %d buffers: first %dx%d@%d,%d, then %dx%d@%d,%d, %dx%d@%d,%d",
                  cand.count,
                  cand.buffer ? cand.buffer->dst_width : 0, cand.buffer ? cand.buffer->dst_height : 0, cand.x, cand.y,
                  cand.extra[0].w, cand.extra[0].h, cand.extra[0].x, cand.extra[0].y,
                  cand.extra[1].w, cand.extra[1].h, cand.extra[1].x, cand.extra[1].y);
    }
    static int hist[3], hist_frames, hist_blits;
    hist[cand.count > 1 ? 2 : cand.count]++;
    if (++hist_frames >= 120) {
        LOGI_COMP("dscan hist: n0=%d n1=%d n2+=%d blits=%d",
                  hist[0], hist[1], hist[2], hist_blits);
        hist[0] = hist[1] = hist[2] = 0;
        hist_frames = 0;
        hist_blits = 0;
    }
    if (cand.count != 1)
        return false;

    struct wlr_scene_buffer *sb = cand.buffer;
    if (!sb || !sb->buffer || sb->opacity != 1.0f)
        return false;
    if (sb->transform != WL_OUTPUT_TRANSFORM_NORMAL)
        return false;
    if (cand.x != 0 || cand.y != 0)
        return false;
    if (sb->dst_width != output->width || sb->dst_height != output->height)
        return false;
    if (sb->src_box.x != 0 || sb->src_box.y != 0 ||
            sb->src_box.width != output->width || sb->src_box.height != output->height)
        return false;

    struct wlr_buffer *client = sb->buffer;
    uint32_t src_fmt;
    size_t src_stride;
    void *src_data;
    if (!wlr_buffer_begin_data_ptr_access(client, WLR_BUFFER_DATA_PTR_ACCESS_READ,
            &src_data, &src_fmt, &src_stride)) {
        DSCAN_TRACE("dscan: client data access failed");
        return false;
    }
    DSCAN_TRACE("dscan: src fmt=0x%x stride=%zu", src_fmt, src_stride);

    struct wlr_buffer *dst = wlr_swapchain_acquire(output->swapchain);
    if (!dst) {
        DSCAN_TRACE("dscan: swapchain acquire failed");
        wlr_buffer_end_data_ptr_access(client);
        return false;
    }
    if (dst->width != output->width || dst->height != output->height) {
        DSCAN_TRACE("dscan: dst %dx%d != output %dx%d", dst->width, dst->height,
                    output->width, output->height);
        wlr_buffer_end_data_ptr_access(client);
        wlr_buffer_unlock(dst);
        return false;
    }

    uint32_t dst_fmt;
    size_t dst_stride;
    void *dst_data;
    if (!wlr_buffer_begin_data_ptr_access(dst, WLR_BUFFER_DATA_PTR_ACCESS_WRITE,
            &dst_data, &dst_fmt, &dst_stride)) {
        DSCAN_TRACE("dscan: dst data access failed");
        wlr_buffer_end_data_ptr_access(client);
        wlr_buffer_unlock(dst);
        return false;
    }
    DSCAN_TRACE("dscan: dst fmt=0x%x stride=%zu", dst_fmt, dst_stride);

    bool copied = false;
    bool opaque = true;
    if (src_fmt == dst_fmt) {
        opaque = copy_check_opaque(dst_data, dst_stride, src_data, src_stride,
                                   output->width, output->height);
        copied = true;
    } else if ((src_fmt == DRM_FORMAT_ARGB8888 || src_fmt == DRM_FORMAT_XRGB8888) &&
               dst_fmt == DRM_FORMAT_ABGR8888) {
        opaque = copy_swizzle_rb(dst_data, dst_stride, src_data, src_stride,
                                 output->width, output->height,
                                 src_fmt == DRM_FORMAT_ARGB8888);
        copied = true;
    }
    wlr_buffer_end_data_ptr_access(dst);
    wlr_buffer_end_data_ptr_access(client);

    DSCAN_TRACE("dscan: copied=%d opaque=%d", copied, opaque);

    bool committed = false;
    if (copied && opaque) {
        struct wlr_output_state state;
        wlr_output_state_init(&state);
        wlr_output_state_set_buffer(&state, dst);
        committed = wlr_output_commit_state(output, &state);
        wlr_output_state_finish(&state);
    }
    wlr_buffer_unlock(dst);

    static int direct_count = 0;
    if (committed) {
        hist_blits++;
    }
    if (committed && (++direct_count <= 5 || direct_count % 300 == 0)) {
        LOGI_COMP("Direct scanout blit #%d (%dx%d, src=0x%08x dst=0x%08x)",
                  direct_count, output->width, output->height, src_fmt, dst_fmt);
    }
    return committed;
}

static void on_output_frame(struct wl_listener *listener, void *data) {
    (void)data;
    struct compositor_server *server =
        wl_container_of(listener, server, output_frame);

    /* Defense in depth: skip rendering while paused. */
    if (server->paused) {
        return;
    }

    struct wlr_scene_output *scene_output = server->scene_output;
    if (!scene_output) {
        return;
    }

    bool committed = try_direct_scanout(server);
    if (!committed) {
        committed = wlr_scene_output_commit(scene_output, NULL);
    }
    static int frame_count = 0;
    if (++frame_count <= 5 || frame_count % 600 == 0) {
        LOGI_COMP("Frame %d: committed=%d, output %dx%d", frame_count,
                  committed, server->output ? server->output->width : 0,
                  server->output ? server->output->height : 0);
    }

    /* A failed commit (exhausted swapchain, render failure) must not be
     * reported as a completed frame: clients would render even more. */
    if (!committed)
        return;

    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    wlr_scene_output_send_frame_done(scene_output, &now);
}

static void on_output_request_state(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_output_event_request_state *event = data;
    wlr_output_commit_state(event->output, event->state);
}

/* ------------------------------------------------------------------ */
/* Multi-window focus management                                       */
/* ------------------------------------------------------------------ */

static void focus_toplevel(struct compositor_toplevel *ct) {
    struct compositor_server *server = ct->server;

    /* Deactivate all others — but when focusing a rendering-only surface,
     * keep the Ozone (non-rendering-only) toplevel activated so Chromium
     * continues to accept keyboard input. */
    struct compositor_toplevel *other;
    wl_list_for_each(other, &server->toplevels, link) {
        if (other != ct) {
            if (ct->rendering_only && !other->rendering_only) {
                /* Keep Ozone activated — it needs to think it has focus */
                continue;
            }
            wlr_xdg_toplevel_set_activated(other->toplevel, false);
        }
    }

    /* Raise to top in scene graph. */
    wlr_scene_node_raise_to_top(&ct->scene_tree->node);

    /* Activate the toplevel visually. */
    wlr_xdg_toplevel_set_activated(ct->toplevel, true);

    /* Give keyboard focus — but SKIP for rendering-only surfaces.
     * The EGL wrapper's surface has no Chromium keyboard handler.
     * By skipping, keyboard focus stays on the previously focused
     * surface (Ozone's) which was set when Ozone's toplevel mapped first. */
    if (!ct->rendering_only) {
        struct wlr_surface *surface = ct->toplevel->base->surface;
        struct wlr_seat *seat = server->seat;
        struct wlr_keyboard *kb = wlr_seat_get_keyboard(seat);
        if (kb) {
            wlr_seat_keyboard_notify_enter(seat, surface,
                kb->keycodes, kb->num_keycodes, &kb->modifiers);
        } else {
            wlr_seat_keyboard_notify_enter(seat, surface, NULL, 0, NULL);
        }
        text_input_handle_keyboard_enter(server, surface);
    }

    /* Move to front of list (MRU order). */
    wl_list_remove(&ct->link);
    wl_list_insert(&server->toplevels, &ct->link);
}

static struct compositor_toplevel *get_focused_toplevel(
        struct compositor_server *server) {
    if (wl_list_empty(&server->toplevels)) return NULL;
    struct compositor_toplevel *ct;
    ct = wl_container_of(server->toplevels.next, ct, link);
    return ct;
}

/* ------------------------------------------------------------------ */
/* Toplevel lifecycle listeners                                        */
/* ------------------------------------------------------------------ */

static void on_toplevel_map(struct wl_listener *listener, void *data) {
    LOGI_COMP("Toplevel MAPPED");
    (void)data;
    struct compositor_toplevel *ct = wl_container_of(listener, ct, map);

    /* Detect the EGL rendering surface by app_id.  Mark it so the input
     * handler can redirect touch/pointer events to Ozone's surface. */
    const char *app_id = ct->toplevel->app_id;
    if (app_id && strcmp(app_id, "com.coder.vscode") == 0) {
        ct->rendering_only = true;
        wlr_log(WLR_INFO, "Toplevel \"%s\" marked rendering_only", app_id);
    }

    focus_toplevel(ct);
}

static void on_toplevel_unmap(struct wl_listener *listener, void *data) {
    LOGI_COMP("Toplevel UNMAPPED");
    (void)data;
    struct compositor_toplevel *ct = wl_container_of(listener, ct, unmap);

    struct wlr_surface *surface = ct->toplevel && ct->toplevel->base
        ? ct->toplevel->base->surface : NULL;
    if (surface && ct->server->seat &&
        ct->server->seat->keyboard_state.focused_surface == surface) {
        text_input_handle_keyboard_leave(ct->server, surface);
    }

    /* If this was focused, focus the next toplevel in the list. */
    if (ct == get_focused_toplevel(ct->server)) {
        struct compositor_toplevel *next = NULL;
        if (ct->link.next != &ct->server->toplevels) {
            next = wl_container_of(ct->link.next, next, link);
        }
        if (next) focus_toplevel(next);
    }
}

static void on_toplevel_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct compositor_toplevel *ct = wl_container_of(listener, ct, destroy);
    struct wlr_surface *surface = ct->toplevel && ct->toplevel->base
        ? ct->toplevel->base->surface : NULL;
    if (surface) {
        text_input_handle_keyboard_leave(ct->server, surface);
    }
    wl_list_remove(&ct->link);
    wl_list_remove(&ct->map.link);
    wl_list_remove(&ct->unmap.link);
    wl_list_remove(&ct->commit.link);
    wl_list_remove(&ct->destroy.link);
    wl_list_remove(&ct->request_fullscreen.link);
    free(ct);
}

static void on_request_fullscreen(struct wl_listener *listener, void *data) {
    (void)data;
    struct compositor_toplevel *ct =
        wl_container_of(listener, ct, request_fullscreen);
    if (!ct->toplevel->base->initialized) return;
    if (ct->server->output) {
        wlr_xdg_toplevel_set_size(ct->toplevel,
            ct->server->output->width, ct->server->output->height);
    }
    wlr_scene_node_set_position(&ct->scene_tree->node, 0, 0);
    wlr_xdg_toplevel_set_fullscreen(ct->toplevel, true);
    wlr_xdg_surface_schedule_configure(ct->toplevel->base);
}

static void on_toplevel_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct compositor_toplevel *ct = wl_container_of(listener, ct, commit);
    struct wlr_xdg_surface *xdg_surface = ct->toplevel->base;

    if (xdg_surface->initial_commit) {
        int w = ct->server->output ? ct->server->output->width : 0;
        int h = ct->server->output ? ct->server->output->height : 0;
        LOGI_COMP("Toplevel initial_commit: output %dx%d", w, h);
        if (w > 0 && h > 0) {
            wlr_xdg_toplevel_set_size(ct->toplevel, w, h);
            wlr_xdg_toplevel_set_maximized(ct->toplevel, true);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Popup support                                                       */
/* ------------------------------------------------------------------ */

struct compositor_popup {
    struct wlr_xdg_popup *xdg_popup;
    struct wl_listener commit;
    struct wl_listener destroy;
};

static void on_popup_commit(struct wl_listener *listener, void *data) {
    (void)data;
    struct compositor_popup *popup = wl_container_of(listener, popup, commit);
    if (popup->xdg_popup->base->initial_commit) {
        wlr_xdg_surface_schedule_configure(popup->xdg_popup->base);
    }
}

static void on_popup_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct compositor_popup *popup = wl_container_of(listener, popup, destroy);
    wl_list_remove(&popup->commit.link);
    wl_list_remove(&popup->destroy.link);
    free(popup);
}

static void on_new_xdg_popup(struct wl_listener *listener, void *data) {
    (void)listener;
    struct wlr_xdg_popup *xdg_popup = data;

    struct wlr_xdg_surface *parent =
        wlr_xdg_surface_try_from_wlr_surface(xdg_popup->parent);
    if (!parent) {
        wlr_log(WLR_ERROR, "Popup has no parent surface");
        return;
    }
    struct wlr_scene_tree *parent_tree = parent->data;
    if (!parent_tree) {
        wlr_log(WLR_ERROR, "Popup parent has no scene tree");
        return;
    }

    struct wlr_scene_tree *popup_tree =
        wlr_scene_xdg_surface_create(parent_tree, xdg_popup->base);
    xdg_popup->base->data = popup_tree;

    struct compositor_popup *popup = calloc(1, sizeof(*popup));
    if (!popup) {
        wlr_log(WLR_ERROR, "Failed to allocate compositor_popup");
        return;
    }
    popup->xdg_popup = xdg_popup;

    popup->commit.notify = on_popup_commit;
    wl_signal_add(&xdg_popup->base->surface->events.commit, &popup->commit);

    popup->destroy.notify = on_popup_destroy;
    wl_signal_add(&xdg_popup->events.destroy, &popup->destroy);
}

/* ------------------------------------------------------------------ */
/* Toplevel creation                                                    */
/* ------------------------------------------------------------------ */

static void on_new_xdg_toplevel(struct wl_listener *listener, void *data) {
    struct compositor_server *server =
        wl_container_of(listener, server, new_xdg_toplevel);
    struct wlr_xdg_toplevel *toplevel = data;

    struct compositor_toplevel *ct = calloc(1, sizeof(*ct));
    if (!ct) {
        wlr_log(WLR_ERROR, "Failed to allocate compositor_toplevel");
        return;
    }
    ct->server = server;
    ct->toplevel = toplevel;
    ct->scene_tree = wlr_scene_xdg_surface_create(
        &server->scene->tree, toplevel->base);
    ct->scene_tree->node.data = ct;
    toplevel->base->data = ct->scene_tree;

    /* Wire up listeners. */
    ct->map.notify = on_toplevel_map;
    wl_signal_add(&toplevel->base->surface->events.map, &ct->map);
    ct->unmap.notify = on_toplevel_unmap;
    wl_signal_add(&toplevel->base->surface->events.unmap, &ct->unmap);
    ct->commit.notify = on_toplevel_commit;
    wl_signal_add(&toplevel->base->surface->events.commit, &ct->commit);
    ct->destroy.notify = on_toplevel_destroy;
    wl_signal_add(&toplevel->events.destroy, &ct->destroy);
    ct->request_fullscreen.notify = on_request_fullscreen;
    wl_signal_add(&toplevel->events.request_fullscreen,
                  &ct->request_fullscreen);

    wl_list_insert(&server->toplevels, &ct->link);

    wlr_log(WLR_INFO, "New XDG toplevel: %s (total: %d)",
             toplevel->title ? toplevel->title : "(untitled)",
             wl_list_length(&server->toplevels));
}

/* ------------------------------------------------------------------ */
/* Resize event (pipe-based, UI thread → compositor thread)            */
/* ------------------------------------------------------------------ */

static int on_resize_event(int fd, uint32_t mask, void *data) {
    (void)mask;
    struct compositor_server *server = data;

    /* Drain all pending notification bytes (multiple resizes may coalesce). */
    char buf[32];
    ssize_t n;
    do {
        n = read(fd, buf, sizeof(buf));
    } while (n > 0);
    if (n < 0 && errno != EAGAIN) {
        wlr_log(WLR_ERROR, "resize pipe read error: %s", strerror(errno));
        return 0;
    }

    /* Ensure width/height written with a release fence on the UI thread are visible. */
    __atomic_thread_fence(__ATOMIC_ACQUIRE);

    int width = server->pending_width;
    int height = server->pending_height;

    if (!server->output || width <= 0 || height <= 0) return 0;

    int old_width = server->output->width;
    int old_height = server->output->height;

    /* Update the wlr_output mode — sends wl_output.mode to clients. */
    struct wlr_output_state state;
    wlr_output_state_init(&state);
    wlr_output_state_set_custom_mode(&state, width, height,
                                     ANDROID_DEFAULT_REFRESH);
    wlr_output_commit_state(server->output, &state);
    wlr_output_state_finish(&state);

    /* Resize tracked toplevels that were sized to the full output. */
    struct compositor_toplevel *ct;
    wl_list_for_each(ct, &server->toplevels, link) {
        if (ct->toplevel->current.fullscreen ||
            ((int)ct->toplevel->current.width == old_width &&
             (int)ct->toplevel->current.height == old_height)) {
            wlr_xdg_toplevel_set_size(ct->toplevel, width, height);
            wlr_scene_node_set_position(&ct->scene_tree->node, 0, 0);
        }
    }

    wlr_log(WLR_INFO, "Output resized to %dx%d", width, height);
    return 0;
}
/* ------------------------------------------------------------------ */
/* Pause/resume event (pipe-based, UI thread → compositor thread)      */
/* ------------------------------------------------------------------ */

static int on_pause_resume_event(int fd, uint32_t mask, void *data) {
    (void)mask;
    struct compositor_server *server = data;

    char cmd;
    ssize_t n = read(fd, &cmd, 1);
    if (n <= 0) {
        if (n < 0 && errno != EAGAIN) {
            wlr_log(WLR_ERROR, "pause_resume pipe read error: %s",
                    strerror(errno));
        }
        return 0;
    }

    if (cmd == 'P') {
        /* Pause: detach the native window. */
        if (server->output) {
            struct android_output *output =
                wl_container_of(server->output, output, wlr_output);
            android_output_detach_window(output);
        }
        server->paused = true;
        LOGI_COMP("Compositor paused — output detached");
    } else if (cmd == 'R') {
        /* Resume: attach the pending window. */
        ANativeWindow *window = __atomic_exchange_n(
            &server->pending_resume_window, NULL, __ATOMIC_ACQ_REL);
        if (server->output && window) {
            struct android_output *output =
                wl_container_of(server->output, output, wlr_output);
            android_output_attach_window(output, window);
            ANativeWindow_release(window);  /* attach acquires its own ref */
        }
        server->paused = false;
        LOGI_COMP("Compositor resumed — output attached");
    }

    return 0;
}


/* ------------------------------------------------------------------ */
/* Public API                                                          */
/* ------------------------------------------------------------------ */

/* Route wlr_log to Android logcat so all wlroots errors are visible. */
static void android_wlr_log_callback(enum wlr_log_importance importance,
                                      const char *fmt, va_list args) {
    int prio;
    switch (importance) {
    case WLR_ERROR: prio = ANDROID_LOG_ERROR; break;
    case WLR_INFO:  prio = ANDROID_LOG_INFO; break;
    default:        prio = ANDROID_LOG_DEBUG; break;
    }
    __android_log_vprint(prio, "wlroots", fmt, args);
}

struct compositor_server *compositor_server_create(ANativeWindow *window,
                                                   bool xwayland_enabled) {
    struct compositor_server *server = calloc(1, sizeof(*server));
    if (!server) {
        wlr_log(WLR_ERROR, "Failed to allocate compositor_server");
        return NULL;
    }

    /* Route all wlr_log messages to Android logcat instead of stderr. */
    wlr_log_init(WLR_DEBUG, android_wlr_log_callback);

    /* Disable direct scanout — it bypasses the scene compositor and passes
     * client buffers directly to the output. This causes wrong-sized buffers
     * (e.g. 250x250 weston-simple-shm) to be presented on the 1080x2400 output. */
    setenv("WLR_SCENE_DISABLE_DIRECT_SCANOUT", "1", 1);

    server->native_window = window;
    wl_list_init(&server->new_output.link);
    wl_list_init(&server->new_xdg_toplevel.link);
    wl_list_init(&server->new_xdg_popup.link);
#if WLR_HAS_XWAYLAND
    wl_list_init(&server->new_xwayland_surface.link);
#endif
    wl_list_init(&server->client_created.link);
    wl_list_init(&server->output_frame.link);
    wl_list_init(&server->output_request_state.link);

    /* ---- Wayland display ---- */
    server->wl_display = wl_display_create();
    if (!server->wl_display) {
        wlr_log(WLR_ERROR, "wl_display_create failed");
        goto err_free;
    }

    /* ---- Backend ---- */
    server->backend = android_backend_create(server->wl_display);
    if (!server->backend) {
        goto err_display;
    }

    /* ---- Hardware GLES2 renderer; no software or alternate-renderer fallback ---- */
    server->renderer = wlr_gles2_renderer_create_with_drm_fd(-1);
    if (!server->renderer) {
        wlr_log(WLR_ERROR, "Failed to create Android GLES2 renderer");
        goto err_backend;
    }

    wlr_renderer_init_wl_display(server->renderer, server->wl_display);

    /* Advertise linux-dmabuf-v1 with manually constructed feedback.
     * wlr_linux_dmabuf_v1_create_with_renderer() fails on Android because
     * wlr_renderer_get_drm_fd() returns -1 (no DRM device). We build the
     * feedback struct manually with our supported AHardwareBuffer formats. */
    {
        struct wlr_linux_dmabuf_feedback_v1 feedback = {0};
        /* Use renderD128 device ID to match the stub /dev/dri/renderD128
         * that proot bind-mounts. major=226, minor=128 */
        feedback.main_device = makedev(226, 128);

        struct wlr_linux_dmabuf_feedback_v1_tranche *tranche =
            wlr_linux_dmabuf_feedback_add_tranche(&feedback);
        const struct wlr_drm_format_set *driver_formats =
            wlr_renderer_get_texture_formats(server->renderer, WLR_BUFFER_CAP_DMABUF);
        if (!tranche || !driver_formats || driver_formats->len == 0) {
            wlr_log(WLR_ERROR, "Android Vulkan driver has no DMA-BUF texture formats");
            wlr_linux_dmabuf_feedback_v1_finish(&feedback);
            goto err_renderer;
        }

        tranche->target_device = feedback.main_device;
        for (size_t i = 0; i < driver_formats->len; ++i) {
            const struct wlr_drm_format *format = &driver_formats->formats[i];
            for (size_t j = 0; j < format->len; ++j) {
                wlr_drm_format_set_add(&tranche->formats,
                    format->format, format->modifiers[j]);
            }
        }

        struct wlr_linux_dmabuf_v1 *dmabuf =
            wlr_linux_dmabuf_v1_create(server->wl_display, 5, &feedback);
        wlr_linux_dmabuf_feedback_v1_finish(&feedback);

        if (!dmabuf) {
            wlr_log(WLR_ERROR, "linux-dmabuf-v1 manual creation failed");
            goto err_renderer;
        }
        wlr_log(WLR_INFO, "linux-dmabuf-v1 advertised (%zu Vulkan formats, device 226:128)",
                driver_formats->len);
    }

    /* ---- Allocator ---- */
    server->allocator = ahb_allocator_create();
    if (!server->allocator) {
        goto err_renderer;
    }

    /* ---- Output (wraps the ANativeWindow) ---- */
    struct android_backend *ab =
        wl_container_of(server->backend, ab, backend);
    struct wlr_output *wlr_output = android_output_create(ab, window);
    if (!wlr_output) {
        goto err_alloc;
    }

    /* ---- Scene graph + output layout ---- */
    server->scene = wlr_scene_create();
    server->output_layout = wlr_output_layout_create(server->wl_display);
    server->scene_output_layout =
        wlr_scene_attach_output_layout(server->scene, server->output_layout);

    /* ---- new_output listener — wired up before backend start ---- */
    server->new_output.notify = on_new_output;
    wl_signal_add(&server->backend->events.new_output, &server->new_output);

    /* ---- Frame + request_state — set in on_new_output ---- */
    server->output_frame.notify = on_output_frame;
    server->output_request_state.notify = on_output_request_state;

    /* ---- Multi-window toplevel tracking ---- */
    wl_list_init(&server->toplevels);

    /* ---- Client tracking (for lifecycle management) ---- */
    server->client_count = 0;
    server->client_created.notify = handle_client_created;
    wl_display_add_client_created_listener(server->wl_display,
                                           &server->client_created);

    /* ---- Resize pipe (UI thread → compositor thread) ---- */
    if (pipe2(server->resize_pipe, O_CLOEXEC | O_NONBLOCK) == 0) {
        struct wl_event_loop *ev_loop =
            wl_display_get_event_loop(server->wl_display);
        server->resize_event_source = wl_event_loop_add_fd(
            ev_loop, server->resize_pipe[0], WL_EVENT_READABLE,
            on_resize_event, server);
    } else {
        wlr_log(WLR_ERROR, "Failed to create resize pipe");
        server->resize_pipe[0] = -1;
        server->resize_pipe[1] = -1;
    }
    /* ---- Pause/resume pipe (UI thread → compositor thread) ---- */
    server->paused = false;
    server->pending_resume_window = NULL;
    if (pipe2(server->pause_resume_pipe, O_CLOEXEC | O_NONBLOCK) == 0) {
        struct wl_event_loop *pr_loop =
            wl_display_get_event_loop(server->wl_display);
        server->pause_resume_event_source = wl_event_loop_add_fd(
            pr_loop, server->pause_resume_pipe[0], WL_EVENT_READABLE,
            on_pause_resume_event, server);
    } else {
        wlr_log(WLR_ERROR, "Failed to create pause_resume pipe");
        server->pause_resume_pipe[0] = -1;
        server->pause_resume_pipe[1] = -1;
    }


    /* ---- Wayland protocols ---- */
    server->compositor =
        wlr_compositor_create(server->wl_display, 6, server->renderer);
    wlr_subcompositor_create(server->wl_display);
    wlr_data_device_manager_create(server->wl_display);
    wlr_data_control_manager_v1_create(server->wl_display);
    wlr_viewporter_create(server->wl_display);
    wlr_xdg_decoration_manager_v1_create(server->wl_display);
    wlr_fractional_scale_manager_v1_create(server->wl_display, 1);
    wlr_single_pixel_buffer_manager_v1_create(server->wl_display);
    wlr_xdg_output_manager_v1_create(server->wl_display,
                                     server->output_layout);
    wlr_primary_selection_v1_device_manager_create(server->wl_display);
    server->cursor_shape_manager =
        wlr_cursor_shape_manager_v1_create(server->wl_display, 1);

    server->xdg_shell = wlr_xdg_shell_create(server->wl_display, 6);
    server->seat = wlr_seat_create(server->wl_display, "seat0");
    /* ---- Cursor (pointer image + output cursor per output) ---- */
    server->cursor = wlr_cursor_create();
    if (!server->cursor) {
        wlr_log(WLR_ERROR, "Failed to create wlr_cursor");
        goto err_alloc;
    }
    wlr_cursor_attach_output_layout(server->cursor, server->output_layout);

    server->xcursor_manager =
        wlr_xcursor_manager_create("Adwaita", 24);
    server->cursor_theme_loaded = server->xcursor_manager != NULL &&
        wlr_xcursor_manager_load(server->xcursor_manager, 1);
    if (!server->cursor_theme_loaded)
        wlr_log(WLR_INFO, "No XCursor theme found, using built-in cursor");
    cursor_set_default_image(server);

    server->cursor_request_set_cursor.notify = on_cursor_request_set_cursor;
    wl_signal_add(&server->seat->events.request_set_cursor,
                  &server->cursor_request_set_cursor);
    server->cursor_set_cursor_listener_registered = true;

    if (server->cursor_shape_manager) {
        server->cursor_request_set_shape.notify =
            on_cursor_request_set_shape;
        wl_signal_add(&server->cursor_shape_manager->events.request_set_shape,
                      &server->cursor_request_set_shape);
        server->cursor_set_shape_listener_registered = true;
    }

    server->pointer_focus_change.notify = on_pointer_focus_change;
    wl_signal_add(&server->seat->pointer_state.events.focus_change,
                  &server->pointer_focus_change);
    server->pointer_focus_listener_registered = true;

    /* Clipboard requests are accepted even when Android sync is disabled. */
    server->clipboard = clipboard_handler_create(server);
    if (!server->clipboard) {
        wlr_log(WLR_ERROR, "clipboard_handler_create failed");
        goto err_alloc;
    }

    server->new_xdg_toplevel.notify = on_new_xdg_toplevel;
    wl_signal_add(&server->xdg_shell->events.new_toplevel,
                  &server->new_xdg_toplevel);

    server->new_xdg_popup.notify = on_new_xdg_popup;
    wl_signal_add(&server->xdg_shell->events.new_popup,
                  &server->new_xdg_popup);

    /* ---- Input handler (keyboard, touch, pointer) ---- */
    if (input_handler_init(server) != 0) {
        wlr_log(WLR_ERROR, "input_handler_init failed");
        /* Non-fatal: compositor works without input forwarding */
    }

    /* ---- Text input / IME handler ---- */
    if (text_input_handler_init(server) != 0) {
        wlr_log(WLR_ERROR, "text_input_handler_init failed");
        /* Non-fatal: compositor works without text input */
    }

    /* Start AHB registry receiver — listens for AHB handles from the virgl
     * server process over a Unix domain socket. */
    const char *ahb_socket = getenv("AHB_REGISTRY_SOCKET");
    if (ahb_socket) {
        if (ahb_registry_receiver_start(ahb_socket) != 0) {
            wlr_log(WLR_ERROR, "Failed to start AHB registry receiver");
            /* Non-fatal: GPU rendering will fail but compositor can still run */
        }
    } else {
        wlr_log(WLR_INFO, "AHB_REGISTRY_SOCKET not set, AHB registry receiver disabled");
    }

#if WLR_HAS_XWAYLAND
    /* ---- XWayland (X11 app support) ---- */
    if (xwayland_enabled) {
        server->xwayland = wlr_xwayland_create(server->wl_display,
                                                server->compositor, true);
        if (server->xwayland) {
            server->new_xwayland_surface.notify = on_new_xwayland_surface;
            wl_signal_add(&server->xwayland->events.new_surface,
                          &server->new_xwayland_surface);
            wlr_xwayland_set_seat(server->xwayland, server->seat);
            wlr_log(WLR_INFO, "XWayland ready (lazy mode), DISPLAY=%s",
                    server->xwayland->display_name);
        } else {
            wlr_log(WLR_ERROR, "Failed to start XWayland");
        }
    } else {
        wlr_log(WLR_INFO, "XWayland disabled by configuration");
    }
#endif

    /* ---- Socket ---- */
    const char *socket = wl_display_add_socket_auto(server->wl_display);
    if (!socket) {
        wlr_log(WLR_ERROR, "wl_display_add_socket_auto failed");
        goto err_alloc;
    }
    server->socket_path = socket;
    wlr_log(WLR_INFO, "Wayland socket: %s", socket);

    /*
     * The Wayland socket is private — it lives in cacheDir/wayland-runtime/
     * and is accessed by the proot child process running under the same UID.
     * No chmod is needed; the default socket permissions (0755 dir, 0700 socket)
     * are sufficient for same-UID access.
     */

    /* ---- Start backend (emits new_output) ---- */
    if (!wlr_backend_start(server->backend)) {
        wlr_log(WLR_ERROR, "wlr_backend_start failed");
        goto err_alloc;
    }

    wlr_log(WLR_INFO, "Compositor server created successfully");
    return server;

err_alloc:
    if (server->cursor_set_cursor_listener_registered) {
        wl_list_remove(&server->cursor_request_set_cursor.link);
        server->cursor_set_cursor_listener_registered = false;
    }
    if (server->cursor_set_shape_listener_registered) {
        wl_list_remove(&server->cursor_request_set_shape.link);
        server->cursor_set_shape_listener_registered = false;
    }
    if (server->pointer_focus_listener_registered) {
        wl_list_remove(&server->pointer_focus_change.link);
        server->pointer_focus_listener_registered = false;
    }
    if (server->cursor_surface_destroy_listener_registered) {
        wl_list_remove(&server->cursor_surface_destroy.link);
        server->cursor_surface_destroy_listener_registered = false;
    }
    if (server->allocator) {
        wlr_allocator_destroy(server->allocator);
    }
err_renderer:
    if (server->renderer) {
        wlr_renderer_destroy(server->renderer);
    }
err_backend:
    if (server->clipboard) {
        clipboard_handler_destroy(server->clipboard);
        server->clipboard = NULL;
    }
    if (server->cursor) {
        wlr_cursor_destroy(server->cursor);
        server->cursor = NULL;
    }
    if (server->xcursor_manager) {
        wlr_xcursor_manager_destroy(server->xcursor_manager);
        server->xcursor_manager = NULL;
    }
    /* Error teardown can happen after every listener was registered. */
#if WLR_HAS_XWAYLAND
    if (server->xwayland) {
        wl_list_remove(&server->new_xwayland_surface.link);
        wlr_xwayland_destroy(server->xwayland);
        server->xwayland = NULL;
    }
#endif
    if (!wl_list_empty(&server->client_created.link))
        wl_list_remove(&server->client_created.link);
    if (!wl_list_empty(&server->new_output.link))
        wl_list_remove(&server->new_output.link);
    if (!wl_list_empty(&server->new_xdg_toplevel.link))
        wl_list_remove(&server->new_xdg_toplevel.link);
    if (!wl_list_empty(&server->new_xdg_popup.link))
        wl_list_remove(&server->new_xdg_popup.link);
    if (!wl_list_empty(&server->output_frame.link))
        wl_list_remove(&server->output_frame.link);
    if (!wl_list_empty(&server->output_request_state.link))
        wl_list_remove(&server->output_request_state.link);
    wlr_backend_destroy(server->backend);
err_display:
    wl_display_destroy(server->wl_display);
err_free:
    free(server);
    return NULL;
}

void compositor_server_run(struct compositor_server *server) {
    wlr_log(WLR_INFO, "Entering Wayland event loop");
    wl_display_run(server->wl_display);
    wlr_log(WLR_INFO, "Wayland event loop exited");
}

void compositor_server_stop(struct compositor_server *server) {
    if (server && server->wl_display) {
        wl_display_terminate(server->wl_display);
    }
}

void compositor_server_destroy(struct compositor_server *server) {
    if (!server) {
        return;
    }

    /* Tear down in reverse creation order. */
    if (server->cursor_set_cursor_listener_registered) {
        wl_list_remove(&server->cursor_request_set_cursor.link);
        server->cursor_set_cursor_listener_registered = false;
    }
    if (server->cursor_set_shape_listener_registered) {
        wl_list_remove(&server->cursor_request_set_shape.link);
        server->cursor_set_shape_listener_registered = false;
    }
    if (server->pointer_focus_listener_registered) {
        wl_list_remove(&server->pointer_focus_change.link);
        server->pointer_focus_listener_registered = false;
    }
    if (server->cursor_surface_destroy_listener_registered) {
        wl_list_remove(&server->cursor_surface_destroy.link);
        server->cursor_surface_destroy_listener_registered = false;
    }
    if (server->clipboard) {
        clipboard_handler_destroy(server->clipboard);
        server->clipboard = NULL;
    }
#if WLR_HAS_XWAYLAND
    if (server->xwayland) {
        wl_list_remove(&server->new_xwayland_surface.link);
        wlr_xwayland_destroy(server->xwayland);
        server->xwayland = NULL;
    }
#endif

    wl_list_remove(&server->client_created.link);
    wl_display_destroy_clients(server->wl_display);

    /* Clean up resize pipe. */
    if (server->resize_event_source) {
        wl_event_source_remove(server->resize_event_source);
    }
    if (server->resize_pipe[0] >= 0) close(server->resize_pipe[0]);
    if (server->resize_pipe[1] >= 0) close(server->resize_pipe[1]);
    /* Clean up pause/resume pipe. */
    if (server->pause_resume_event_source) {
        wl_event_source_remove(server->pause_resume_event_source);
    }
    if (server->pause_resume_pipe[0] >= 0) close(server->pause_resume_pipe[0]);
    if (server->pause_resume_pipe[1] >= 0) close(server->pause_resume_pipe[1]);
    if (server->pending_resume_window) {
        ANativeWindow_release(server->pending_resume_window);
        server->pending_resume_window = NULL;
    }


    /* Destroy AHB registry. */
    ahb_registry_receiver_stop();
    ahb_registry_destroy();

    /* Clean up text input handler (before input handler — depends on keyboard). */
    text_input_handler_destroy(server);

    /* Clean up input handler. */
    input_handler_destroy(server);
    /* Clean up cursor (before input handler — cursor holds pointer device). */
    if (server->cursor) {
        wlr_cursor_destroy(server->cursor);
        server->cursor = NULL;
    }
    if (server->xcursor_manager) {
        wlr_xcursor_manager_destroy(server->xcursor_manager);
        server->xcursor_manager = NULL;
    }

    /* Remove listeners before destroying the objects they reference. */
    wl_list_remove(&server->new_output.link);
    wl_list_remove(&server->new_xdg_toplevel.link);
    wl_list_remove(&server->new_xdg_popup.link);
    if (server->output) {
        wl_list_remove(&server->output_frame.link);
        wl_list_remove(&server->output_request_state.link);
    }

    /*
     * Toplevels are freed by wl_display_destroy_clients() triggering
     * on_toplevel_destroy for each connected client's surfaces.
     * Any still lingering are leaked intentionally — the server is
     * about to be freed anyway.
     */

    /* Destroy the scene first: its wlr_scene_output addon listens on the
     * output and is removed with the scene. */
    wlr_scene_node_destroy(&server->scene->tree.node);
    if (server->output_layout) {
        wlr_output_layout_destroy(server->output_layout);
        server->output_layout = NULL;
    }
    /* The output's destroy callback finalizes the wlr_output (global,
     * swapchain, addons) and frees it.  It references the allocator and the
     * renderer, so it must run before either is destroyed. */
    if (server->output) {
        wlr_output_destroy(server->output);
        server->output = NULL;
    }
    wlr_backend_destroy(server->backend);
    wlr_allocator_destroy(server->allocator);
    wlr_renderer_destroy(server->renderer);
    wl_display_destroy(server->wl_display);
    free(server);
}

const char *compositor_server_get_socket(struct compositor_server *server) {
    return server ? server->socket_path : NULL;
}

void compositor_server_resize_output(struct compositor_server *server,
                                     int width, int height) {
    if (!server || server->resize_pipe[1] < 0) return;
    server->pending_width = width;
    server->pending_height = height;
    __atomic_thread_fence(__ATOMIC_RELEASE);
    char c = 'r';
    write(server->resize_pipe[1], &c, 1);
}

void compositor_server_pause(struct compositor_server *server) {
    if (!server || server->pause_resume_pipe[1] < 0) return;
    char c = 'P';
    write(server->pause_resume_pipe[1], &c, 1);
}

void compositor_server_resume(struct compositor_server *server,
                              ANativeWindow *window) {
    if (!server || server->pause_resume_pipe[1] < 0 || !window) return;
    /* Acquire a reference for the compositor thread to consume.  A second
     * resume before the first is consumed must not leak the old window. */
    ANativeWindow_acquire(window);
    ANativeWindow *old = __atomic_exchange_n(&server->pending_resume_window,
                                             window, __ATOMIC_ACQ_REL);
    if (old)
        ANativeWindow_release(old);
    char c = 'R';
    write(server->pause_resume_pipe[1], &c, 1);
}

int compositor_server_get_client_count(struct compositor_server *server) {
    return server ? __atomic_load_n(&server->client_count, __ATOMIC_SEQ_CST) : 0;
}

const char *compositor_server_get_xwayland_display(struct compositor_server *server) {
#if WLR_HAS_XWAYLAND
    return (server && server->xwayland) ? server->xwayland->display_name : NULL;
#else
    (void)server;
    return NULL;
#endif
}

