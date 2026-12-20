#include "seeder.h"
#include "common.h"
#include "hash.h"
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct SeederServer SeederServer;

typedef struct {
    bool in_use;
    bool finished;
    int fd;
    pthread_t tid;
    char peer_ip[MAX_IP_LEN];
    SeederServer *srv;
} SeedSlot;

struct SeederServer {
    char filename[MAX_FILENAME_LEN + 1];
    uint64_t file_size;
    uint64_t num_pieces;
    size_t piece_size;
    int file_fd;
    const volatile sig_atomic_t *stop_flag;
    pthread_mutex_t slots_mu;
    SeedSlot slots[SEEDER_MAX_ACTIVE_CLIENTS];
};

static int pread_all(int fd, void *buf, size_t len, off_t offset) {
    uint8_t *dst = (uint8_t *)buf;
    size_t total = 0;

    while (total < len) {
        ssize_t n = pread(fd, dst + total, len - total, offset + (off_t)total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            return -1;
        }
        total += (size_t)n;
    }

    return 0;
}

static int announce_to_tracker(const char *tracker_ip,
                               uint16_t tracker_port,
                               const char *filename,
                               uint64_t file_size,
                               const char *hash,
                               uint16_t listen_port) {
    int fd = net_connect_tcp(tracker_ip, tracker_port, NET_TIMEOUT_SEC);
    if (fd < 0) {
        log_msg("seeder", "cannot connect to tracker %s:%u: %s",
                tracker_ip, (unsigned)tracker_port, strerror(errno));
        return -1;
    }

    if (net_write_fmt(fd, "ANNOUNCE %s %" PRIu64 " %s %u\n",
                      filename, file_size, hash, (unsigned)listen_port) != 0) {
        log_msg("seeder", "failed to send ANNOUNCE: %s", strerror(errno));
        close(fd);
        return -1;
    }

    NetReader reader;
    net_reader_init(&reader, fd);

    char resp[MAX_LINE_LEN];
    int rc = net_reader_read_line(&reader, resp, sizeof(resp));
    close(fd);

    if (rc != 1) {
        log_msg("seeder", "no valid response to ANNOUNCE from tracker");
        return -1;
    }
    if (strcmp(resp, "OK") != 0) {
        log_msg("seeder", "tracker rejected ANNOUNCE: %s", resp);
        return -1;
    }

    return 0;
}

static int handle_piece(SeederServer *srv, int fd, char **tokens, int ntokens) {
    if (ntokens != 3) {
        return net_write_fmt(fd, "ERR\n");
    }

    const char *name = tokens[1];
    uint64_t piece_idx = 0;
    if (!is_valid_filename(name) ||
        strcmp(name, srv->filename) != 0 ||
        !parse_uint64(tokens[2], &piece_idx) ||
        piece_idx >= srv->num_pieces) {
        return net_write_fmt(fd, "ERR\n");
    }

    uint64_t offset = piece_idx * (uint64_t)srv->piece_size;
    uint64_t remaining = srv->file_size - offset;
    size_t chunk_len = (remaining < srv->piece_size) ? (size_t)remaining : srv->piece_size;

    uint8_t buf[DEFAULT_PIECE_SIZE];
    if (pread_all(srv->file_fd, buf, chunk_len, (off_t)offset) != 0) {
        return net_write_fmt(fd, "ERR\n");
    }

    if (net_write_fmt(fd, "DATA %zu\n", chunk_len) != 0) {
        return -1;
    }
    return net_write_all(fd, buf, chunk_len);
}

