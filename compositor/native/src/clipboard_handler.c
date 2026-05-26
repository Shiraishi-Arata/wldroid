/*
 * clipboard_handler.c: Wayland selection and Android clipboard bridge.
 */
#define _GNU_SOURCE
#include "clipboard_handler.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/types.h>
#include <unistd.h>

#include <android/log.h>
#include <wayland-server-core.h>
#include <wlr/types/wlr_data_device.h>
#include <wlr/types/wlr_primary_selection.h>
#include <wlr/types/wlr_seat.h>
#include <wlr/util/log.h>

#include "clipboard_util.h"
#include "compositor_server.h"

#define LOG_TAG "ClipboardHandler"
#define LOGW(...) __android_log_print(ANDROID_LOG_WARN, LOG_TAG, __VA_ARGS__)

struct android_clipboard_source {
    struct wlr_data_source source;
    struct compositor_server *server;
    char *text;
    size_t text_length;
};

struct pending_android_clipboard_text {
    char *text;
    size_t bytes;
    struct pending_android_clipboard_text *next;
};

struct clipboard_read_request {
    struct compositor_server *server;
    struct wlr_data_source *source;
    struct wl_listener source_destroy;
    struct wl_event_source *event_source;
    int fd;
    char *buffer;
    size_t length;
    bool done;
};

struct android_clipboard_send_request {
    struct wl_list link;
    struct compositor_server *server;
    struct wl_event_source *event_source;
    struct wlr_data_source *source;
    struct wl_listener source_destroy;
    int fd;
    char *text;
    size_t length;
    size_t offset;
};

static const struct wlr_data_source_impl android_source_impl;

#define PENDING_ANDROID_TEXT_MAX_COUNT 16
#define PENDING_ANDROID_TEXT_MAX_BYTES (CLIPBOARD_MAX_TEXT_BYTES * 4)

static pthread_mutex_t pending_android_text_mutex = PTHREAD_MUTEX_INITIALIZER;
static struct pending_android_clipboard_text *pending_android_text_head = NULL;
static struct pending_android_clipboard_text *pending_android_text_tail = NULL;
static size_t pending_android_text_count = 0;
static size_t pending_android_text_bytes = 0;

static struct android_clipboard_source *android_source_from_source(
        struct wlr_data_source *source) {
    if (!source || source->impl != &android_source_impl) {
        return NULL;
    }
    return (struct android_clipboard_source *)((char *)source -
        offsetof(struct android_clipboard_source, source));
}

static const char *choose_source_mime_type(struct wlr_data_source *source) {
    if (!source) {
        return NULL;
    }

    const char *best = NULL;
    int best_rank = -1;
    char **mime_type;
    wl_array_for_each(mime_type, &source->mime_types) {
        int rank = clipboard_text_mime_rank(*mime_type);
        if (rank < 0) {
            continue;
        }
        if (!best || rank < best_rank) {
            best = *mime_type;
            best_rank = rank;
        }
    }
    return best;
}

static bool set_fd_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0) {
        return false;
    }
    return fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0;
}

static bool clipboard_bridge_enabled(struct compositor_server *server) {
    return server &&
        __atomic_load_n(&server->android_clipboard_bridge_enabled,
                        __ATOMIC_ACQUIRE);
}

static void clear_clipboard_event_buffer(struct compositor_server *server) {
    if (!server) {
        return;
    }
    free(server->clipboard_event_buffer);
    server->clipboard_event_buffer = NULL;
    server->clipboard_event_buffer_length = 0;
    server->clipboard_event_buffer_offset = 0;
}

static void remove_clipboard_event_write_source(struct compositor_server *server) {
    if (!server || !server->clipboard_event_write_source) {
        return;
    }
    wl_event_source_remove(server->clipboard_event_write_source);
    server->clipboard_event_write_source = NULL;
}

static void close_clipboard_event_pipe_writer(struct compositor_server *server) {
    if (!server) {
        return;
    }
    remove_clipboard_event_write_source(server);
    clear_clipboard_event_buffer(server);
    if (server->clipboard_event_pipe[1] >= 0) {
        close(server->clipboard_event_pipe[1]);
        server->clipboard_event_pipe[1] = -1;
    }
}

