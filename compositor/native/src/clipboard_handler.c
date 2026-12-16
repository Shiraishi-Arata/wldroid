/*
 * clipboard_handler.c — Bidirectional Android/Wayland text clipboard sync
 *
 * Android producers use a mutex-protected queue and a nonblocking wakeup pipe.
 * Wayland source transfers and all calls into wlroots stay on the compositor
 * event-loop thread. Large transfers use nonblocking fd event sources.
 */
#define _GNU_SOURCE
#include "clipboard_handler.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <unistd.h>

#include <wayland-server-core.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/log.h>

#include "compositor_server.h"

#define CLIPBOARD_MAX_BYTES (64u * 1024u * 1024u)

static const struct wlr_data_source_impl android_source_impl;

struct clipboard_text {
    char *data;
    size_t length;
    size_t references;
};

enum clipboard_command_type {
    CLIPBOARD_COMMAND_SET_ENABLED,
    CLIPBOARD_COMMAND_SET_TEXT,
};

struct clipboard_command {
    struct wl_list link;
    enum clipboard_command_type type;
    bool enabled;
    struct clipboard_text *text;
};

struct android_data_source {
    struct wlr_data_source source;
    struct clipboard_handler *handler;
    struct clipboard_text *text;
};

struct clipboard_send {
    struct wl_list link;
    struct clipboard_text *text;
    size_t offset;
    int fd;
    struct wl_event_source *event_source;
};

struct clipboard_read {
    struct clipboard_handler *handler;
    struct wlr_data_source *source;
    struct wl_listener source_destroy;
    char *data;
    size_t length;
    size_t capacity;
    int fd;
    struct wl_event_source *event_source;
};

struct clipboard_output {
    struct wl_list link;
    unsigned char header[4];
    size_t header_offset;
    char *data;
    size_t length;
    size_t data_offset;
};

struct clipboard_handler {
    struct compositor_server *server;

    struct wl_listener request_set_selection;
    struct wl_listener set_selection;

    pthread_mutex_t command_mutex;
    struct wl_list commands;
    int command_pipe[2];
    struct wl_event_source *command_event_source;

    int android_pipe[2];
    struct wl_event_source *android_event_source;
    struct wl_list outputs;

    struct wl_list sends;
    struct android_data_source *android_source;
    struct clipboard_read *read;
    bool enabled;
};

static struct clipboard_text *clipboard_text_create(void *data, size_t length) {
    struct clipboard_text *text = calloc(1, sizeof(*text));
    if (!text) {
        return NULL;
    }
    text->data = data;
    text->length = length;
    text->references = 1;
    return text;
}

static void clipboard_text_retain(struct clipboard_text *text) {
    text->references++;
}

static void clipboard_text_release(struct clipboard_text *text) {
    if (!text) {
        return;
    }
    if (--text->references == 0) {
        free(text->data);
        free(text);
    }
}

static void android_source_destroy(struct wlr_data_source *base) {
    struct android_data_source *source =
        wl_container_of(base, source, source);
    if (source->handler->android_source == source) {
        source->handler->android_source = NULL;
    }
    clipboard_text_release(source->text);
    free(source);
}

static void clipboard_send_destroy(struct clipboard_send *send) {
    wl_list_remove(&send->link);
    if (send->event_source) {
        wl_event_source_remove(send->event_source);
    }
    if (send->fd >= 0) {
        close(send->fd);
    }
    clipboard_text_release(send->text);
    free(send);
}

static int on_android_source_send_event(int fd, uint32_t mask, void *data) {
    struct clipboard_send *send = data;
    (void)fd;

    if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
        clipboard_send_destroy(send);
        return 0;
    }

    while (send->offset < send->text->length) {
        ssize_t written = write(send->fd, send->text->data + send->offset,
            send->text->length - send->offset);
        if (written > 0) {
            send->offset += (size_t)written;
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return 0;
        }
        clipboard_send_destroy(send);
        return 0;
    }

    clipboard_send_destroy(send);
    return 0;
}

