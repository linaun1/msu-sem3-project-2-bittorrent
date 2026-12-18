#ifndef COMMON_H
#define COMMON_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define DEFAULT_TRACKER_PORT 9000
#define DEFAULT_PIECE_SIZE   16384U

#define MAX_FILENAME_LEN     255
#define MAX_HASH_LEN         64
#define MAX_LINE_LEN         1024
#define MAX_IP_LEN           46

#define NET_TIMEOUT_SEC      10

/* Validates filename per spec: [a-zA-Z0-9._-], non-empty, no leading '.', no '/'. */
bool is_valid_filename(const char *name);

/* Validates file hash token: non-empty alphanumeric string up to MAX_HASH_LEN. */
bool is_valid_hash(const char *hash);

/* Strict unsigned 64-bit decimal parser (no leading signs or spaces). */
bool parse_uint64(const char *str, uint64_t *out);

/* Strict TCP port parser (1..65535, or 0..65535 if allow_zero is true). */
bool parse_port(const char *str, uint16_t *out, bool allow_zero);

/* Thread-safe stderr logger. */
void log_msg(const char *tag, const char *fmt, ...);

#endif /* COMMON_H */
