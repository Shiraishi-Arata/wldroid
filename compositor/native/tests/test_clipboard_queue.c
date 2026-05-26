/*
 * test_clipboard_queue.c — host unit tests for the pure-logic FIFO
 * defined in compositor/native/src/clipboard_queue.{h,c}.
 *
 * Covers the policy choices the deep review flagged: drop-oldest on
 * overflow (not drop-newest), per-instance state (not process-global),
 * pop-tail to undo the most recent push, and graceful no-op behaviour
 * for empty/full edge cases.
 */
#include "test_harness.h"

#include "clipboard_queue.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

static struct clipboard_queue *fresh(size_t max_count, size_t max_bytes) {
    struct clipboard_queue *q = calloc(1, sizeof(*q));
    if (!q) abort();
    if (!clipboard_queue_init(q, max_count, max_bytes)) abort();
    return q;
}

static void destroy(struct clipboard_queue *q) {
    clipboard_queue_destroy(q);
    free(q);
}

TEST(init_rejects_zero_caps) {
    struct clipboard_queue q;
    memset(&q, 0, sizeof(q));
    ASSERT_EQ(clipboard_queue_init(&q, 0, 1024), false);
    ASSERT_EQ(clipboard_queue_init(&q, 16, 0), false);
}

TEST(push_then_pop_round_trip) {
    struct clipboard_queue *q = fresh(4, 1024);
    ASSERT_TRUE(clipboard_queue_push(q, "hello", 5));
    ASSERT_EQ(clipboard_queue_count(q), 1u);
    ASSERT_EQ(clipboard_queue_bytes(q), 5u);

    struct clipboard_queue_entry *entry = clipboard_queue_pop_head(q);
    ASSERT_NOT_NULL(entry);
    ASSERT_EQ(entry->bytes, 5u);
    ASSERT_EQ(memcmp(entry->text, "hello", 5), 0);
    clipboard_queue_entry_free(entry);

    ASSERT_EQ(clipboard_queue_count(q), 0u);
    ASSERT_NULL(clipboard_queue_pop_head(q));
    destroy(q);
}

TEST(push_handles_embedded_nul_and_zero_length) {
    struct clipboard_queue *q = fresh(4, 1024);
    const char payload[] = {'a', '\0', 'b'};
    ASSERT_TRUE(clipboard_queue_push(q, payload, sizeof(payload)));
    ASSERT_TRUE(clipboard_queue_push(q, NULL, 0));
    ASSERT_EQ(clipboard_queue_count(q), 2u);

    struct clipboard_queue_entry *first = clipboard_queue_pop_head(q);
    ASSERT_NOT_NULL(first);
    ASSERT_EQ(first->bytes, sizeof(payload));
    ASSERT_EQ(memcmp(first->text, payload, sizeof(payload)), 0);
    clipboard_queue_entry_free(first);

    struct clipboard_queue_entry *second = clipboard_queue_pop_head(q);
    ASSERT_NOT_NULL(second);
    ASSERT_EQ(second->bytes, 0u);
    /* Even zero-length entries get a NUL-terminated buffer. */
    ASSERT_NOT_NULL(second->text);
    ASSERT_EQ(second->text[0], '\0');
    clipboard_queue_entry_free(second);
    destroy(q);
}

TEST(overflow_drops_oldest) {
    struct clipboard_queue *q = fresh(3, 1024);
    ASSERT_TRUE(clipboard_queue_push(q, "A", 1));
    ASSERT_TRUE(clipboard_queue_push(q, "B", 1));
    ASSERT_TRUE(clipboard_queue_push(q, "C", 1));
    ASSERT_EQ(clipboard_queue_count(q), 3u);
    /* Fourth push evicts the oldest (A). */
    ASSERT_TRUE(clipboard_queue_push(q, "D", 1));
    ASSERT_EQ(clipboard_queue_count(q), 3u);

    struct clipboard_queue_entry *e = clipboard_queue_pop_head(q);
    ASSERT_NOT_NULL(e); ASSERT_EQ(e->text[0], 'B'); clipboard_queue_entry_free(e);
    e = clipboard_queue_pop_head(q);
    ASSERT_NOT_NULL(e); ASSERT_EQ(e->text[0], 'C'); clipboard_queue_entry_free(e);
    e = clipboard_queue_pop_head(q);
    ASSERT_NOT_NULL(e); ASSERT_EQ(e->text[0], 'D'); clipboard_queue_entry_free(e);
    destroy(q);
}

TEST(overflow_by_bytes_drops_oldest_until_fit) {
    struct clipboard_queue *q = fresh(16, 8);
    ASSERT_TRUE(clipboard_queue_push(q, "AA", 2));
    ASSERT_TRUE(clipboard_queue_push(q, "BB", 2));
    ASSERT_TRUE(clipboard_queue_push(q, "CC", 2));
    ASSERT_EQ(clipboard_queue_bytes(q), 6u);
    /* 4-byte push must evict AA so the remaining 4 (BB + CC) + 4 = 8 fits. */
    ASSERT_TRUE(clipboard_queue_push(q, "DDDD", 4));
    ASSERT_EQ(clipboard_queue_count(q), 3u);
    ASSERT_EQ(clipboard_queue_bytes(q), 8u);

    struct clipboard_queue_entry *e = clipboard_queue_pop_head(q);
    ASSERT_NOT_NULL(e); ASSERT_EQ(memcmp(e->text, "BB", 2), 0); clipboard_queue_entry_free(e);
    e = clipboard_queue_pop_head(q);
    ASSERT_NOT_NULL(e); ASSERT_EQ(memcmp(e->text, "CC", 2), 0); clipboard_queue_entry_free(e);
    e = clipboard_queue_pop_head(q);
    ASSERT_NOT_NULL(e); ASSERT_EQ(memcmp(e->text, "DDDD", 4), 0); clipboard_queue_entry_free(e);
    destroy(q);
}