static void android_source_send(struct wlr_data_source *base,
                                const char *mime_type, int32_t fd) {
    struct android_data_source *source =
        wl_container_of(base, source, source);
    struct clipboard_handler *handler = source->handler;

    if (strcasecmp(mime_type, "text/plain;charset=utf-8") != 0 &&
            strcasecmp(mime_type, "text/plain") != 0) {
        close(fd);
        return;
    }

    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        close(fd);
        return;
    }

    struct clipboard_send *send = calloc(1, sizeof(*send));
    if (!send) {
        close(fd);
        return;
    }
    send->text = source->text;
    clipboard_text_retain(send->text);
    send->fd = fd;
    wl_list_insert(&handler->sends, &send->link);

    if (send->text->length == 0) {
        clipboard_send_destroy(send);
        return;
    }

    struct wl_event_loop *loop =
        wl_display_get_event_loop(handler->server->wl_display);
    send->event_source = wl_event_loop_add_fd(loop, fd, WL_EVENT_WRITABLE,
        on_android_source_send_event, send);
    if (!send->event_source) {
        clipboard_send_destroy(send);
    }
}

static bool android_source_add_mime(struct android_data_source *source,
                                    const char *mime_type) {
    char **mime = wl_array_add(&source->source.mime_types, sizeof(*mime));
    if (!mime) {
        return false;
    }
    *mime = strdup(mime_type);
    return *mime != NULL;
}

static struct android_data_source *android_source_create(
        struct clipboard_handler *handler, struct clipboard_text *text) {
    struct android_data_source *source = calloc(1, sizeof(*source));
    if (!source) {
        return NULL;
    }
    source->handler = handler;
    source->text = text;
    wlr_data_source_init(&source->source, &android_source_impl);
    if (!android_source_add_mime(source, "text/plain;charset=utf-8") ||
            !android_source_add_mime(source, "text/plain")) {
        /* Ownership stays with the caller on every creation failure. */
        source->text = NULL;
        wlr_data_source_destroy(&source->source);
        return NULL;
    }
    return source;
}

static const struct wlr_data_source_impl android_source_impl = {
    .send = android_source_send,
    .destroy = android_source_destroy,
};

static void clipboard_read_destroy(struct clipboard_read *read) {
    struct clipboard_handler *handler = read->handler;
    if (handler->read == read) {
        handler->read = NULL;
    }
    if (read->source) {
        wl_list_remove(&read->source_destroy.link);
        read->source = NULL;
    }
    if (read->event_source) {
        wl_event_source_remove(read->event_source);
    }
    if (read->fd >= 0) {
        close(read->fd);
    }
    free(read->data);
    free(read);
}

static void on_read_source_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct clipboard_read *read =
        wl_container_of(listener, read, source_destroy);
    /* The source is being destroyed; never retain or compare its address. */
    read->source = NULL;
    wl_list_remove(&read->source_destroy.link);
    clipboard_read_destroy(read);
}

static void clipboard_output_destroy(struct clipboard_output *output) {
    wl_list_remove(&output->link);
    free(output->data);
    free(output);
}

static void clipboard_outputs_clear(struct clipboard_handler *handler) {
    struct clipboard_output *output, *tmp;
    wl_list_for_each_safe(output, tmp, &handler->outputs, link) {
        clipboard_output_destroy(output);
    }
    if (handler->android_event_source) {
        wl_event_source_fd_update(handler->android_event_source, 0);
    }
}

static int update_android_output_events(struct clipboard_handler *handler) {
    if (!handler->android_event_source) {
        return -1;
    }
    uint32_t events = wl_list_empty(&handler->outputs) ? 0 : WL_EVENT_WRITABLE;
    return wl_event_source_fd_update(handler->android_event_source, events);
}

static void queue_android_output(struct clipboard_handler *handler,
                                 char *data, size_t length) {
    if (handler->android_pipe[1] < 0) {
        free(data);
        return;
    }

    struct clipboard_output *output = calloc(1, sizeof(*output));
    if (!output) {
        free(data);
        return;
    }
    output->header[0] = (unsigned char)((length >> 24) & 0xff);
    output->header[1] = (unsigned char)((length >> 16) & 0xff);
    output->header[2] = (unsigned char)((length >> 8) & 0xff);
    output->header[3] = (unsigned char)(length & 0xff);
    output->data = data;
    output->length = length;
    wl_list_insert(handler->outputs.prev, &output->link);
    if (update_android_output_events(handler) < 0) {
        clipboard_output_destroy(output);
    }
}

