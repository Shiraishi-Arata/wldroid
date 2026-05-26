/*
 * clipboard_util.h: Helpers for clipboard MIME selection and framing.
 */
#ifndef CLIPBOARD_UTIL_H
#define CLIPBOARD_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CLIPBOARD_MAX_TEXT_BYTES (32 * 1024)
#define CLIPBOARD_FRAME_HEADER_BYTES 4

int clipboard_text_mime_rank(const char *mime_type);
const char *clipboard_choose_text_mime_type(const char *const *mime_types,
                                            size_t mime_type_count);

bool clipboard_frame_length_is_valid(uint32_t length);
void clipboard_frame_encode_length(uint8_t out[CLIPBOARD_FRAME_HEADER_BYTES],
                                   uint32_t length);
bool clipboard_frame_decode_length(const uint8_t in[CLIPBOARD_FRAME_HEADER_BYTES],
                                   uint32_t *length_out);

size_t clipboard_utf16_to_utf8_length(const uint16_t *utf16,
                                      size_t utf16_length);
bool clipboard_utf16_to_utf8(const uint16_t *utf16, size_t utf16_length,
                             char *out, size_t out_capacity,
                             size_t *bytes_out);

#endif /* CLIPBOARD_UTIL_H */
