/*
 * sha1.h - SHA-1 (FIPS 180-1). Needed only for the WebSocket handshake
 * (Sec-WebSocket-Accept). Not used for anything security-sensitive.
 */
#ifndef SHA1_H
#define SHA1_H

#include <stddef.h>
#include <stdint.h>

#define SHA1_DIGEST_SIZE 20

typedef struct {
    uint32_t state[5];     /* h0..h4                                   */
    uint64_t total_bytes;  /* message length so far                    */
    uint8_t  block[64];    /* partial block waiting to be processed    */
    size_t   block_len;    /* bytes currently in block                 */
} sha1_ctx;

void sha1_init(sha1_ctx *ctx);
void sha1_update(sha1_ctx *ctx, const void *data, size_t len);
void sha1_final(sha1_ctx *ctx, uint8_t out[SHA1_DIGEST_SIZE]);

/* One-shot helper. */
void sha1(const void *data, size_t len, uint8_t out[SHA1_DIGEST_SIZE]);

#endif /* SHA1_H */