static int on_android_output_event(int fd, uint32_t mask, void *data) {
    struct clipboard_handler *handler = data;
    (void)fd;

    if (mask & (WL_EVENT_ERROR | WL_EVENT_HANGUP)) {
        clipboard_outputs_clear(handler);
        return 0;
    }

    while (!wl_list_empty(&handler->outputs)) {
        struct clipboard_output *output =
            wl_container_of(handler->outputs.next, output, link);

        while (output->header_offset < sizeof(output->header)) {
            ssize_t written = write(handler->android_pipe[1],
                output->header + output->header_offset,
                sizeof(output->header) - output->header_offset);
            if (written > 0) {
                output->header_offset += (size_t)written;
                continue;
            }
            if (written < 0 && errno == EINTR) {
                continue;
            }
            if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return 0;
            }
            clipboard_outputs_clear(handler);
            return 0;
        }

        while (output->data_offset < output->length) {
            ssize_t written = write(handler->android_pipe[1],
                output->data + output->data_offset,
                output->length - output->data_offset);
            if (written > 0) {
                output->data_offset += (size_t)written;
                continue;
            }
            if (written < 0 && errno == EINTR) {
                continue;
            }
            if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                return 0;
            }
            clipboard_outputs_clear(handler);
            return 0;
        }

        clipboard_output_destroy(output);
    }

    update_android_output_events(handler);
    return 0;
}

static void finish_wayland_read(struct clipboard_read *read) {
    struct clipboard_handler *handler = read->handler;
    struct wlr_data_source *source = read->source;

    if (handler->enabled && source &&
            handler->server->seat->selection_source == source) {
        char *data = read->data;
        read->data = NULL;
        queue_android_output(handler, data, read->length);
    }
    clipboard_read_destroy(read);
}

static bool grow_read_buffer(struct clipboard_read *read) {
    if (read->capacity >= CLIPBOARD_MAX_BYTES) {
        return true;
    }

    size_t capacity = read->capacity ? read->capacity * 2 : 8192;
    if (capacity > CLIPBOARD_MAX_BYTES) {
        capacity = CLIPBOARD_MAX_BYTES;
    }
    char *data = realloc(read->data, capacity);
    if (!data) {
        return false;
    }
    read->data = data;
    read->capacity = capacity;
    return true;
}

