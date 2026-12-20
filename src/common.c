#include "common.h"

#include <errno.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// В имени файла разрешены только буквы, цифры, '.', '_', '-' без ведущей точки и '/'
bool is_valid_filename(const char *name) {
    if (name == NULL || name[0] == '\0' || name[0] == '.') {
        return false;
    }

    size_t len = 0;
    for (const unsigned char *p = (const unsigned char *)name; *p != '\0'; ++p) {
        if (++len > MAX_FILENAME_LEN) {
            return false;
        }
        unsigned char c = *p;
        bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-';
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool is_valid_hash(const char *hash) {
    if (hash == NULL || hash[0] == '\0') {
        return false;
    }

    size_t len = 0;
    for (const unsigned char *p = (const unsigned char *)hash; *p != '\0'; ++p) {
        if (++len > MAX_HASH_LEN) {
            return false;
        }
        unsigned char c = *p;
        bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
        if (!ok) {
            return false;
        }
    }
    return true;
}

bool parse_uint64(const char *str, uint64_t *out) {
    if (str == NULL || out == NULL || str[0] < '0' || str[0] > '9') {
        return false;
    }

    errno = 0;
    char *end = NULL;
    unsigned long long val = strtoull(str, &end, 10);
    if (errno == ERANGE || end == str || *end != '\0') {
        return false;
    }

    *out = (uint64_t)val;
    return true;
}

bool parse_port(const char *str, uint16_t *out, bool allow_zero) {
    uint64_t val = 0;
    if (!parse_uint64(str, &val)) {
        return false;
    }
    if (val > 65535ULL || (!allow_zero && val == 0ULL)) {
        return false;
    }
    *out = (uint16_t)val;
    return true;
}

int split_tokens(char *line, char **tokens, int max_tokens) {
    int count = 0;
    char *p = line;

    while (*p != '\0') {
        while (*p == ' ') {
            ++p;
        }
        if (*p == '\0') {
            break;
        }
        if (count >= max_tokens) {
            return -1;
        }
        tokens[count++] = p;
        while (*p != '\0' && *p != ' ') {
            ++p;
        }
        if (*p == ' ') {
            *p++ = '\0';
        }
    }
    return count;
}

void log_msg(const char *tag, const char *fmt, ...) {
    va_list args;
    flockfile(stderr);
    fprintf(stderr, "[%s] ", tag ? tag : "app");
    va_start(args, fmt);
    vfprintf(stderr, fmt, args);
    va_end(args);
    fputc('\n', stderr);
    fflush(stderr);
    funlockfile(stderr);
}
