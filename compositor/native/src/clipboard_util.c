/*
 * clipboard_util.c: Helpers for clipboard MIME selection and framing.
 */
#include "clipboard_util.h"

#include <limits.h>
#include <string.h>
#include <strings.h>

int clipboard_text_mime_rank(const char *mime_type) {
    if (!mime_type) {
        return -1;
    }
    if (strcasecmp(mime_type, "text/plain;charset=utf-8") == 0) {
        return 0;
    }
    if (strcasecmp(mime_type, "text/plain;charset=UTF-8") == 0) {
        return 0;
    }
    if (strcasecmp(mime_type, "text/plain") == 0) {
        return 1;
    }
    if (strcasecmp(mime_type, "UTF8_STRING") == 0) {
        return 2;
    }
    if (strcasecmp(mime_type, "TEXT") == 0) {
        return 3;
    }
    if (strcasecmp(mime_type, "STRING") == 0) {
        return 4;
    }
    return -1;
}

const char *clipboard_choose_text_mime_type(const char *const *mime_types,
                                            size_t mime_type_count) {
    const char *best = NULL;
    int best_rank = -1;
    for (size_t i = 0; i < mime_type_count; i++) {
        int rank = clipboard_text_mime_rank(mime_types[i]);
        if (rank < 0) {
            continue;
        }
        if (!best || rank < best_rank) {
            best = mime_types[i];
            best_rank = rank;
        }
    }
    return best;
}

bool clipboard_frame_length_is_valid(uint32_t length) {
    return length <= CLIPBOARD_MAX_TEXT_BYTES;
}

void clipboard_frame_encode_length(uint8_t out[static CLIPBOARD_FRAME_HEADER_BYTES],
                                   uint32_t length) {
    out[0] = (uint8_t)(length & 0xffu);
    out[1] = (uint8_t)((length >> 8) & 0xffu);
    out[2] = (uint8_t)((length >> 16) & 0xffu);
    out[3] = (uint8_t)((length >> 24) & 0xffu);
}

bool clipboard_frame_decode_length(const uint8_t in[static CLIPBOARD_FRAME_HEADER_BYTES],
                                   uint32_t *length_out) {
    uint32_t length = (uint32_t)in[0] |
        ((uint32_t)in[1] << 8) |
        ((uint32_t)in[2] << 16) |
        ((uint32_t)in[3] << 24);
    if (!clipboard_frame_length_is_valid(length)) {
        return false;
    }
    if (length_out) {
        *length_out = length;
    }
    return true;
}

static uint32_t utf16_codepoint_at(const uint16_t *utf16, size_t utf16_length,
                                   size_t *index) {
    uint32_t codepoint = utf16[*index];
    if (codepoint >= 0xD800 && codepoint <= 0xDBFF) {
        if (*index + 1 < utf16_length) {
            uint32_t low = utf16[*index + 1];
            if (low >= 0xDC00 && low <= 0xDFFF) {
                (*index)++;
                return 0x10000 + (((codepoint - 0xD800) << 10) |
                    (low - 0xDC00));
            }
        }
        return 0xFFFD;
    }
    if (codepoint >= 0xDC00 && codepoint <= 0xDFFF) {
        return 0xFFFD;
    }
    return codepoint;
}

static size_t utf8_codepoint_length(uint32_t codepoint) {
    if (codepoint <= 0x7F) {
        return 1;
    }
    if (codepoint <= 0x7FF) {
        return 2;
    }
    if (codepoint <= 0xFFFF) {
        return 3;
    }
    return 4;
}

size_t clipboard_utf16_to_utf8_length(const uint16_t *utf16,
                                      size_t utf16_length) {
    if (!utf16 && utf16_length > 0) {
        return SIZE_MAX;
    }

    size_t bytes = 0;
    for (size_t i = 0; i < utf16_length; i++) {
        uint32_t codepoint = utf16_codepoint_at(utf16, utf16_length, &i);
        size_t codepoint_bytes = utf8_codepoint_length(codepoint);
        if (bytes > SIZE_MAX - codepoint_bytes) {
            return SIZE_MAX;
        }
        bytes += codepoint_bytes;
    }
    return bytes;
}

static void write_utf8_codepoint(char **out, uint32_t codepoint) {
    if (codepoint <= 0x7F) {
        *(*out)++ = (char)codepoint;
    } else if (codepoint <= 0x7FF) {
        *(*out)++ = (char)(0xC0 | (codepoint >> 6));
        *(*out)++ = (char)(0x80 | (codepoint & 0x3F));
    } else if (codepoint <= 0xFFFF) {
        *(*out)++ = (char)(0xE0 | (codepoint >> 12));
        *(*out)++ = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        *(*out)++ = (char)(0x80 | (codepoint & 0x3F));
    } else {
        *(*out)++ = (char)(0xF0 | (codepoint >> 18));
        *(*out)++ = (char)(0x80 | ((codepoint >> 12) & 0x3F));
        *(*out)++ = (char)(0x80 | ((codepoint >> 6) & 0x3F));
        *(*out)++ = (char)(0x80 | (codepoint & 0x3F));
    }
}

bool clipboard_utf16_to_utf8(const uint16_t *utf16, size_t utf16_length,
                             char *out, size_t out_capacity,
                             size_t *bytes_out) {
    size_t bytes = clipboard_utf16_to_utf8_length(utf16, utf16_length);
    if (bytes == SIZE_MAX || !out || out_capacity <= bytes) {
        return false;
    }

    char *cursor = out;
    for (size_t i = 0; i < utf16_length; i++) {
        uint32_t codepoint = utf16_codepoint_at(utf16, utf16_length, &i);
        write_utf8_codepoint(&cursor, codepoint);
    }
    *cursor = '\0';
    if (bytes_out) {
        *bytes_out = bytes;
    }
    return true;
}

bool clipboard_utf16_to_utf8_capped(const uint16_t *utf16, size_t utf16_length,
                                    char *out, size_t out_capacity,
                                    size_t byte_cap, size_t *bytes_out) {
    if (!out || out_capacity == 0) {
        return false;
    }
    if (!utf16 && utf16_length > 0) {
        return false;
    }

    char *cursor = out;
    size_t bytes = 0;
    for (size_t i = 0; i < utf16_length; i++) {
        uint32_t codepoint = utf16_codepoint_at(utf16, utf16_length, &i);
        size_t codepoint_bytes = utf8_codepoint_length(codepoint);
        if (codepoint_bytes > byte_cap - bytes ||
                codepoint_bytes > (out_capacity - 1) - bytes) {
            return false;
        }
        write_utf8_codepoint(&cursor, codepoint);
        bytes += codepoint_bytes;
    }
    *cursor = '\0';
    if (bytes_out) {
        *bytes_out = bytes;
    }
    return true;
}
