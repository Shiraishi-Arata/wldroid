/*
 * clipboard_handler.h — Bidirectional Android/Wayland text clipboard sync
 */
#ifndef CLIPBOARD_HANDLER_H
#define CLIPBOARD_HANDLER_H

#include <stdbool.h>
#include <stddef.h>

struct compositor_server;
struct clipboard_handler;

/* Called during compositor setup/teardown, with no event loop running. */
struct clipboard_handler *clipboard_handler_create(
    struct compositor_server *server);
void clipboard_handler_destroy(struct clipboard_handler *handler);

/*
 * Thread-safe Android producer APIs. Commands are queued and all wlroots work
 * is performed by the compositor event loop. set_android_text() always takes
 * ownership of @data, including on failure.
 */
int clipboard_handler_set_enabled(struct clipboard_handler *handler,
                                  bool enabled);
int clipboard_handler_set_android_text(struct clipboard_handler *handler,
                                       void *data, size_t length);

/* Read end of the compositor-to-Android framed text pipe, or -1. */
int clipboard_handler_get_android_pipe_fd(
    const struct clipboard_handler *handler);

#endif /* CLIPBOARD_HANDLER_H */
