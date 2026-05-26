#include "test_harness.h"
#include "clipboard_util.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

struct test_data_source {
    const char *mime_types[8];
    size_t mime_type_count;
    bool is_selection_source;
};

struct test_clipboard_event_writer {
    bool has_pending_frame;
    bool stale_pipe_bytes;
    size_t offset;
    size_t length;
};

struct test_server {
    bool android_clipboard_bridge_enabled;
    struct test_data_source *selection_source;
    int set_selection_count;
    int set_primary_selection_count;
    int send_count;
    const char *sent_mime_type;
    struct test_clipboard_event_writer writer;
};

static const char *choose_test_source_mime_type(struct test_data_source *source) {
    if (!source) {
        return NULL;
    }
    return clipboard_choose_text_mime_type(source->mime_types,
                                           source->mime_type_count);
}

static void test_request_source_text(struct test_server *server,
                                     struct test_data_source *source) {
    if (!server || !server->android_clipboard_bridge_enabled || !source) {
        return;
    }
    if (source != server->selection_source) {
        return;
    }

    const char *mime_type = choose_test_source_mime_type(source);
    if (!mime_type) {
        return;
    }

    server->send_count++;
    server->sent_mime_type = mime_type;
}

static void test_handle_request_set_selection(struct test_server *server,
                                              struct test_data_source *source) {
    server->selection_source = source;
    if (source) {
        source->is_selection_source = true;
    }
    server->set_selection_count++;
    test_request_source_text(server, source);
}

static void test_handle_request_set_primary_selection(struct test_server *server) {
    server->set_primary_selection_count++;
}

TEST(request_set_selection_sets_guest_selection) {
    struct test_server server = {0};
    struct test_data_source source = {0};

    test_handle_request_set_selection(&server, &source);

    ASSERT_EQ(server.set_selection_count, 1);
    ASSERT_EQ(server.selection_source, &source);
    ASSERT_TRUE(source.is_selection_source);
}

TEST(request_set_primary_selection_sets_guest_primary_selection) {
    struct test_server server = {0};

    test_handle_request_set_primary_selection(&server);

    ASSERT_EQ(server.set_primary_selection_count, 1);
}

TEST(bridge_reads_selected_text_mime_when_enabled) {
    struct test_server server = {
        .android_clipboard_bridge_enabled = true,
    };
    struct test_data_source source = {
        .mime_types = {"image/png", "STRING", "text/plain;charset=utf-8"},
        .mime_type_count = 3,
    };

    test_handle_request_set_selection(&server, &source);

    ASSERT_EQ(server.send_count, 1);
    ASSERT_EQ(strcmp(server.sent_mime_type, "text/plain;charset=utf-8"), 0);
}

TEST(bridge_does_not_read_when_disabled) {
    struct test_server server = {0};
    struct test_data_source source = {
        .mime_types = {"text/plain"},
        .mime_type_count = 1,
    };

    test_handle_request_set_selection(&server, &source);

    ASSERT_EQ(server.send_count, 0);
}

TEST(bridge_ignores_non_current_sources) {
    struct test_server server = {
        .android_clipboard_bridge_enabled = true,
    };
    struct test_data_source selected = {
        .mime_types = {"text/plain"},
        .mime_type_count = 1,
    };
    struct test_data_source stale = {
        .mime_types = {"text/plain"},
        .mime_type_count = 1,
    };
    server.selection_source = &selected;

    test_request_source_text(&server, &stale);

    ASSERT_EQ(server.send_count, 0);
}

static void test_disable_clipboard_bridge(struct test_server *server) {
    server->android_clipboard_bridge_enabled = false;
    server->writer.has_pending_frame = false;
    server->writer.stale_pipe_bytes = false;
    server->writer.offset = 0;
    server->writer.length = 0;
}

static void test_queue_clipboard_frame(struct test_server *server,
                                       size_t text_length,
                                       size_t writable_bytes) {
    if (!server->android_clipboard_bridge_enabled) {
        return;
    }
    if (server->writer.has_pending_frame) {
        return;
    }

    server->writer.stale_pipe_bytes = false;
    server->writer.has_pending_frame = true;
    server->writer.offset = 0;
    server->writer.length = CLIPBOARD_FRAME_HEADER_BYTES + text_length;
    if (writable_bytes > server->writer.length) {
        writable_bytes = server->writer.length;
    }
    server->writer.offset = writable_bytes;
    if (server->writer.offset > 0) {
        server->writer.stale_pipe_bytes = true;
    }
    if (server->writer.offset == server->writer.length) {
        server->writer.has_pending_frame = false;
    }
}

TEST(event_writer_keeps_partial_frame_pending) {
    struct test_server server = {
        .android_clipboard_bridge_enabled = true,
    };

    test_queue_clipboard_frame(&server, 100, 8);

    ASSERT_TRUE(server.writer.has_pending_frame);
    ASSERT_EQ(server.writer.offset, 8u);
    ASSERT_EQ(server.writer.length, 104u);
}

TEST(event_writer_drops_new_frame_while_pending) {
    struct test_server server = {
        .android_clipboard_bridge_enabled = true,
    };

    test_queue_clipboard_frame(&server, 100, 8);
    test_queue_clipboard_frame(&server, 4, 4);

    ASSERT_TRUE(server.writer.has_pending_frame);
    ASSERT_EQ(server.writer.length, 104u);
}

TEST(disable_discards_pending_event_output) {
    struct test_server server = {
        .android_clipboard_bridge_enabled = true,
    };

    test_queue_clipboard_frame(&server, 100, 8);
    test_disable_clipboard_bridge(&server);

    ASSERT_EQ(server.writer.has_pending_frame, false);
    ASSERT_EQ(server.writer.stale_pipe_bytes, false);
    ASSERT_EQ(server.writer.offset, 0u);
    ASSERT_EQ(server.writer.length, 0u);
}

int main(void) {
    printf("Clipboard handler tests\n");

    RUN_TEST(request_set_selection_sets_guest_selection);
    RUN_TEST(request_set_primary_selection_sets_guest_primary_selection);
    RUN_TEST(bridge_reads_selected_text_mime_when_enabled);
    RUN_TEST(bridge_does_not_read_when_disabled);
    RUN_TEST(bridge_ignores_non_current_sources);
    RUN_TEST(event_writer_keeps_partial_frame_pending);
    RUN_TEST(event_writer_drops_new_frame_while_pending);
    RUN_TEST(disable_discards_pending_event_output);

    TEST_SUMMARY();
}
