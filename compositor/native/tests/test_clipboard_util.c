#include "test_harness.h"
#include "clipboard_util.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

TEST(mime_preference_selects_utf8_plain_text_first) {
    const char *mime_types[] = {
        "STRING",
        "text/plain",
        "text/plain;charset=utf-8",
        "UTF8_STRING",
    };
    ASSERT_EQ(strcmp(clipboard_choose_text_mime_type(mime_types, 4),
                     "text/plain;charset=utf-8"), 0);
}

TEST(mime_preference_falls_back_to_text_plain) {
    const char *mime_types[] = {
        "image/png",
        "STRING",
        "text/plain",
    };
    ASSERT_EQ(strcmp(clipboard_choose_text_mime_type(mime_types, 3),
                     "text/plain"), 0);
}

TEST(mime_preference_supports_x11_text_fallbacks) {
    const char *mime_types[] = {
        "image/png",
        "TEXT",
        "STRING",
    };
    ASSERT_EQ(strcmp(clipboard_choose_text_mime_type(mime_types, 3),
                     "TEXT"), 0);
}

TEST(mime_preference_returns_null_when_no_text_type_exists) {
    const char *mime_types[] = {
        "image/png",
        "application/octet-stream",
    };
    ASSERT_NULL(clipboard_choose_text_mime_type(mime_types, 2));
}

TEST(frame_round_trip_valid_length) {
    uint8_t encoded[CLIPBOARD_FRAME_HEADER_BYTES];
    uint32_t decoded = 0;
    clipboard_frame_encode_length(encoded, 12345);
    ASSERT_TRUE(clipboard_frame_decode_length(encoded, &decoded));
    ASSERT_EQ(decoded, 12345u);
}

TEST(frame_round_trip_max_valid_length) {
    uint8_t encoded[CLIPBOARD_FRAME_HEADER_BYTES];
    uint32_t decoded = 0;
    clipboard_frame_encode_length(encoded, CLIPBOARD_MAX_TEXT_BYTES);
    ASSERT_TRUE(clipboard_frame_decode_length(encoded, &decoded));
    ASSERT_EQ(decoded, (uint32_t)CLIPBOARD_MAX_TEXT_BYTES);
}

TEST(frame_round_trip_zero_length) {
    uint8_t encoded[CLIPBOARD_FRAME_HEADER_BYTES];
    uint32_t decoded = 0xdeadbeefu;
    clipboard_frame_encode_length(encoded, 0);
    ASSERT_EQ(encoded[0], 0u);
    ASSERT_EQ(encoded[1], 0u);
    ASSERT_EQ(encoded[2], 0u);
    ASSERT_EQ(encoded[3], 0u);
    ASSERT_TRUE(clipboard_frame_decode_length(encoded, &decoded));
    ASSERT_EQ(decoded, 0u);
}

TEST(frame_rejects_oversized_length) {
    uint8_t encoded[CLIPBOARD_FRAME_HEADER_BYTES];
    uint32_t decoded = 0;
    clipboard_frame_encode_length(encoded, CLIPBOARD_MAX_TEXT_BYTES + 1u);
    ASSERT_TRUE(!clipboard_frame_decode_length(encoded, &decoded));
}

TEST(frame_encodes_high_bytes_in_little_endian_order) {
    /* Exercise all four bytes of the header so that a swap of the
     * `>> 16` / `>> 24` shifts is caught even after the cap is raised. */
    uint8_t encoded[CLIPBOARD_FRAME_HEADER_BYTES];
    clipboard_frame_encode_length(encoded, 0x12345678u);
    ASSERT_EQ(encoded[0], 0x78u);
    ASSERT_EQ(encoded[1], 0x56u);
    ASSERT_EQ(encoded[2], 0x34u);
    ASSERT_EQ(encoded[3], 0x12u);

    /* Decoding will fail the cap check (above CLIPBOARD_MAX_TEXT_BYTES),
     * but we can verify the encode side by hand without going through it. */
    uint32_t value = (uint32_t)encoded[0] |
        ((uint32_t)encoded[1] << 8) |
        ((uint32_t)encoded[2] << 16) |
        ((uint32_t)encoded[3] << 24);
    ASSERT_EQ(value, 0x12345678u);
}

TEST(utf16_to_utf8_length_empty_input) {
    ASSERT_EQ(clipboard_utf16_to_utf8_length(NULL, 0), 0u);
}

TEST(utf16_to_utf8_length_null_with_nonzero_length_fails) {
    ASSERT_EQ(clipboard_utf16_to_utf8_length(NULL, 4), (size_t)SIZE_MAX);
}