static void *seed_client_worker(void *arg) {
    SeedSlot *slot = (SeedSlot *)arg;
    SeederServer *srv = slot->srv;
    int fd = slot->fd;

    NetReader reader;
    net_reader_init(&reader, fd);

    char line[MAX_LINE_LEN];
    while (!(*srv->stop_flag)) {
        int rc = net_reader_read_line(&reader, line, sizeof(line));
        if (rc == 0) {
            break;
        }
        if (rc == -2) {
            (void)net_write_fmt(fd, "ERR\n");
            break;
        }
        if (rc < 0) {
            break;
        }

        char *tokens[4];
        int ntokens = split_tokens(line, tokens, 4);
        int write_rc = 0;
        if (ntokens > 0 && strcmp(tokens[0], "PIECE") == 0) {
            write_rc = handle_piece(srv, fd, tokens, ntokens);
        } else {
            write_rc = net_write_fmt(fd, "ERR\n");
        }

        if (write_rc != 0) {
            break;
        }
    }

    // Закрываем сокет под slots_mu, чтобы при остановке не трогать уже закрытый fd
    pthread_mutex_lock(&srv->slots_mu);
    if (slot->fd >= 0) {
        close(slot->fd);
        slot->fd = -1;
    }
    slot->finished = true;
    pthread_mutex_unlock(&srv->slots_mu);

    return NULL;
}

static void reap_finished_slots(SeederServer *srv) {
    for (size_t i = 0; i < SEEDER_MAX_ACTIVE_CLIENTS; ++i) {
        pthread_t tid;
        bool should_join = false;

        pthread_mutex_lock(&srv->slots_mu);
        if (srv->slots[i].in_use && srv->slots[i].finished) {
            tid = srv->slots[i].tid;
            should_join = true;
        }
        pthread_mutex_unlock(&srv->slots_mu);

        if (should_join) {
            pthread_join(tid, NULL);
            pthread_mutex_lock(&srv->slots_mu);
            srv->slots[i].in_use = false;
            srv->slots[i].finished = false;
            srv->slots[i].fd = -1;
            pthread_mutex_unlock(&srv->slots_mu);
        }
    }
}

static void shutdown_all_slots(SeederServer *srv) {
    pthread_mutex_lock(&srv->slots_mu);
    for (size_t i = 0; i < SEEDER_MAX_ACTIVE_CLIENTS; ++i) {
        if (srv->slots[i].in_use && srv->slots[i].fd >= 0) {
            shutdown(srv->slots[i].fd, SHUT_RDWR);
        }
    }
    pthread_mutex_unlock(&srv->slots_mu);

    for (size_t i = 0; i < SEEDER_MAX_ACTIVE_CLIENTS; ++i) {
        pthread_t tid;
        bool need_join = false;

        pthread_mutex_lock(&srv->slots_mu);
        if (srv->slots[i].in_use) {
            tid = srv->slots[i].tid;
            need_join = true;
        }
        pthread_mutex_unlock(&srv->slots_mu);

        if (need_join) {
            pthread_join(tid, NULL);
            pthread_mutex_lock(&srv->slots_mu);
            srv->slots[i].in_use = false;
            srv->slots[i].finished = false;
            srv->slots[i].fd = -1;
            pthread_mutex_unlock(&srv->slots_mu);
        }
    }
}

static SeedSlot *acquire_free_slot(SeederServer *srv) {
    pthread_mutex_lock(&srv->slots_mu);
    for (size_t i = 0; i < SEEDER_MAX_ACTIVE_CLIENTS; ++i) {
        if (!srv->slots[i].in_use) {
            srv->slots[i].in_use = true;
            srv->slots[i].finished = false;
            srv->slots[i].fd = -1;
            srv->slots[i].srv = srv;
            pthread_mutex_unlock(&srv->slots_mu);
            return &srv->slots[i];
        }
    }
    pthread_mutex_unlock(&srv->slots_mu);
    return NULL;
}