static void drain_clipboard_event_pipe(struct compositor_server *server) {
    if (!server || server->clipboard_event_pipe[0] < 0) {
        return;
    }

    char buffer[4096];
    for (;;) {
        ssize_t n = read(server->clipboard_event_pipe[0], buffer, sizeof(buffer));
        if (n > 0) {
            continue;
        }
        if (n == 0) {
            return;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return;
        }
        wlr_log(WLR_ERROR, "clipboard: event pipe drain failed: %s",
                strerror(errno));
        return;
    }
}

static void discard_clipboard_event_output(struct compositor_server *server) {
    if (!server) {
        return;
    }
    remove_clipboard_event_write_source(server);
    clear_clipboard_event_buffer(server);
    drain_clipboard_event_pipe(server);
}

static void flush_clipboard_event_buffer(struct compositor_server *server) {
    if (!server || server->clipboard_event_pipe[1] < 0 ||
            !server->clipboard_event_buffer) {
        return;
    }

    while (server->clipboard_event_buffer_offset <
            server->clipboard_event_buffer_length) {
        const uint8_t *data = server->clipboard_event_buffer +
            server->clipboard_event_buffer_offset;
        size_t remaining = server->clipboard_event_buffer_length -
            server->clipboard_event_buffer_offset;
        ssize_t n = write(server->clipboard_event_pipe[1], data, remaining);
        if (n > 0) {
            server->clipboard_event_buffer_offset += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return;
        }
        int err = errno;
        wlr_log(WLR_ERROR, "clipboard: event pipe write failed: %s",
                strerror(err));
        close_clipboard_event_pipe_writer(server);
        return;
    }

    remove_clipboard_event_write_source(server);
    clear_clipboard_event_buffer(server);
}

static int clipboard_event_writable(int fd, uint32_t mask, void *data) {
    (void)fd;
    struct compositor_server *server = data;
    if (!server) {
        return 0;
    }
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        close_clipboard_event_pipe_writer(server);
        return 0;
    }
    if ((mask & WL_EVENT_WRITABLE) == 0) {
        return 0;
    }
    flush_clipboard_event_buffer(server);
    return 0;
}

static void write_clipboard_event(struct compositor_server *server,
                                  const char *text, size_t length) {
    if (!clipboard_bridge_enabled(server) ||
            server->clipboard_event_pipe[1] < 0) {
        return;
    }
    if (length > UINT32_MAX ||
            length > SIZE_MAX - CLIPBOARD_FRAME_HEADER_BYTES ||
            !clipboard_frame_length_is_valid((uint32_t)length)) {
        return;
    }
    if (server->clipboard_event_buffer) {
        wlr_log(WLR_DEBUG, "clipboard: dropping event because a write is pending");
        return;
    }

    size_t frame_length = CLIPBOARD_FRAME_HEADER_BYTES + length;
    uint8_t *buffer = malloc(frame_length);
    if (!buffer) {
        return;
    }
    clipboard_frame_encode_length(buffer, (uint32_t)length);
    if (length > 0) {
        memcpy(buffer + CLIPBOARD_FRAME_HEADER_BYTES, text, length);
    }

    server->clipboard_event_buffer = buffer;
    server->clipboard_event_buffer_length = frame_length;
    server->clipboard_event_buffer_offset = 0;
    flush_clipboard_event_buffer(server);

    if (!server->clipboard_event_buffer) {
        return;
    }
    struct wl_event_loop *event_loop = wl_display_get_event_loop(server->wl_display);
    server->clipboard_event_write_source = wl_event_loop_add_fd(
        event_loop, server->clipboard_event_pipe[1], WL_EVENT_WRITABLE,
        clipboard_event_writable, server);
    if (!server->clipboard_event_write_source) {
        close_clipboard_event_pipe_writer(server);
    }
}

static bool listener_linked(struct wl_listener *listener) {
    return listener->link.next && listener->link.prev &&
        listener->link.next != &listener->link &&
        listener->link.prev != &listener->link;
}

static void clipboard_read_request_destroy(struct clipboard_read_request *request) {
    if (!request) {
        return;
    }
    if (request->event_source) {
        wl_event_source_remove(request->event_source);
        request->event_source = NULL;
    }
    if (request->fd >= 0) {
        close(request->fd);
        request->fd = -1;
    }
    if (listener_linked(&request->source_destroy)) {
        wl_list_remove(&request->source_destroy.link);
        wl_list_init(&request->source_destroy.link);
    }
    free(request->buffer);
    free(request);
}

