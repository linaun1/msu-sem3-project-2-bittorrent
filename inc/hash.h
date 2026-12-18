#ifndef HASH_H
#define HASH_H

#include <stddef.h>
#include <stdint.h>

#define SHA256_DIGEST_LEN 32
#define SHA256_HEX_LEN    64

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t data[64];
    size_t datalen;
} Sha256Ctx;

void sha256_init(Sha256Ctx *ctx);
void sha256_update(Sha256Ctx *ctx, const uint8_t *data, size_t len);
void sha256_final(Sha256Ctx *ctx, uint8_t digest[SHA256_DIGEST_LEN]);

void sha256_to_hex(const uint8_t digest[SHA256_DIGEST_LEN], char out_hex[SHA256_HEX_LEN + 1]);

/* Computes lowercase SHA-256 hex digest of a file. Returns 0 on success, -1 on error. */
int sha256_file_hex(const char *path, char out_hex[SHA256_HEX_LEN + 1]);

#endif /* HASH_H */
