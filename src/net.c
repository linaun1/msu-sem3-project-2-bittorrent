#include "net.h"
#include "common.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

int net_ignore_sigpipe(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = SIG_IGN;
    if (sigemptyset(&sa.sa_mask) != 0) {
        return -1;
    }
    return sigaction(SIGPIPE, &sa, NULL);
}

int net_set_timeouts(int fd, int seconds) {
    struct timeval tv;
    tv.tv_sec = seconds;
    tv.tv_usec = 0;

    if (setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) != 0) {
        return -1;
    }
    if (setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) != 0) {
        return -1;
    }
    return 0;
}

int net_listen_tcp(uint16_t port, int backlog) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    int opt = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &opt, sizeof(opt)) != 0) {
        close(fd);
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);

    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        close(fd);
        return -1;
    }

    if (listen(fd, backlog) != 0) {
        close(fd);
        return -1;
    }

    return fd;
}

int net_connect_tcp(const char *ip, uint16_t port, int timeout_sec) {
    if (ip == NULL || port == 0) {
        errno = EINVAL;
        return -1;
    }

    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    if (inet_pton(AF_INET, ip, &addr.sin_addr) != 1) {
        errno = EINVAL;
        return -1;
    }

    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        return -1;
    }

    if (timeout_sec > 0 && net_set_timeouts(fd, timeout_sec) != 0) {
        close(fd);
        return -1;
    }

    if (connect(fd, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
        return fd;
    }

    /* Если connect прерван сигналом, соединение продолжается в фоне — дожидаемся через poll */
    if (errno == EINTR) {
        struct pollfd pfd;
        pfd.fd = fd;
        pfd.events = POLLOUT;
        pfd.revents = 0;

        int wait_ms = (timeout_sec > 0) ? (timeout_sec * 1000) : -1;
        int rc;
        do {
            rc = poll(&pfd, 1, wait_ms);
        } while (rc < 0 && errno == EINTR);

        if (rc > 0) {
            int so_err = 0;
            socklen_t err_len = sizeof(so_err);
            if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &so_err, &err_len) == 0 && so_err == 0) {
                return fd;
            }
            if (so_err != 0) {
                errno = so_err;
            }
        } else if (rc == 0) {
            errno = ETIMEDOUT;
        }
    }

    int saved = errno;
    close(fd);
    errno = saved;
    return -1;
}

int net_write_all(int fd, const void *buf, size_t len) {
    const uint8_t *ptr = (const uint8_t *)buf;
    size_t written = 0;

    while (written < len) {
        ssize_t n = write(fd, ptr + written, len - written);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = EPIPE;
            return -1;
        }
        written += (size_t)n;
    }

    return 0;
}

int net_write_fmt(int fd, const char *fmt, ...) {
    char buf[MAX_LINE_LEN];
    va_list args;
    va_start(args, fmt);
    int n = vsnprintf(buf, sizeof(buf), fmt, args);
    va_end(args);

    if (n < 0 || (size_t)n >= sizeof(buf)) {
        errno = EMSGSIZE;
        return -1;
    }

    return net_write_all(fd, buf, (size_t)n);
}

void net_reader_init(NetReader *r, int fd) {
    r->fd = fd;
    r->pos = 0;
    r->len = 0;
}

static ssize_t net_reader_fill(NetReader *r) {
    r->pos = 0;
    r->len = 0;
    for (;;) {
        ssize_t n = read(r->fd, r->buf, sizeof(r->buf));
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        r->len = (size_t)n;
        return n;
    }
}

/* Возвращает: 1 - строка прочитана, 0 - чистый EOF, -2 - строка слишком длинная, -1 - ошибка */
int net_reader_read_line(NetReader *r, char *out, size_t max_len) {
    if (r == NULL || out == NULL || max_len < 2) {
        return -1;
    }

    size_t out_len = 0;
    for (;;) {
        while (r->pos < r->len) {
            uint8_t c = r->buf[r->pos++];
            if (c == '\n') {
                if (out_len > 0 && out[out_len - 1] == '\r') {
                    --out_len;
                }
                out[out_len] = '\0';
                return 1;
            }
            if (out_len + 1 >= max_len) {
                return -2;
            }
            out[out_len++] = (char)c;
        }

        ssize_t n = net_reader_fill(r);
        if (n < 0) {
            return -1;
        }
        if (n == 0) {
            return (out_len == 0) ? 0 : -1;
        }
    }
}

int net_reader_read_exact(NetReader *r, void *out, size_t n) {
    if (r == NULL || (n > 0 && out == NULL)) {
        return -1;
    }

    uint8_t *dst = (uint8_t *)out;
    size_t total = 0;

    /* Сначала забираем хвост, уже попавший в буфер при чтении заголовка */
    if (r->pos < r->len) {
        size_t avail = r->len - r->pos;
        size_t take = (avail < n) ? avail : n;
        memcpy(dst, r->buf + r->pos, take);
        r->pos += take;
        total += take;
    }

    while (total < n) {
        ssize_t got = read(r->fd, dst + total, n - total);
        if (got < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (got == 0) {
            return -1;
        }
        total += (size_t)got;
    }

    return 0;
}