static void clipboard_read_finish(struct clipboard_read_request *request) {
    if (!request || request->done) {
        return;
    }
    request->done = true;
    if (clipboard_bridge_enabled(request->server) &&
            request->length <= CLIPBOARD_MAX_TEXT_BYTES) {
        write_clipboard_event(request->server, request->buffer, request->length);
    }
    clipboard_read_request_destroy(request);
}

static void clipboard_read_source_destroy(struct wl_listener *listener, void *data) {
    (void)data;
    struct clipboard_read_request *request =
        wl_container_of(listener, request, source_destroy);
    clipboard_read_request_destroy(request);
}

static int clipboard_readable(int fd, uint32_t mask, void *data) {
    struct clipboard_read_request *request = data;
    if (!request) {
        return 0;
    }
    if (mask & WL_EVENT_ERROR) {
        clipboard_read_request_destroy(request);
        return 0;
    }
    if (!(mask & WL_EVENT_READABLE)) {
        if (mask & WL_EVENT_HANGUP) {
            clipboard_read_finish(request);
        }
        return 0;
    }

    bool saw_hangup = (mask & WL_EVENT_HANGUP) != 0;
    for (;;) {
        if (request->length == CLIPBOARD_MAX_TEXT_BYTES) {
            char extra;
            ssize_t n = read(fd, &extra, 1);
            if (n > 0) {
                clipboard_read_request_destroy(request);
                return 0;
            }
            if (n == 0) {
                clipboard_read_finish(request);
                return 0;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                if (saw_hangup) {
                    clipboard_read_finish(request);
                }
                return 0;
            }
            clipboard_read_request_destroy(request);
            return 0;
        }
        if (!request->buffer) {
            request->buffer = calloc(CLIPBOARD_MAX_TEXT_BYTES + 1, 1);
            if (!request->buffer) {
                clipboard_read_request_destroy(request);
                return 0;
            }
        }

        size_t remaining = CLIPBOARD_MAX_TEXT_BYTES - request->length;
        if (remaining > (size_t)SSIZE_MAX) {
            remaining = (size_t)SSIZE_MAX;
        }
        ssize_t n = read(fd, request->buffer + request->length, remaining);
        if (n > 0) {
            request->length += (size_t)n;
            request->buffer[request->length] = '\0';
            continue;
        }
        if (n == 0) {
            clipboard_read_finish(request);
            return 0;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            if (saw_hangup) {
                clipboard_read_finish(request);
            }
            return 0;
        }
        clipboard_read_request_destroy(request);
        return 0;
    }
}

static void request_source_text(struct compositor_server *server,
                                struct wlr_data_source *source) {
    if (!clipboard_bridge_enabled(server) || !source ||
            !server->seat || source != server->seat->selection_source) {
        return;
    }

    const char *mime_type = choose_source_mime_type(source);
    if (!mime_type) {
        return;
    }

    int pipefd[2] = {-1, -1};
    if (pipe2(pipefd, O_CLOEXEC) != 0) {
        wlr_log(WLR_ERROR, "clipboard: pipe2 failed");
        return;
    }
    if (!set_fd_nonblocking(pipefd[0])) {
        wlr_log(WLR_ERROR, "clipboard: failed to set read pipe nonblocking");
        close(pipefd[0]);
        close(pipefd[1]);
        return;
    }

    struct clipboard_read_request *request = calloc(1, sizeof(*request));
    if (!request) {
        close(pipefd[0]);
        close(pipefd[1]);
        return;
    }
    request->server = server;
    request->source = source;
    request->fd = pipefd[0];
    wl_list_init(&request->source_destroy.link);
    request->source_destroy.notify = clipboard_read_source_destroy;
    wl_signal_add(&source->events.destroy, &request->source_destroy);

    struct wl_event_loop *event_loop = wl_display_get_event_loop(server->wl_display);
    request->event_source = wl_event_loop_add_fd(
        event_loop, request->fd, WL_EVENT_READABLE,
        clipboard_readable, request);
    if (!request->event_source) {
        clipboard_read_request_destroy(request);
        close(pipefd[1]);
        return;
    }

    wlr_data_source_send(source, mime_type, pipefd[1]);
    pipefd[1] = -1;
}

