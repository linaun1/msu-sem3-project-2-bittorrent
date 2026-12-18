#ifndef NET_H
#define NET_H

#include <stddef.h>
#include <stdint.h>

#define NET_READER_BUF_SIZE 4096

/* Буфер чтения из сокета: позволяет смешивать чтение строк и бинарных кусков без потерь */
typedef struct {
    int fd;
    uint8_t buf[NET_READER_BUF_SIZE];
    size_t pos;
    size_t len;
} NetReader;

int net_ignore_sigpipe(void);
int net_set_timeouts(int fd, int seconds);
int net_listen_tcp(uint16_t port, int backlog);
int net_connect_tcp(const char *ip, uint16_t port, int timeout_sec);

int net_write_all(int fd, const void *buf, size_t len);
int net_write_fmt(int fd, const char *fmt, ...);

void net_reader_init(NetReader *r, int fd);
int net_reader_read_line(NetReader *r, char *out, size_t max_len);
int net_reader_read_exact(NetReader *r, void *out, size_t n);

#endif