TEST(utf16_to_utf8_ascii_round_trip) {
    const uint16_t utf16[] = {'a', 'b', 'c'};
    char utf8[8] = {0};
    size_t bytes = 0;
    ASSERT_EQ(clipboard_utf16_to_utf8_length(utf16, 3), 3u);
    ASSERT_TRUE(clipboard_utf16_to_utf8(utf16, 3, utf8, sizeof(utf8), &bytes));
    ASSERT_EQ(bytes, 3u);
    ASSERT_EQ(memcmp(utf8, "abc", 3), 0);
    ASSERT_EQ(utf8[3], '\0');
}

TEST(utf16_to_utf8_two_byte_range) {
    /* U+00E9 (é) lives in the 2-byte UTF-8 range (0x80-0x7FF). */
    const uint16_t utf16[] = {0x00E9};
    char utf8[8] = {0};
    size_t bytes = 0;
    ASSERT_EQ(clipboard_utf16_to_utf8_length(utf16, 1), 2u);
    ASSERT_TRUE(clipboard_utf16_to_utf8(utf16, 1, utf8, sizeof(utf8), &bytes));
    ASSERT_EQ(bytes, 2u);
    ASSERT_EQ((unsigned char)utf8[0], 0xC3u);
    ASSERT_EQ((unsigned char)utf8[1], 0xA9u);
}

TEST(utf16_to_utf8_preserves_max_bmp_codepoint) {
    const uint16_t utf16[] = {0xFFFF};
    char utf8[8] = {0};
    size_t bytes = 0;

    ASSERT_EQ(clipboard_utf16_to_utf8_length(utf16, 1), 3u);
    ASSERT_TRUE(clipboard_utf16_to_utf8(utf16, 1, utf8, sizeof(utf8), &bytes));
    ASSERT_EQ(bytes, 3u);
    ASSERT_EQ((unsigned char)utf8[0], 0xEFu);
    ASSERT_EQ((unsigned char)utf8[1], 0xBFu);
    ASSERT_EQ((unsigned char)utf8[2], 0xBFu);
}

TEST(utf16_to_utf8_supports_surrogate_pairs) {
    const uint16_t utf16[] = {0xD83D, 0xDE00};
    char utf8[8] = {0};
    size_t bytes = 0;

    ASSERT_EQ(clipboard_utf16_to_utf8_length(utf16, 2), 4u);
    ASSERT_TRUE(clipboard_utf16_to_utf8(utf16, 2, utf8, sizeof(utf8), &bytes));
    ASSERT_EQ(bytes, 4u);
    ASSERT_EQ((unsigned char)utf8[0], 0xF0u);
    ASSERT_EQ((unsigned char)utf8[1], 0x9Fu);
    ASSERT_EQ((unsigned char)utf8[2], 0x98u);
    ASSERT_EQ((unsigned char)utf8[3], 0x80u);
}

TEST(utf16_to_utf8_replaces_invalid_surrogates) {
    const uint16_t utf16[] = {0xD800, 'A', 0xDC00};
    char utf8[16] = {0};
    size_t bytes = 0;

    ASSERT_EQ(clipboard_utf16_to_utf8_length(utf16, 3), 7u);
    ASSERT_TRUE(clipboard_utf16_to_utf8(utf16, 3, utf8, sizeof(utf8), &bytes));
    ASSERT_EQ(bytes, 7u);
    ASSERT_EQ((unsigned char)utf8[0], 0xEFu);
    ASSERT_EQ((unsigned char)utf8[1], 0xBFu);
    ASSERT_EQ((unsigned char)utf8[2], 0xBDu);
    ASSERT_EQ(utf8[3], 'A');
    ASSERT_EQ((unsigned char)utf8[4], 0xEFu);
    ASSERT_EQ((unsigned char)utf8[5], 0xBFu);
    ASSERT_EQ((unsigned char)utf8[6], 0xBDu);
}

TEST(utf16_to_utf8_replaces_orphan_high_surrogate_at_end) {
    const uint16_t utf16[] = {0xD800};
    char utf8[8] = {0};
    size_t bytes = 0;
    ASSERT_EQ(clipboard_utf16_to_utf8_length(utf16, 1), 3u);
    ASSERT_TRUE(clipboard_utf16_to_utf8(utf16, 1, utf8, sizeof(utf8), &bytes));
    ASSERT_EQ(bytes, 3u);
    ASSERT_EQ((unsigned char)utf8[0], 0xEFu);
    ASSERT_EQ((unsigned char)utf8[1], 0xBFu);
    ASSERT_EQ((unsigned char)utf8[2], 0xBDu);
}