static void handle_request_set_selection(struct wl_listener *listener, void *data) {
    struct compositor_server *server =
        wl_container_of(listener, server, request_set_selection);
    struct wlr_seat_request_set_selection_event *event = data;
    struct wlr_data_source *source = event->source;
    wlr_seat_set_selection(server->seat, source, event->serial);
    request_source_text(server, source);
}

static void android_clipboard_send_request_destroy(
        struct android_clipboard_send_request *request) {
    if (!request) {
        return;
    }
    if (request->event_source) {
        wl_event_source_remove(request->event_source);
        request->event_source = NULL;
    }
    if (request->fd >= 0) {
        close(request->fd);
        request->fd = -1;
    }
    if (listener_linked(&request->source_destroy)) {
        wl_list_remove(&request->source_destroy.link);
        wl_list_init(&request->source_destroy.link);
    }
    if (request->link.next && request->link.prev &&
            request->link.next != &request->link &&
            request->link.prev != &request->link) {
        wl_list_remove(&request->link);
        wl_list_init(&request->link);
    }
    free(request->text);
    free(request);
}

static void android_clipboard_send_source_destroy(struct wl_listener *listener,
                                                  void *data) {
    (void)data;
    struct android_clipboard_send_request *request =
        wl_container_of(listener, request, source_destroy);
    request->source = NULL;
    android_clipboard_send_request_destroy(request);
}

static void clear_android_clipboard_send_requests(struct compositor_server *server) {
    if (!server || !server->clipboard_android_send_requests.next) {
        return;
    }

    while (!wl_list_empty(&server->clipboard_android_send_requests)) {
        struct android_clipboard_send_request *request = wl_container_of(
            server->clipboard_android_send_requests.next, request, link);
        android_clipboard_send_request_destroy(request);
    }
}

static bool android_clipboard_send_flush(
        struct android_clipboard_send_request *request) {
    while (request->offset < request->length) {
        ssize_t n = write(request->fd, request->text + request->offset,
                          request->length - request->offset);
        if (n > 0) {
            request->offset += (size_t)n;
            continue;
        }
        if (n < 0 && errno == EINTR) {
            continue;
        }
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return false;
        }
        android_clipboard_send_request_destroy(request);
        return true;
    }

    android_clipboard_send_request_destroy(request);
    return true;
}

static int android_clipboard_send_writable(int fd, uint32_t mask, void *data) {
    (void)fd;
    struct android_clipboard_send_request *request = data;
    if (!request) {
        return 0;
    }
    if (mask & (WL_EVENT_HANGUP | WL_EVENT_ERROR)) {
        android_clipboard_send_request_destroy(request);
        return 0;
    }
    if (!(mask & WL_EVENT_WRITABLE)) {
        return 0;
    }

    android_clipboard_send_flush(request);
    return 0;
}

static void android_clipboard_send_text(struct android_clipboard_source *source,
                                        int32_t fd) {
    struct compositor_server *server = source ? source->server : NULL;
    const char *text = source ? source->text : NULL;
    if (!server || !clipboard_bridge_enabled(server) || fd < 0) {
        if (fd >= 0) {
            close(fd);
        }
        return;
    }
    if (!set_fd_nonblocking(fd)) {
        close(fd);
        return;
    }

    struct android_clipboard_send_request *request = calloc(1, sizeof(*request));
    if (!request) {
        close(fd);
        return;
    }
    request->server = server;
    request->source = &source->source;
    request->fd = fd;
    request->length = source->text_length;
    request->text = malloc(request->length + 1);
    if (!request->text) {
        android_clipboard_send_request_destroy(request);
        return;
    }
    if (request->length > 0) {
        memcpy(request->text, text, request->length);
    }
    request->text[request->length] = '\0';
    wl_list_init(&request->link);
    wl_list_init(&request->source_destroy.link);
    request->source_destroy.notify = android_clipboard_send_source_destroy;
    wl_signal_add(&source->source.events.destroy, &request->source_destroy);
    wl_list_insert(&server->clipboard_android_send_requests, &request->link);

    struct wl_event_loop *event_loop = wl_display_get_event_loop(server->wl_display);
    if (android_clipboard_send_flush(request)) {
        return;
    }

    request->event_source = wl_event_loop_add_fd(
        event_loop, request->fd, WL_EVENT_WRITABLE,
        android_clipboard_send_writable, request);
    if (!request->event_source) {
        android_clipboard_send_request_destroy(request);
        return;
    }
}

