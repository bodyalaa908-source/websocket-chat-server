/*
 * base64.h - Base64 encoding (RFC 4648). Needed for Sec-WebSocket-Accept.
 */
#ifndef BASE64_H
#define BASE64_H

#include <stddef.h>
#include <stdint.h>

/* Bytes needed for the output of encoding n input bytes, incl. the '\0'. */
#define BASE64_ENCODED_SIZE(n) ((((n) + 2) / 3) * 4 + 1)

/*
 * Encodes len bytes of in into out as a NUL-terminated string.
 * Returns the string length, or -1 if out_size is too small.
 */
int base64_encode(const uint8_t *in, size_t len, char *out, size_t out_size);

#endif /* BASE64_H */