TEST(utf16_to_utf8_fails_when_output_buffer_too_small) {
    const uint16_t utf16[] = {'h', 'i'};
    char utf8[2] = {0};
    size_t bytes = 0;
    ASSERT_TRUE(!clipboard_utf16_to_utf8(utf16, 2, utf8, sizeof(utf8), &bytes));
}

TEST(utf16_to_utf8_fails_when_output_buffer_is_zero) {
    const uint16_t utf16[] = {'h'};
    char dummy = 0;
    size_t bytes = 0;
    ASSERT_TRUE(!clipboard_utf16_to_utf8(utf16, 1, &dummy, 0, &bytes));
}

TEST(utf16_to_utf8_capped_succeeds_within_cap) {
    const uint16_t utf16[] = {'a', 'b', 'c'};
    char utf8[8] = {0};
    size_t bytes = 0;
    ASSERT_TRUE(clipboard_utf16_to_utf8_capped(utf16, 3, utf8, sizeof(utf8),
                                               CLIPBOARD_MAX_TEXT_BYTES, &bytes));
    ASSERT_EQ(bytes, 3u);
    ASSERT_EQ(memcmp(utf8, "abc", 3), 0);
}

TEST(utf16_to_utf8_capped_rejects_when_running_length_exceeds_cap) {
    /* Five 1-byte ASCII chars but cap=3: should fail mid-way. */
    const uint16_t utf16[] = {'a', 'b', 'c', 'd', 'e'};
    char utf8[8] = {0};
    size_t bytes = 0;
    ASSERT_TRUE(!clipboard_utf16_to_utf8_capped(utf16, 5, utf8, sizeof(utf8),
                                                3, &bytes));
}

TEST(utf16_to_utf8_capped_rejects_when_output_buffer_too_small) {
    const uint16_t utf16[] = {'a', 'b', 'c'};
    char utf8[2] = {0};
    size_t bytes = 0;
    ASSERT_TRUE(!clipboard_utf16_to_utf8_capped(utf16, 3, utf8, sizeof(utf8),
                                                CLIPBOARD_MAX_TEXT_BYTES, &bytes));
}

TEST(utf16_to_utf8_capped_handles_empty_input) {
    char utf8[4] = {'!', '!', '!', '!'};
    size_t bytes = 99;
    ASSERT_TRUE(clipboard_utf16_to_utf8_capped(NULL, 0, utf8, sizeof(utf8),
                                               CLIPBOARD_MAX_TEXT_BYTES, &bytes));
    ASSERT_EQ(bytes, 0u);
    ASSERT_EQ(utf8[0], '\0');
}

int main(void) {
    printf("Clipboard util tests\n");

    RUN_TEST(mime_preference_selects_utf8_plain_text_first);
    RUN_TEST(mime_preference_falls_back_to_text_plain);
    RUN_TEST(mime_preference_supports_x11_text_fallbacks);
    RUN_TEST(mime_preference_returns_null_when_no_text_type_exists);
    RUN_TEST(frame_round_trip_valid_length);
    RUN_TEST(frame_round_trip_max_valid_length);
    RUN_TEST(frame_round_trip_zero_length);
    RUN_TEST(frame_rejects_oversized_length);
    RUN_TEST(frame_encodes_high_bytes_in_little_endian_order);
    RUN_TEST(utf16_to_utf8_length_empty_input);
    RUN_TEST(utf16_to_utf8_length_null_with_nonzero_length_fails);
    RUN_TEST(utf16_to_utf8_ascii_round_trip);
    RUN_TEST(utf16_to_utf8_two_byte_range);
    RUN_TEST(utf16_to_utf8_preserves_max_bmp_codepoint);
    RUN_TEST(utf16_to_utf8_supports_surrogate_pairs);
    RUN_TEST(utf16_to_utf8_replaces_invalid_surrogates);
    RUN_TEST(utf16_to_utf8_replaces_orphan_high_surrogate_at_end);
    RUN_TEST(utf16_to_utf8_fails_when_output_buffer_too_small);
    RUN_TEST(utf16_to_utf8_fails_when_output_buffer_is_zero);
    RUN_TEST(utf16_to_utf8_capped_succeeds_within_cap);
    RUN_TEST(utf16_to_utf8_capped_rejects_when_running_length_exceeds_cap);
    RUN_TEST(utf16_to_utf8_capped_rejects_when_output_buffer_too_small);
    RUN_TEST(utf16_to_utf8_capped_handles_empty_input);

    TEST_SUMMARY();
}