static void handle_request_set_primary_selection(struct wl_listener *listener,
                                                 void *data) {
    struct compositor_server *server =
        wl_container_of(listener, server, request_set_primary_selection);
    struct wlr_seat_request_set_primary_selection_event *event = data;
    wlr_seat_set_primary_selection(server->seat, event->source, event->serial);
}

static void android_source_send(struct wlr_data_source *source,
                                const char *mime_type, int32_t fd) {
    struct android_clipboard_source *android_source = android_source_from_source(source);
    if (!android_source) {
        close(fd);
        return;
    }
    if (clipboard_text_mime_rank(mime_type) < 0) {
        close(fd);
        return;
    }
    android_clipboard_send_text(android_source, fd);
}

static void android_source_destroy(struct wlr_data_source *source) {
    struct android_clipboard_source *android_source = android_source_from_source(source);
    if (!android_source) {
        return;
    }
    android_source->server = NULL;
    free(android_source->text);
    free(android_source);
}

static const struct wlr_data_source_impl android_source_impl = {
    .send = android_source_send,
    .destroy = android_source_destroy,
};

static bool android_source_add_mime(struct android_clipboard_source *source,
                                    const char *mime_type) {
    char **slot = wl_array_add(&source->source.mime_types, sizeof(char *));
    if (!slot) {
        return false;
    }
    *slot = strdup(mime_type);
    if (!*slot) {
        source->source.mime_types.size -= sizeof(char *);
        return false;
    }
    return true;
}

static struct android_clipboard_source *android_source_create(
        struct compositor_server *server, const char *text, size_t length) {
    struct android_clipboard_source *source = calloc(1, sizeof(*source));
    if (!source) {
        return NULL;
    }
    wlr_data_source_init(&source->source, &android_source_impl);
    source->server = server;
    source->text_length = length;
    source->text = malloc(length + 1);
    if (!source->text) {
        wlr_data_source_destroy(&source->source);
        return NULL;
    }
    if (length > 0) {
        memcpy(source->text, text, length);
    }
    source->text[length] = '\0';
    if (!android_source_add_mime(source, "text/plain;charset=utf-8") ||
            !android_source_add_mime(source, "text/plain") ||
            !android_source_add_mime(source, "UTF8_STRING") ||
            !android_source_add_mime(source, "TEXT") ||
            !android_source_add_mime(source, "STRING")) {
        wlr_data_source_destroy(&source->source);
        return NULL;
    }
    return source;
}

static void set_text_from_android_on_event_loop(struct compositor_server *server,
                                                const char *text,
                                                size_t length) {
    if (!server || !server->seat || !clipboard_bridge_enabled(server) || !text) {
        return;
    }

    struct android_clipboard_source *source = android_source_create(server, text, length);
    if (!source) {
        return;
    }

    uint32_t serial = wl_display_next_serial(server->wl_display);
    wlr_seat_set_selection(server->seat, &source->source, serial);
}

static bool enqueue_android_clipboard_text(const char *text, size_t length) {
    struct pending_android_clipboard_text *pending = calloc(1, sizeof(*pending));
    if (!pending) {
        return false;
    }
    pending->text = malloc(length + 1);
    if (!pending->text) {
        free(pending);
        return false;
    }
    if (length > 0) {
        memcpy(pending->text, text, length);
    }
    pending->text[length] = '\0';
    pending->bytes = length;

    pthread_mutex_lock(&pending_android_text_mutex);
    if (pending_android_text_count >= PENDING_ANDROID_TEXT_MAX_COUNT ||
            pending_android_text_bytes + pending->bytes >
            PENDING_ANDROID_TEXT_MAX_BYTES) {
        pthread_mutex_unlock(&pending_android_text_mutex);
        LOGW("Dropping Android clipboard text: pending queue full");
        free(pending->text);
        free(pending);
        return false;
    }
    if (pending_android_text_tail) {
        pending_android_text_tail->next = pending;
    } else {
        pending_android_text_head = pending;
    }
    pending_android_text_tail = pending;
    pending_android_text_count++;
    pending_android_text_bytes += pending->bytes;
    pthread_mutex_unlock(&pending_android_text_mutex);
    return true;
}

