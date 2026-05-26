/*
 * clipboard_handler.h: Wayland selection and Android clipboard bridge.
 */
#ifndef CLIPBOARD_HANDLER_H
#define CLIPBOARD_HANDLER_H

#include <stdbool.h>
#include <stddef.h>

struct compositor_server;

int clipboard_handler_init(struct compositor_server *server);
void clipboard_handler_destroy(struct compositor_server *server);
void clipboard_handler_set_android_bridge_enabled(struct compositor_server *server,
                                                  bool enabled);
int clipboard_handler_get_event_fd(struct compositor_server *server);
void clipboard_handler_set_text_from_android(struct compositor_server *server,
                                             const char *text,
                                             size_t length);

#endif /* CLIPBOARD_HANDLER_H */
