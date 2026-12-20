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

bool is_valid_filename(const char *name);
bool is_valid_hash(const char *hash);
bool parse_uint64(const char *str, uint64_t *out);
bool parse_port(const char *str, uint16_t *out, bool allow_zero);
int split_tokens(char *line, char **tokens, int max_tokens);
void log_msg(const char *tag, const char *fmt, ...);

#endif