static struct pending_android_clipboard_text *pop_android_clipboard_text(void) {
    pthread_mutex_lock(&pending_android_text_mutex);
    struct pending_android_clipboard_text *pending = pending_android_text_head;
    if (pending) {
        pending_android_text_head = pending->next;
        if (!pending_android_text_head) {
            pending_android_text_tail = NULL;
        }
        pending_android_text_count--;
        pending_android_text_bytes -= pending->bytes;
    }
    pthread_mutex_unlock(&pending_android_text_mutex);
    return pending;
}

static void clear_pending_android_clipboard_text(void) {
    struct pending_android_clipboard_text *pending;
    while ((pending = pop_android_clipboard_text()) != NULL) {
        free(pending->text);
        free(pending);
    }
}

static int on_clipboard_command_event(int fd, uint32_t mask, void *data) {
    struct compositor_server *server = data;
    if (mask & WL_EVENT_ERROR) {
        wlr_log(WLR_ERROR, "clipboard: command pipe error");
        return 0;
    }

    bool disable_requested = false;
    if (mask & WL_EVENT_READABLE) {
        char buf[64];
        for (;;) {
            ssize_t n = read(fd, buf, sizeof(buf));
            if (n > 0) {
                for (ssize_t i = 0; i < n; i++) {
                    if (buf[i] == 'd') {
                        disable_requested = true;
                    }
                }
                continue;
            }
            if (n == 0) {
                break;
            }
            if (errno == EINTR) {
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                break;
            }
            wlr_log(WLR_ERROR, "clipboard: command pipe read failed: %s",
                    strerror(errno));
            return 0;
        }
    }

    if (disable_requested) {
        clear_android_clipboard_send_requests(server);
        discard_clipboard_event_output(server);
    }

    if (!clipboard_bridge_enabled(server)) {
        clear_android_clipboard_send_requests(server);
        discard_clipboard_event_output(server);
        return 0;
    }

    struct pending_android_clipboard_text *pending;
    while ((pending = pop_android_clipboard_text()) != NULL) {
        set_text_from_android_on_event_loop(server, pending->text, pending->bytes);
        free(pending->text);
        free(pending);
    }
    return 0;
}

static bool wake_clipboard_command_loop(struct compositor_server *server,
                                        char command) {
    if (!server || server->clipboard_command_pipe[1] < 0 ||
            !server->clipboard_command_event_source) {
        return false;
    }
    for (;;) {
        ssize_t rc = write(server->clipboard_command_pipe[1], &command, 1);
        if (rc == 1 ||
                (rc < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))) {
            return true;
        }
        if (rc < 0 && errno == EINTR) {
            continue;
        }
        wlr_log(WLR_ERROR, "clipboard: command pipe wake failed: %s",
                strerror(errno));
        return false;
    }
}

int clipboard_handler_init(struct compositor_server *server) {
    if (!server || !server->seat) {
        return -1;
    }

    __atomic_store_n(&server->android_clipboard_bridge_enabled, false,
                     __ATOMIC_RELEASE);
    server->clipboard_event_pipe[0] = -1;
    server->clipboard_event_pipe[1] = -1;
    server->clipboard_command_pipe[0] = -1;
    server->clipboard_command_pipe[1] = -1;
    server->clipboard_command_event_source = NULL;
    wl_list_init(&server->clipboard_android_send_requests);
    server->request_set_selection.notify = NULL;
    server->request_set_primary_selection.notify = NULL;
    wl_list_init(&server->request_set_selection.link);
    wl_list_init(&server->request_set_primary_selection.link);
    clear_pending_android_clipboard_text();

    server->clipboard_event_write_source = NULL;
    server->clipboard_event_buffer = NULL;
    server->clipboard_event_buffer_length = 0;
    server->clipboard_event_buffer_offset = 0;
    if (pipe2(server->clipboard_event_pipe, O_CLOEXEC | O_NONBLOCK) == 0) {
        if (!set_fd_nonblocking(server->clipboard_event_pipe[1])) {
            wlr_log(WLR_ERROR, "clipboard: failed to set event pipe nonblocking");
            close(server->clipboard_event_pipe[0]);
            close(server->clipboard_event_pipe[1]);
            server->clipboard_event_pipe[0] = -1;
            server->clipboard_event_pipe[1] = -1;
        }
    } else {
        int err = errno;
        wlr_log(WLR_ERROR, "clipboard: failed to create event pipe: %s",
                strerror(err));
        server->clipboard_event_pipe[0] = -1;
        server->clipboard_event_pipe[1] = -1;
    }
    if (pipe2(server->clipboard_command_pipe, O_CLOEXEC | O_NONBLOCK) == 0) {
        struct wl_event_loop *event_loop = wl_display_get_event_loop(server->wl_display);
        server->clipboard_command_event_source = wl_event_loop_add_fd(
            event_loop, server->clipboard_command_pipe[0], WL_EVENT_READABLE,
            on_clipboard_command_event, server);
        if (!server->clipboard_command_event_source) {
            wlr_log(WLR_ERROR, "clipboard: failed to add command event source");
            close(server->clipboard_command_pipe[0]);
            close(server->clipboard_command_pipe[1]);
            server->clipboard_command_pipe[0] = -1;
            server->clipboard_command_pipe[1] = -1;
        }
    } else {
        int err = errno;
        wlr_log(WLR_ERROR, "clipboard: failed to create command pipe: %s",
                strerror(err));
        server->clipboard_command_pipe[0] = -1;
        server->clipboard_command_pipe[1] = -1;
    }

    server->request_set_selection.notify = handle_request_set_selection;
    wl_signal_add(&server->seat->events.request_set_selection,
                  &server->request_set_selection);
    server->request_set_primary_selection.notify = handle_request_set_primary_selection;
    wl_signal_add(&server->seat->events.request_set_primary_selection,
                  &server->request_set_primary_selection);

    return 0;
}