static int on_wayland_read_event(int fd, uint32_t mask, void *data) {
    struct clipboard_read *transfer = data;
    (void)fd;

    if (mask & WL_EVENT_ERROR) {
        clipboard_read_destroy(transfer);
        return 0;
    }

    for (;;) {
        if (transfer->length == transfer->capacity &&
                transfer->capacity == CLIPBOARD_MAX_BYTES) {
            char extra;
            ssize_t count = read(transfer->fd, &extra, 1);
            if (count > 0) {
                wlr_log(WLR_ERROR,
                    "clipboard: Wayland text exceeds the %u-byte limit",
                    CLIPBOARD_MAX_BYTES);
                clipboard_read_destroy(transfer);
                return 0;
            }
            if (count == 0) {
                finish_wayland_read(transfer);
                return 0;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0;
            }
            clipboard_read_destroy(transfer);
            return 0;
        }

        if (!grow_read_buffer(transfer)) {
            clipboard_read_destroy(transfer);
            return 0;
        }

        ssize_t count = read(transfer->fd, transfer->data + transfer->length,
            transfer->capacity - transfer->length);
        if (count > 0) {
            transfer->length += (size_t)count;
            continue;
        }
        if (count == 0) {
            finish_wayland_read(transfer);
            return 0;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        clipboard_read_destroy(transfer);
        return 0;
    }
}

static const char *selection_text_mime(struct wlr_data_source *source) {
    static const char *const priorities[] = {
        "text/plain;charset=utf-8",
        "text/plain",
        "text/html;charset=utf-8",
        "text/html",
    };

    for (size_t i = 0; i < sizeof(priorities) / sizeof(priorities[0]); ++i) {
        char **mime;
        wl_array_for_each(mime, &source->mime_types) {
            if (*mime && strcasecmp(*mime, priorities[i]) == 0) {
                return priorities[i];
            }
        }
    }
    return NULL;
}

static void start_wayland_read(struct clipboard_handler *handler,
                               struct wlr_data_source *source) {
    if (handler->read) {
        clipboard_read_destroy(handler->read);
    }
    if (!handler->enabled || !source || source->impl == &android_source_impl) {
        return;
    }

    const char *mime_type = selection_text_mime(source);
    if (!mime_type) {
        return;
    }

    int fds[2];
    if (pipe2(fds, O_CLOEXEC | O_NONBLOCK) != 0) {
        return;
    }

    struct clipboard_read *read = calloc(1, sizeof(*read));
    if (!read) {
        close(fds[0]);
        close(fds[1]);
        return;
    }
    read->handler = handler;
    read->source = source;
    read->fd = fds[0];
    read->source_destroy.notify = on_read_source_destroy;
    wl_signal_add(&source->events.destroy, &read->source_destroy);

    struct wl_event_loop *loop =
        wl_display_get_event_loop(handler->server->wl_display);
    read->event_source = wl_event_loop_add_fd(loop, fds[0],
        WL_EVENT_READABLE, on_wayland_read_event, read);
    if (!read->event_source) {
        close(fds[1]);
        clipboard_read_destroy(read);
        return;
    }

    handler->read = read;
    /* wlroots closes its copy after forwarding the fd to the Wayland client. */
    wlr_data_source_send(source, mime_type, fds[1]);
}

static void on_request_set_selection(struct wl_listener *listener, void *data) {
    struct clipboard_handler *handler =
        wl_container_of(listener, handler, request_set_selection);
    struct wlr_seat_request_set_selection_event *event = data;

    /* Accept every client request, even when Android synchronization is off. */
    wlr_seat_set_selection(handler->server->seat, event->source, event->serial);
}

static void on_set_selection(struct wl_listener *listener, void *data) {
    (void)data;
    struct clipboard_handler *handler =
        wl_container_of(listener, handler, set_selection);
    start_wayland_read(handler, handler->server->seat->selection_source);
}

static int queue_command(struct clipboard_handler *handler,
                         struct clipboard_command *command) {
    pthread_mutex_lock(&handler->command_mutex);
    wl_list_insert(handler->commands.prev, &command->link);
    pthread_mutex_unlock(&handler->command_mutex);

    char byte = 'c';
    ssize_t result;
    do {
        result = write(handler->command_pipe[1], &byte, 1);
    } while (result < 0 && errno == EINTR);
    if (result < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
        return -1;
    }
    return 0;
}

int clipboard_handler_set_enabled(struct clipboard_handler *handler,
                                  bool enabled) {
    if (!handler) {
        return -1;
    }
    struct clipboard_command *command = calloc(1, sizeof(*command));
    if (!command) {
        return -1;
    }
    command->type = CLIPBOARD_COMMAND_SET_ENABLED;
    command->enabled = enabled;
    if (queue_command(handler, command) < 0) {
        /* The event loop still owns queued commands; only a wakeup was lost. */
        return -1;
    }
    return 0;
}

int clipboard_handler_set_android_text(struct clipboard_handler *handler,
                                       void *data, size_t length) {
    if (!handler || length > CLIPBOARD_MAX_BYTES) {
        free(data);
        return -1;
    }

    struct clipboard_text *text = clipboard_text_create(data, length);
    if (!text) {
        free(data);
        return -1;
    }
    struct clipboard_command *command = calloc(1, sizeof(*command));
    if (!command) {
        clipboard_text_release(text);
        return -1;
    }
    command->type = CLIPBOARD_COMMAND_SET_TEXT;
    command->text = text;
    if (queue_command(handler, command) < 0) {
        return -1;
    }
    return 0;
}

static void process_command(struct clipboard_handler *handler,
                            struct clipboard_command *command) {
    if (command->type == CLIPBOARD_COMMAND_SET_ENABLED) {
        handler->enabled = command->enabled;
        if (!handler->enabled) {
            if (handler->read) {
                clipboard_read_destroy(handler->read);
            }
            struct wlr_data_source *selection =
                handler->server->seat->selection_source;
            if (selection && selection->impl == &android_source_impl) {
                wlr_seat_set_selection(handler->server->seat, NULL,
                    wl_display_next_serial(handler->server->wl_display));
            }
        }
    } else if (command->type == CLIPBOARD_COMMAND_SET_TEXT) {
        if (handler->enabled) {
            struct android_data_source *source =
                android_source_create(handler, command->text);
            if (source) {
                command->text = NULL;
                handler->android_source = source;
                wlr_seat_set_selection(handler->server->seat, &source->source,
                    wl_display_next_serial(handler->server->wl_display));
            }
        }
        clipboard_text_release(command->text);
    }
    free(command);
}

static int on_command_event(int fd, uint32_t mask, void *data) {
    struct clipboard_handler *handler = data;
    (void)mask;

    char buffer[32];
    for (;;) {
        ssize_t count = read(fd, buffer, sizeof(buffer));
        if (count > 0) {
            continue;
        }
        if (count < 0 && errno == EINTR) {
            continue;
        }
        break;
    }

    struct wl_list commands;
    wl_list_init(&commands);
    pthread_mutex_lock(&handler->command_mutex);
    wl_list_insert_list(&commands, &handler->commands);
    wl_list_init(&handler->commands);
    pthread_mutex_unlock(&handler->command_mutex);

    struct clipboard_command *command, *tmp;
    wl_list_for_each_safe(command, tmp, &commands, link) {
        wl_list_remove(&command->link);
        process_command(handler, command);
    }
    return 0;
}

struct clipboard_handler *clipboard_handler_create(
        struct compositor_server *server) {
    if (!server || !server->seat) {
        return NULL;
    }

    struct clipboard_handler *handler = calloc(1, sizeof(*handler));
    if (!handler) {
        return NULL;
    }
    handler->server = server;
    handler->command_pipe[0] = -1;
    handler->command_pipe[1] = -1;
    handler->android_pipe[0] = -1;
    handler->android_pipe[1] = -1;
    handler->read = NULL;
    handler->enabled = false;
    wl_list_init(&handler->request_set_selection.link);
    wl_list_init(&handler->set_selection.link);
    wl_list_init(&handler->commands);
    wl_list_init(&handler->outputs);
    wl_list_init(&handler->sends);
    if (pthread_mutex_init(&handler->command_mutex, NULL) != 0) {
        free(handler);
        return NULL;
    }

    if (pipe2(handler->command_pipe, O_CLOEXEC | O_NONBLOCK) != 0 ||
            pipe2(handler->android_pipe, O_CLOEXEC | O_NONBLOCK) != 0) {
        clipboard_handler_destroy(handler);
        return NULL;
    }

    struct wl_event_loop *loop = wl_display_get_event_loop(server->wl_display);
    handler->command_event_source = wl_event_loop_add_fd(loop,
        handler->command_pipe[0], WL_EVENT_READABLE, on_command_event, handler);
    handler->android_event_source = wl_event_loop_add_fd(loop,
        handler->android_pipe[1], 0, on_android_output_event, handler);
    if (!handler->command_event_source || !handler->android_event_source) {
        clipboard_handler_destroy(handler);
        return NULL;
    }

    handler->request_set_selection.notify = on_request_set_selection;
    wl_signal_add(&server->seat->events.request_set_selection,
        &handler->request_set_selection);
    handler->set_selection.notify = on_set_selection;
    wl_signal_add(&server->seat->events.set_selection, &handler->set_selection);
    return handler;
}

void clipboard_handler_destroy(struct clipboard_handler *handler) {
    if (!handler) {
        return;
    }

    if (!wl_list_empty(&handler->request_set_selection.link)) {
        wl_list_remove(&handler->request_set_selection.link);
    }
    if (!wl_list_empty(&handler->set_selection.link)) {
        wl_list_remove(&handler->set_selection.link);
    }

    struct wlr_data_source *selection = handler->server->seat->selection_source;
    if (selection && selection->impl == &android_source_impl) {
        wlr_seat_set_selection(handler->server->seat, NULL,
            wl_display_next_serial(handler->server->wl_display));
    }
    if (handler->read) {
        clipboard_read_destroy(handler->read);
    }

    struct clipboard_send *send, *send_tmp;
    wl_list_for_each_safe(send, send_tmp, &handler->sends, link) {
        clipboard_send_destroy(send);
    }

    clipboard_outputs_clear(handler);

    if (handler->command_event_source) {
        wl_event_source_remove(handler->command_event_source);
    }
    if (handler->android_event_source) {
        wl_event_source_remove(handler->android_event_source);
    }
    if (handler->command_pipe[0] >= 0) close(handler->command_pipe[0]);
    if (handler->command_pipe[1] >= 0) close(handler->command_pipe[1]);
    if (handler->android_pipe[0] >= 0) close(handler->android_pipe[0]);
    if (handler->android_pipe[1] >= 0) close(handler->android_pipe[1]);

    pthread_mutex_lock(&handler->command_mutex);
    struct clipboard_command *command, *tmp;
    wl_list_for_each_safe(command, tmp, &handler->commands, link) {
        wl_list_remove(&command->link);
        clipboard_text_release(command->text);
        free(command);
    }
    pthread_mutex_unlock(&handler->command_mutex);
    pthread_mutex_destroy(&handler->command_mutex);
    free(handler);
}

int clipboard_handler_get_android_pipe_fd(
        const struct clipboard_handler *handler) {
    return handler ? handler->android_pipe[0] : -1;
}
