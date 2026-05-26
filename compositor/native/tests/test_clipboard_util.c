#include "test_harness.h"
#include "clipboard_util.h"

#include <stdint.h>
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

TEST(frame_rejects_oversized_length) {
    uint8_t encoded[CLIPBOARD_FRAME_HEADER_BYTES];
    uint32_t decoded = 0;
    clipboard_frame_encode_length(encoded, CLIPBOARD_MAX_TEXT_BYTES + 1u);
    ASSERT_TRUE(!clipboard_frame_decode_length(encoded, &decoded));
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

int main(void) {
    printf("Clipboard util tests\n");

    RUN_TEST(mime_preference_selects_utf8_plain_text_first);
    RUN_TEST(mime_preference_falls_back_to_text_plain);
    RUN_TEST(mime_preference_supports_x11_text_fallbacks);
    RUN_TEST(mime_preference_returns_null_when_no_text_type_exists);
    RUN_TEST(frame_round_trip_valid_length);
    RUN_TEST(frame_rejects_oversized_length);
    RUN_TEST(utf16_to_utf8_preserves_max_bmp_codepoint);
    RUN_TEST(utf16_to_utf8_supports_surrogate_pairs);
    RUN_TEST(utf16_to_utf8_replaces_invalid_surrogates);

    TEST_SUMMARY();
}