void clipboard_handler_destroy(struct compositor_server *server) {
    if (!server) {
        return;
    }
    if (server->request_set_selection.notify &&
            listener_linked(&server->request_set_selection)) {
        wl_list_remove(&server->request_set_selection.link);
        wl_list_init(&server->request_set_selection.link);
        server->request_set_selection.notify = NULL;
    }
    if (server->request_set_primary_selection.notify &&
            listener_linked(&server->request_set_primary_selection)) {
        wl_list_remove(&server->request_set_primary_selection.link);
        wl_list_init(&server->request_set_primary_selection.link);
        server->request_set_primary_selection.notify = NULL;
    }
    clear_android_clipboard_send_requests(server);
    if (server->clipboard_command_event_source) {
        wl_event_source_remove(server->clipboard_command_event_source);
        server->clipboard_command_event_source = NULL;
    }
    if (server->clipboard_command_pipe[0] >= 0) {
        close(server->clipboard_command_pipe[0]);
        server->clipboard_command_pipe[0] = -1;
    }
    if (server->clipboard_command_pipe[1] >= 0) {
        close(server->clipboard_command_pipe[1]);
        server->clipboard_command_pipe[1] = -1;
    }
    if (server->clipboard_event_pipe[0] >= 0) {
        close(server->clipboard_event_pipe[0]);
        server->clipboard_event_pipe[0] = -1;
    }
    close_clipboard_event_pipe_writer(server);
    clear_pending_android_clipboard_text();
    __atomic_store_n(&server->android_clipboard_bridge_enabled, false,
                     __ATOMIC_RELEASE);
}

void clipboard_handler_set_android_bridge_enabled(struct compositor_server *server,
                                                  bool enabled) {
    if (!server) {
        return;
    }
    __atomic_store_n(&server->android_clipboard_bridge_enabled, enabled,
                     __ATOMIC_RELEASE);
    if (!enabled) {
        clear_pending_android_clipboard_text();
        (void)wake_clipboard_command_loop(server, 'd');
    }
}

int clipboard_handler_get_event_fd(struct compositor_server *server) {
    if (!server) {
        return -1;
    }
    return server->clipboard_event_pipe[0];
}

void clipboard_handler_set_text_from_android(struct compositor_server *server,
                                             const char *text,
                                             size_t length) {
    if (!clipboard_bridge_enabled(server) || !text) {
        return;
    }
    if (length > UINT32_MAX ||
            !clipboard_frame_length_is_valid((uint32_t)length)) {
        LOGW("Dropping oversized Android clipboard text");
        return;
    }
    if (!enqueue_android_clipboard_text(text, length)) {
        return;
    }
    if (!wake_clipboard_command_loop(server, 't')) {
        clear_pending_android_clipboard_text();
    }
}