TEST(overflow_evicts_multiple_when_needed) {
    /* Cap exactly equal to incoming bytes forces eviction of every prior entry. */
    struct clipboard_queue *q = fresh(16, 4);
    ASSERT_TRUE(clipboard_queue_push(q, "A", 1));
    ASSERT_TRUE(clipboard_queue_push(q, "B", 1));
    ASSERT_TRUE(clipboard_queue_push(q, "C", 1));
    ASSERT_TRUE(clipboard_queue_push(q, "WXYZ", 4));
    ASSERT_EQ(clipboard_queue_count(q), 1u);
    ASSERT_EQ(clipboard_queue_bytes(q), 4u);
    struct clipboard_queue_entry *e = clipboard_queue_pop_head(q);
    ASSERT_NOT_NULL(e); ASSERT_EQ(memcmp(e->text, "WXYZ", 4), 0); clipboard_queue_entry_free(e);
    destroy(q);
}

TEST(push_larger_than_max_bytes_fails) {
    struct clipboard_queue *q = fresh(16, 4);
    ASSERT_EQ(clipboard_queue_push(q, "abcde", 5), false);
    ASSERT_EQ(clipboard_queue_count(q), 0u);
    destroy(q);
}

TEST(pop_tail_undoes_last_push) {
    struct clipboard_queue *q = fresh(4, 1024);
    ASSERT_TRUE(clipboard_queue_push(q, "first", 5));
    ASSERT_TRUE(clipboard_queue_push(q, "second", 6));
    ASSERT_TRUE(clipboard_queue_push(q, "third", 5));
    ASSERT_EQ(clipboard_queue_count(q), 3u);
    ASSERT_EQ(clipboard_queue_bytes(q), 16u);

    struct clipboard_queue_entry *tail = clipboard_queue_pop_tail(q);
    ASSERT_NOT_NULL(tail);
    ASSERT_EQ(tail->bytes, 5u);
    ASSERT_EQ(memcmp(tail->text, "third", 5), 0);
    clipboard_queue_entry_free(tail);
    ASSERT_EQ(clipboard_queue_count(q), 2u);
    ASSERT_EQ(clipboard_queue_bytes(q), 11u);

    struct clipboard_queue_entry *head = clipboard_queue_pop_head(q);
    ASSERT_NOT_NULL(head);
    ASSERT_EQ(memcmp(head->text, "first", 5), 0);
    clipboard_queue_entry_free(head);
    destroy(q);
}

TEST(pop_tail_on_empty_returns_null) {
    struct clipboard_queue *q = fresh(4, 64);
    ASSERT_NULL(clipboard_queue_pop_tail(q));
    destroy(q);
}

TEST(pop_tail_with_one_entry_clears_head_and_tail) {
    struct clipboard_queue *q = fresh(4, 64);
    ASSERT_TRUE(clipboard_queue_push(q, "only", 4));
    struct clipboard_queue_entry *e = clipboard_queue_pop_tail(q);
    ASSERT_NOT_NULL(e); clipboard_queue_entry_free(e);
    ASSERT_EQ(clipboard_queue_count(q), 0u);
    ASSERT_NULL(clipboard_queue_pop_head(q));
    ASSERT_NULL(clipboard_queue_pop_tail(q));
    destroy(q);
}

TEST(clear_drops_all_entries) {
    struct clipboard_queue *q = fresh(4, 1024);
    ASSERT_TRUE(clipboard_queue_push(q, "x", 1));
    ASSERT_TRUE(clipboard_queue_push(q, "y", 1));
    ASSERT_TRUE(clipboard_queue_push(q, "z", 1));
    clipboard_queue_clear(q);
    ASSERT_EQ(clipboard_queue_count(q), 0u);
    ASSERT_EQ(clipboard_queue_bytes(q), 0u);
    ASSERT_NULL(clipboard_queue_pop_head(q));
    destroy(q);
}

TEST(queues_are_independent) {
    struct clipboard_queue *a = fresh(4, 1024);
    struct clipboard_queue *b = fresh(4, 1024);
    ASSERT_TRUE(clipboard_queue_push(a, "alpha", 5));
    ASSERT_TRUE(clipboard_queue_push(b, "beta", 4));
    ASSERT_EQ(clipboard_queue_count(a), 1u);
    ASSERT_EQ(clipboard_queue_count(b), 1u);
    clipboard_queue_clear(a);
    ASSERT_EQ(clipboard_queue_count(a), 0u);
    /* Clearing one queue does not touch the other. */
    ASSERT_EQ(clipboard_queue_count(b), 1u);
    destroy(a);
    destroy(b);
}

int main(void) {
    printf("Running clipboard_queue tests...\n");
    RUN_TEST(init_rejects_zero_caps);
    RUN_TEST(push_then_pop_round_trip);
    RUN_TEST(push_handles_embedded_nul_and_zero_length);
    RUN_TEST(overflow_drops_oldest);
    RUN_TEST(overflow_by_bytes_drops_oldest_until_fit);
    RUN_TEST(overflow_evicts_multiple_when_needed);
    RUN_TEST(push_larger_than_max_bytes_fails);
    RUN_TEST(pop_tail_undoes_last_push);
    RUN_TEST(pop_tail_on_empty_returns_null);
    RUN_TEST(pop_tail_with_one_entry_clears_head_and_tail);
    RUN_TEST(clear_drops_all_entries);
    RUN_TEST(queues_are_independent);
    TEST_SUMMARY();
}
