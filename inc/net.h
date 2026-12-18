#ifndef NET_H
#define NET_H

#include <stddef.h>
#include <stdint.h>

#define NET_READER_BUF_SIZE 4096

/* Buffered socket reader supporting mixed line-based and binary reads
 * without over-reading past line boundaries. */
typedef struct {
    int fd;
    uint8_t buf[NET_READER_BUF_SIZE];
    size_t pos;
    size_t len;
} NetReader;

/* Ignores SIGPIPE so writes to closed sockets return EPIPE instead of killing the process. */
int net_ignore_sigpipe(void);

/* Applies SO_RCVTIMEO and SO_SNDTIMEO to a socket descriptor. */
int net_set_timeouts(int fd, int seconds);

/* Creates an IPv4 TCP listening socket bound to INADDR_ANY:port. Returns fd or -1. */
int net_listen_tcp(uint16_t port, int backlog);

/* Connects to an IPv4 TCP endpoint with timeouts. Returns fd or -1. */
int net_connect_tcp(const char *ip, uint16_t port, int timeout_sec);

/* Writes exactly len bytes, handling partial writes and EINTR. Returns 0 or -1. */
int net_write_all(int fd, const void *buf, size_t len);

/* Formats a line (up to MAX_LINE_LEN) and writes all bytes. Returns 0 or -1. */
int net_write_fmt(int fd, const char *fmt, ...);

/* Initializes a NetReader for socket fd. */
void net_reader_init(NetReader *r, int fd);

/* Reads a '\n'-terminated line into out (stripping '\n' and optional '\r').
 * Returns:
 *   1  on success,
 *   0  on clean EOF before reading any byte,
 *  -2  if line exceeds max_len - 1 bytes,
 *  -1  on I/O error, timeout, or EOF mid-line. */
int net_reader_read_line(NetReader *r, char *out, size_t max_len);

/* Reads exactly n bytes (draining buffered bytes first), handling partial reads and EINTR.
 * Returns 0 on success, -1 on error or premature EOF. */
int net_reader_read_exact(NetReader *r, void *out, size_t n);

#endif /* NET_H */
