#include "tracker.h"
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void handle_stop_signal(int sig) {
    (void)sig;
    g_stop = 1;
}

static int install_stop_handlers(void) {
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = handle_stop_signal;
    if (sigemptyset(&sa.sa_mask) != 0) {
        return -1;
    }
    /* No SA_RESTART so blocking syscalls wake up promptly on SIGINT/SIGTERM. */
    if (sigaction(SIGINT, &sa, NULL) != 0) {
        return -1;
    }
    if (sigaction(SIGTERM, &sa, NULL) != 0) {
        return -1;
    }
    return 0;
}

int tracker_table_init(TrackerTable *table) {
    memset(table, 0, sizeof(*table));
    if (pthread_mutex_init(&table->mu, NULL) != 0) {
        return -1;
    }
    return 0;
}

void tracker_table_destroy(TrackerTable *table) {
    pthread_mutex_destroy(&table->mu);
}

TrackerStatus tracker_table_announce(TrackerTable *table,
                                     const char *name,
                                     uint64_t size,
                                     const char *hash,
                                     const char *ip,
                                     uint16_t port) {
    pthread_mutex_lock(&table->mu);

    for (size_t i = 0; i < table->file_count; ++i) {
        FileEntry *entry = &table->files[i];
        if (strcmp(entry->name, name) != 0) {
            continue;
        }

        if (entry->size != size || strcmp(entry->hash, hash) != 0) {
            pthread_mutex_unlock(&table->mu);
            return TRACKER_ERR_CONFLICT;
        }

        for (size_t j = 0; j < entry->peer_count; ++j) {
            if (entry->peers[j].port == port && strcmp(entry->peers[j].ip, ip) == 0) {
                pthread_mutex_unlock(&table->mu);
                return TRACKER_OK;
            }
        }

        if (entry->peer_count >= TRACKER_MAX_PEERS_PER_FILE) {
            pthread_mutex_unlock(&table->mu);
            return TRACKER_ERR_FULL;
        }

        PeerEndpoint *peer = &entry->peers[entry->peer_count++];
        snprintf(peer->ip, sizeof(peer->ip), "%s", ip);
        peer->port = port;

        pthread_mutex_unlock(&table->mu);
        return TRACKER_OK;
    }

    if (table->file_count >= TRACKER_MAX_FILES) {
        pthread_mutex_unlock(&table->mu);
        return TRACKER_ERR_FULL;
    }

    FileEntry *entry = &table->files[table->file_count++];
    memset(entry, 0, sizeof(*entry));
    snprintf(entry->name, sizeof(entry->name), "%s", name);
    entry->size = size;
    snprintf(entry->hash, sizeof(entry->hash), "%s", hash);
    snprintf(entry->peers[0].ip, sizeof(entry->peers[0].ip), "%s", ip);
    entry->peers[0].port = port;
    entry->peer_count = 1;

    pthread_mutex_unlock(&table->mu);
    return TRACKER_OK;
}

bool tracker_table_get(TrackerTable *table, const char *name, FileEntry *out_snapshot) {
    pthread_mutex_lock(&table->mu);

    for (size_t i = 0; i < table->file_count; ++i) {
        if (strcmp(table->files[i].name, name) == 0) {
            *out_snapshot = table->files[i];
            pthread_mutex_unlock(&table->mu);
            return true;
        }
    }

    pthread_mutex_unlock(&table->mu);
    return false;
}

