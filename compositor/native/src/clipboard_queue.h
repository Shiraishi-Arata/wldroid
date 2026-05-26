/*
 * clipboard_queue.h: bounded FIFO of Android-to-guest clipboard payloads.
 *
 * Pure-logic helper that is testable on the host without any wlroots /
 * wayland-server linkage. Lives on `struct compositor_server` (and is
 * therefore per-server, not process-global). Mutex-protected so that
 * the JNI thread (producer) and the compositor event-loop thread
 * (consumer) can hold a reference concurrently.
 *
 * Overflow policy is drop-oldest so that the freshest user action wins
 * which matches clipboard "latest wins" semantics. Pushes that exceed
 * the byte cap evict head entries one at a time until the new payload
 * fits; if the new payload alone is larger than `max_bytes` the push
 * fails and returns false.
 *
 * Threading: every public function takes the queue's mutex internally;
 * callers do not need to synchronise. `_init` and `_destroy` are not
 * thread-safe with respect to other operations on the same queue.
 */
#ifndef CLIPBOARD_QUEUE_H
#define CLIPBOARD_QUEUE_H

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>

struct clipboard_queue_entry {
    char *text;
    size_t bytes;
    struct clipboard_queue_entry *next;
};

struct clipboard_queue {
    pthread_mutex_t mutex;
    struct clipboard_queue_entry *head;
    struct clipboard_queue_entry *tail;
    size_t count;
    size_t bytes;
    size_t max_count;
    size_t max_bytes;
    bool initialised;
};

bool clipboard_queue_init(struct clipboard_queue *queue,
                          size_t max_count, size_t max_bytes);
void clipboard_queue_destroy(struct clipboard_queue *queue);

/*
 * Push a copy of `text` (length `bytes`, may contain embedded NULs) to
 * the tail of the queue. If the queue is full (count or bytes cap),
 * evicts head entries until the new payload fits. Returns true on
 * success, false on allocation failure or if `bytes > max_bytes`.
 */
bool clipboard_queue_push(struct clipboard_queue *queue,
                          const char *text, size_t bytes);

/*
 * Pop the head (oldest) entry. Returns NULL when empty. Caller takes
 * ownership of the returned entry and must free it with
 * `clipboard_queue_entry_free`.
 */
struct clipboard_queue_entry *clipboard_queue_pop_head(
        struct clipboard_queue *queue);

/*
 * Pop the tail (most recent) entry. Used to undo the last push, e.g.
 * when the wakeup write failed and the consumer thread will not see
 * the new entry. Returns NULL when empty.
 */
struct clipboard_queue_entry *clipboard_queue_pop_tail(
        struct clipboard_queue *queue);

void clipboard_queue_entry_free(struct clipboard_queue_entry *entry);

void clipboard_queue_clear(struct clipboard_queue *queue);

size_t clipboard_queue_count(struct clipboard_queue *queue);
size_t clipboard_queue_bytes(struct clipboard_queue *queue);

#endif /* CLIPBOARD_QUEUE_H */