int seeder_run(const char *tracker_ip,
               uint16_t tracker_port,
               uint16_t listen_port,
               const char *filename,
               const volatile sig_atomic_t *stop_flag) {
    if (!is_valid_filename(filename)) {
        log_msg("seeder", "invalid filename: %s", filename ? filename : "(null)");
        return -1;
    }

    // Проверяем, что это именно обычный файл в текущем каталоге (не каталог и не симлинк)
    int file_fd = open(filename, O_RDONLY | O_NOFOLLOW);
    if (file_fd < 0) {
        log_msg("seeder", "cannot open '%s': %s", filename, strerror(errno));
        return -1;
    }

    struct stat st;
    if (fstat(file_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        log_msg("seeder", "'%s' is not a regular file", filename);
        close(file_fd);
        return -1;
    }

    uint64_t file_size = (uint64_t)st.st_size;
    char hash[SHA256_HEX_LEN + 1];
    if (sha256_file_hex(filename, hash) != 0) {
        log_msg("seeder", "failed to hash '%s': %s", filename, strerror(errno));
        close(file_fd);
        return -1;
    }

    // Сначала начинаем слушать порт, и только потом объявляем файл трекеру
    int listen_fd = net_listen_tcp(listen_port, 64);
    if (listen_fd < 0) {
        log_msg("seeder", "cannot listen on port %u: %s", (unsigned)listen_port, strerror(errno));
        close(file_fd);
        return -1;
    }

    if (announce_to_tracker(tracker_ip, tracker_port, filename, file_size, hash, listen_port) != 0) {
        close(listen_fd);
        close(file_fd);
        return -1;
    }

    SeederServer *srv = calloc(1, sizeof(*srv));
    if (srv == NULL) {
        perror("calloc");
        close(listen_fd);
        close(file_fd);
        return -1;
    }

    snprintf(srv->filename, sizeof(srv->filename), "%s", filename);
    srv->file_size = file_size;
    srv->piece_size = DEFAULT_PIECE_SIZE;
    srv->num_pieces = (file_size == 0) ? 0 : (1ULL + (file_size - 1ULL) / srv->piece_size);
    srv->file_fd = file_fd;
    srv->stop_flag = stop_flag;
    for (size_t i = 0; i < SEEDER_MAX_ACTIVE_CLIENTS; ++i) {
        srv->slots[i].fd = -1;
    }

    if (pthread_mutex_init(&srv->slots_mu, NULL) != 0) {
        perror("pthread_mutex_init");
        free(srv);
        close(listen_fd);
        close(file_fd);
        return -1;
    }

    log_msg("seeder", "seeding '%s' (%" PRIu64 " B, %" PRIu64 " pieces, sha256=%s) on port %u",
            srv->filename, srv->file_size, srv->num_pieces, hash, (unsigned)listen_port);

    while (!(*stop_flag)) {
        reap_finished_slots(srv);

        struct pollfd pfd;
        pfd.fd = listen_fd;
        pfd.events = POLLIN;
        pfd.revents = 0;

        int prc = poll(&pfd, 1, 200);
        if (prc < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("poll");
            break;
        }
        if (prc == 0) {
            continue;
        }

        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &addr_len);
        if (client_fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
                continue;
            }
            perror("accept");
            continue;
        }

        if (net_set_timeouts(client_fd, NET_TIMEOUT_SEC) != 0) {
            close(client_fd);
            continue;
        }

        char ip_buf[MAX_IP_LEN];
        if (inet_ntop(AF_INET, &client_addr.sin_addr, ip_buf, sizeof(ip_buf)) == NULL) {
            close(client_fd);
            continue;
        }

        reap_finished_slots(srv);
        SeedSlot *slot = acquire_free_slot(srv);
        if (slot == NULL) {
            (void)net_write_fmt(client_fd, "ERR\n");
            close(client_fd);
            continue;
        }

        slot->fd = client_fd;
        snprintf(slot->peer_ip, sizeof(slot->peer_ip), "%s", ip_buf);

        int trc = pthread_create(&slot->tid, NULL, seed_client_worker, slot);
        if (trc != 0) {
            log_msg("seeder", "pthread_create failed: %s", strerror(trc));
            pthread_mutex_lock(&srv->slots_mu);
            close(slot->fd);
            slot->fd = -1;
            slot->in_use = false;
            pthread_mutex_unlock(&srv->slots_mu);
        }
    }

    log_msg("seeder", "shutting down...");
    close(listen_fd);
    shutdown_all_slots(srv);
    pthread_mutex_destroy(&srv->slots_mu);
    close(file_fd);
    free(srv);

    return 0;
}