/* Splits a line in-place by ASCII spaces. Returns number of tokens, or -1 if > max_tokens. */
static int split_tokens(char *line, char **tokens, int max_tokens) {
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

typedef struct TrackerServer TrackerServer;

typedef struct {
    bool in_use;
    bool finished;
    int fd;
    pthread_t tid;
    char peer_ip[MAX_IP_LEN];
    TrackerServer *srv;
} ClientSlot;

struct TrackerServer {
    TrackerTable table;
    pthread_mutex_t slots_mu;
    ClientSlot slots[TRACKER_MAX_ACTIVE_CLIENTS];
};

static int handle_announce(TrackerTable *table,
                           int fd,
                           const char *peer_ip,
                           char **tokens,
                           int ntokens) {
    if (ntokens != 5) {
        return net_write_fmt(fd, "ERR invalid_args\n");
    }

    const char *name = tokens[1];
    uint64_t size = 0;
    const char *hash = tokens[3];
    uint16_t port = 0;

    if (!is_valid_filename(name) ||
        !parse_uint64(tokens[2], &size) ||
        !is_valid_hash(hash) ||
        !parse_port(tokens[4], &port, false)) {
        return net_write_fmt(fd, "ERR invalid_args\n");
    }

    TrackerStatus st = tracker_table_announce(table, name, size, hash, peer_ip, port);
    switch (st) {
        case TRACKER_OK:
            log_msg("tracker", "ANNOUNCE %s (%" PRIu64 " B) from %s:%u -> OK",
                    name, size, peer_ip, (unsigned)port);
            return net_write_fmt(fd, "OK\n");
        case TRACKER_ERR_CONFLICT:
            log_msg("tracker", "ANNOUNCE %s from %s:%u -> ERR conflict",
                    name, peer_ip, (unsigned)port);
            return net_write_fmt(fd, "ERR conflict\n");
        case TRACKER_ERR_FULL:
            log_msg("tracker", "ANNOUNCE %s from %s:%u -> ERR full",
                    name, peer_ip, (unsigned)port);
            return net_write_fmt(fd, "ERR full\n");
    }
    return -1;
}

static int handle_get(TrackerTable *table, int fd, char **tokens, int ntokens) {
    if (ntokens != 2) {
        return net_write_fmt(fd, "ERR invalid_args\n");
    }

    const char *name = tokens[1];
    if (!is_valid_filename(name)) {
        return net_write_fmt(fd, "ERR invalid_name\n");
    }

    FileEntry snap;
    if (!tracker_table_get(table, name, &snap)) {
        return net_write_fmt(fd, "NOFILE\n");
    }

    if (net_write_fmt(fd, "FILE %" PRIu64 " %s %zu\n",
                      snap.size, snap.hash, snap.peer_count) != 0) {
        return -1;
    }

    for (size_t i = 0; i < snap.peer_count; ++i) {
        if (net_write_fmt(fd, "%s %u\n",
                          snap.peers[i].ip, (unsigned)snap.peers[i].port) != 0) {
            return -1;
        }
    }

    return 0;
}

static void *client_worker(void *arg) {
    ClientSlot *slot = (ClientSlot *)arg;
    TrackerServer *srv = slot->srv;
    int fd = slot->fd;

    NetReader reader;
    net_reader_init(&reader, fd);

    char line[MAX_LINE_LEN];
    while (!g_stop) {
        int rc = net_reader_read_line(&reader, line, sizeof(line));
        if (rc == 0) {
            break; /* Clean client disconnect. */
        }
        if (rc == -2) {
            (void)net_write_fmt(fd, "ERR line_too_long\n");
            break;
        }
        if (rc < 0) {
            break; /* Timeout or I/O error. */
        }

        char *tokens[6];
        int ntokens = split_tokens(line, tokens, 6);
        if (ntokens <= 0) {
            if (net_write_fmt(fd, "ERR bad_request\n") != 0) {
                break;
            }
            continue;
        }

        int write_rc = 0;
        if (strcmp(tokens[0], "ANNOUNCE") == 0) {
            write_rc = handle_announce(&srv->table, fd, slot->peer_ip, tokens, ntokens);
        } else if (strcmp(tokens[0], "GET") == 0) {
            write_rc = handle_get(&srv->table, fd, tokens, ntokens);
        } else {
            write_rc = net_write_fmt(fd, "ERR unknown_command\n");
        }

        if (write_rc != 0) {
            break;
        }
    }

    /* Close socket under slots_mu so shutdown path never touches a closed fd. */
    pthread_mutex_lock(&srv->slots_mu);
    if (slot->fd >= 0) {
        close(slot->fd);
        slot->fd = -1;
    }
    slot->finished = true;
    pthread_mutex_unlock(&srv->slots_mu);

    return NULL;
}

static void reap_finished_slots(TrackerServer *srv) {
    for (size_t i = 0; i < TRACKER_MAX_ACTIVE_CLIENTS; ++i) {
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

static void shutdown_all_slots(TrackerServer *srv) {
    pthread_mutex_lock(&srv->slots_mu);
    for (size_t i = 0; i < TRACKER_MAX_ACTIVE_CLIENTS; ++i) {
        if (srv->slots[i].in_use && srv->slots[i].fd >= 0) {
            shutdown(srv->slots[i].fd, SHUT_RDWR);
        }
    }
    pthread_mutex_unlock(&srv->slots_mu);

    for (size_t i = 0; i < TRACKER_MAX_ACTIVE_CLIENTS; ++i) {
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

static ClientSlot *acquire_free_slot(TrackerServer *srv) {
    pthread_mutex_lock(&srv->slots_mu);
    for (size_t i = 0; i < TRACKER_MAX_ACTIVE_CLIENTS; ++i) {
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

int main(int argc, char **argv) {
    uint16_t port = DEFAULT_TRACKER_PORT;
    if (argc == 2) {
        if (!parse_port(argv[1], &port, false)) {
            fprintf(stderr, "Usage: %s [port]\n", argv[0]);
            return EXIT_FAILURE;
        }
    } else if (argc > 2) {
        fprintf(stderr, "Usage: %s [port]\n", argv[0]);
        return EXIT_FAILURE;
    }

    if (net_ignore_sigpipe() != 0 || install_stop_handlers() != 0) {
        perror("signal setup");
        return EXIT_FAILURE;
    }

    TrackerServer *srv = calloc(1, sizeof(*srv));
    if (srv == NULL) {
        perror("calloc");
        return EXIT_FAILURE;
    }
    for (size_t i = 0; i < TRACKER_MAX_ACTIVE_CLIENTS; ++i) {
        srv->slots[i].fd = -1;
    }

    if (tracker_table_init(&srv->table) != 0) {
        perror("tracker_table_init");
        free(srv);
        return EXIT_FAILURE;
    }
    if (pthread_mutex_init(&srv->slots_mu, NULL) != 0) {
        perror("pthread_mutex_init");
        tracker_table_destroy(&srv->table);
        free(srv);
        return EXIT_FAILURE;
    }

    int listen_fd = net_listen_tcp(port, 64);
    if (listen_fd < 0) {
        perror("net_listen_tcp");
        pthread_mutex_destroy(&srv->slots_mu);
        tracker_table_destroy(&srv->table);
        free(srv);
        return EXIT_FAILURE;
    }

    log_msg("tracker", "listening on 0.0.0.0:%u", (unsigned)port);

    while (!g_stop) {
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
            perror("net_set_timeouts");
            close(client_fd);
            continue;
        }

        char ip_buf[MAX_IP_LEN];
        if (inet_ntop(AF_INET, &client_addr.sin_addr, ip_buf, sizeof(ip_buf)) == NULL) {
            close(client_fd);
            continue;
        }

        reap_finished_slots(srv);
        ClientSlot *slot = acquire_free_slot(srv);
        if (slot == NULL) {
            (void)net_write_fmt(client_fd, "ERR busy\n");
            close(client_fd);
            continue;
        }

        slot->fd = client_fd;
        snprintf(slot->peer_ip, sizeof(slot->peer_ip), "%s", ip_buf);

        int trc = pthread_create(&slot->tid, NULL, client_worker, slot);
        if (trc != 0) {
            log_msg("tracker", "pthread_create failed: %s", strerror(trc));
            pthread_mutex_lock(&srv->slots_mu);
            close(slot->fd);
            slot->fd = -1;
            slot->in_use = false;
            pthread_mutex_unlock(&srv->slots_mu);
        }
    }

    log_msg("tracker", "shutting down...");
    close(listen_fd);
    shutdown_all_slots(srv);
    pthread_mutex_destroy(&srv->slots_mu);
    tracker_table_destroy(&srv->table);
    free(srv);

    return EXIT_SUCCESS;
}
