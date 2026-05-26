/*
 * clipboard_util.h: Helpers for clipboard MIME selection and framing.
 *
 * Constants here define the wire format used between the native
 * compositor and the Kotlin `AndroidClipboardBridge`. Both sides must
 * agree:
 *
 *   - `CLIPBOARD_MAX_TEXT_BYTES` is the per-payload cap (UTF-8 bytes).
 *   - `CLIPBOARD_FRAME_HEADER_BYTES` is the size of the little-endian
 *     length prefix that precedes each payload on the event pipe.
 *
 * If either value changes here, update the matching Kotlin constants in
 * `ui/src/main/java/nu/shel/wldroid/ui/AndroidClipboardBridge.kt`.
 */
#ifndef CLIPBOARD_UTIL_H
#define CLIPBOARD_UTIL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* Wire-format cap. Must match CLIPBOARD_MAX_TEXT_BYTES in
 * ui/src/main/java/nu/shel/wldroid/ui/AndroidClipboardBridge.kt. */
#define CLIPBOARD_MAX_TEXT_BYTES (32 * 1024)
/* Little-endian length prefix size. Must match CLIPBOARD_FRAME_HEADER_BYTES
 * in ui/src/main/java/nu/shel/wldroid/ui/AndroidClipboardBridge.kt. */
#define CLIPBOARD_FRAME_HEADER_BYTES 4

int clipboard_text_mime_rank(const char *mime_type);
const char *clipboard_choose_text_mime_type(const char *const *mime_types,
                                            size_t mime_type_count);

bool clipboard_frame_length_is_valid(uint32_t length);
void clipboard_frame_encode_length(uint8_t out[static CLIPBOARD_FRAME_HEADER_BYTES],
                                   uint32_t length);
bool clipboard_frame_decode_length(const uint8_t in[static CLIPBOARD_FRAME_HEADER_BYTES],
                                   uint32_t *length_out);

/*
 * Return the UTF-8 byte length required to encode `utf16` (a UTF-16 code
 * unit array of length `utf16_length`). Returns `SIZE_MAX` on overflow
 * or invalid input.
 */
size_t clipboard_utf16_to_utf8_length(const uint16_t *utf16,
                                      size_t utf16_length);

/*
 * Encode `utf16` as UTF-8 into `out`. Writes a NUL terminator at
 * `out[bytes_out]`. The caller must supply `out_capacity` >= bytes + 1.
 * Returns false on overflow or insufficient capacity. Unpaired surrogates
 * are replaced with U+FFFD.
 */
bool clipboard_utf16_to_utf8(const uint16_t *utf16, size_t utf16_length,
                             char *out, size_t out_capacity,
                             size_t *bytes_out);

/*
 * Streaming variant: encode `utf16` as UTF-8 into `out`, but stop and
 * fail fast as soon as the running UTF-8 length would exceed
 * `byte_cap`. Avoids the two-pass `clipboard_utf16_to_utf8_length` then
 * `clipboard_utf16_to_utf8` shape (which walks the source twice and
 * allocates worst-case `4 * utf16_length + 1` bytes). Writes the
 * terminator and stores the byte count via `bytes_out`. Returns false
 * on overflow, invalid input, insufficient capacity, or if the encoded
 * length would exceed `byte_cap`.
 */
bool clipboard_utf16_to_utf8_capped(const uint16_t *utf16, size_t utf16_length,
                                    char *out, size_t out_capacity,
                                    size_t byte_cap, size_t *bytes_out);

#endif /* CLIPBOARD_UTIL_H */
