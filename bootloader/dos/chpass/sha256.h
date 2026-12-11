/* SHA-256 (FIPS 180-2), portable C for 16-bit compilers. */
#ifndef SHA256_H
#define SHA256_H

typedef unsigned long u32;

typedef struct {
    u32 h[8];
    u32 len_lo, len_hi;         /* message length in bytes */
    unsigned char buf[64];
    unsigned fill;
} sha256_ctx;

void sha256_init(sha256_ctx *c);
void sha256_update(sha256_ctx *c, const void *data, unsigned n);
void sha256_final(sha256_ctx *c, unsigned char out[32]);
void sha256(const void *data, unsigned n, unsigned char out[32]);

#endif
