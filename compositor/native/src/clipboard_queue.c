/*
 * clipboard_queue.c: bounded FIFO of Android-to-guest clipboard payloads.
 *
 * See clipboard_queue.h for the public contract. This implementation is
 * intentionally free of wayland-server / wlroots dependencies so it can
 * be linked into the host unit test binary.
 */
#include "clipboard_queue.h"

#include <stdlib.h>
#include <string.h>

bool clipboard_queue_init(struct clipboard_queue *queue,
                          size_t max_count, size_t max_bytes) {
    if (!queue || max_count == 0 || max_bytes == 0) {
        return false;
    }
    memset(queue, 0, sizeof(*queue));
    if (pthread_mutex_init(&queue->mutex, NULL) != 0) {
        return false;
    }
    queue->max_count = max_count;
    queue->max_bytes = max_bytes;
    queue->initialised = true;
    return true;
}

static void clear_locked(struct clipboard_queue *queue) {
    struct clipboard_queue_entry *entry = queue->head;
    while (entry) {
        struct clipboard_queue_entry *next = entry->next;
        free(entry->text);
        free(entry);
        entry = next;
    }
    queue->head = NULL;
    queue->tail = NULL;
    queue->count = 0;
    queue->bytes = 0;
}

void clipboard_queue_destroy(struct clipboard_queue *queue) {
    if (!queue || !queue->initialised) {
        return;
    }
    pthread_mutex_lock(&queue->mutex);
    clear_locked(queue);
    pthread_mutex_unlock(&queue->mutex);
    pthread_mutex_destroy(&queue->mutex);
    queue->initialised = false;
}

void clipboard_queue_clear(struct clipboard_queue *queue) {
    if (!queue || !queue->initialised) {
        return;
    }
    pthread_mutex_lock(&queue->mutex);
    clear_locked(queue);
    pthread_mutex_unlock(&queue->mutex);
}

static struct clipboard_queue_entry *pop_head_locked(
        struct clipboard_queue *queue) {
    struct clipboard_queue_entry *entry = queue->head;
    if (!entry) {
        return NULL;
    }
    queue->head = entry->next;
    if (!queue->head) {
        queue->tail = NULL;
    }
    queue->count--;
    queue->bytes -= entry->bytes;
    entry->next = NULL;
    return entry;
}

static struct clipboard_queue_entry *pop_tail_locked(
        struct clipboard_queue *queue) {
    struct clipboard_queue_entry *entry = queue->tail;
    if (!entry) {
        return NULL;
    }
    if (queue->head == queue->tail) {
        queue->head = NULL;
        queue->tail = NULL;
    } else {
        struct clipboard_queue_entry *prev = queue->head;
        while (prev->next && prev->next != entry) {
            prev = prev->next;
        }
        prev->next = NULL;
        queue->tail = prev;
    }
    queue->count--;
    queue->bytes -= entry->bytes;
    entry->next = NULL;
    return entry;
}

bool clipboard_queue_push(struct clipboard_queue *queue,
                          const char *text, size_t bytes) {
    if (!queue || !queue->initialised) {
        return false;
    }
    if (bytes > queue->max_bytes) {
        return false;
    }

    struct clipboard_queue_entry *entry = calloc(1, sizeof(*entry));
    if (!entry) {
        return false;
    }
    entry->text = malloc(bytes + 1);
    if (!entry->text) {
        free(entry);
        return false;
    }
    if (bytes > 0 && text) {
        memcpy(entry->text, text, bytes);
    }
    entry->text[bytes] = '\0';
    entry->bytes = bytes;

    pthread_mutex_lock(&queue->mutex);
    /* Drop-oldest until the new payload fits (count and bytes both). */
    while (queue->count > 0 &&
            (queue->count >= queue->max_count ||
             queue->bytes + bytes > queue->max_bytes)) {
        struct clipboard_queue_entry *evicted = pop_head_locked(queue);
        pthread_mutex_unlock(&queue->mutex);
        clipboard_queue_entry_free(evicted);
        pthread_mutex_lock(&queue->mutex);
    }
    /* Append. */
    if (queue->tail) {
        queue->tail->next = entry;
    } else {
        queue->head = entry;
    }
    queue->tail = entry;
    queue->count++;
    queue->bytes += bytes;
    pthread_mutex_unlock(&queue->mutex);
    return true;
}

struct clipboard_queue_entry *clipboard_queue_pop_head(
        struct clipboard_queue *queue) {
    if (!queue || !queue->initialised) {
        return NULL;
    }
    pthread_mutex_lock(&queue->mutex);
    struct clipboard_queue_entry *entry = pop_head_locked(queue);
    pthread_mutex_unlock(&queue->mutex);
    return entry;
}

struct clipboard_queue_entry *clipboard_queue_pop_tail(
        struct clipboard_queue *queue) {
    if (!queue || !queue->initialised) {
        return NULL;
    }
    pthread_mutex_lock(&queue->mutex);
    struct clipboard_queue_entry *entry = pop_tail_locked(queue);
    pthread_mutex_unlock(&queue->mutex);
    return entry;
}

void clipboard_queue_entry_free(struct clipboard_queue_entry *entry) {
    if (!entry) {
        return;
    }
    free(entry->text);
    free(entry);
}

size_t clipboard_queue_count(struct clipboard_queue *queue) {
    if (!queue || !queue->initialised) {
        return 0;
    }
    pthread_mutex_lock(&queue->mutex);
    size_t count = queue->count;
    pthread_mutex_unlock(&queue->mutex);
    return count;
}

size_t clipboard_queue_bytes(struct clipboard_queue *queue) {
    if (!queue || !queue->initialised) {
        return 0;
    }
    pthread_mutex_lock(&queue->mutex);
    size_t bytes = queue->bytes;
    pthread_mutex_unlock(&queue->mutex);
    return bytes;
}
