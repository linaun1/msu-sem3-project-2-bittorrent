#include "downloader.h"
#include "common.h"
#include "hash.h"
#include "net.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum {
    PIECE_TODO = 0,
    PIECE_IN_PROGRESS = 1,
    PIECE_DONE = 2
};

typedef struct {
    char ip[MAX_IP_LEN];
    uint16_t port;
} RemotePeer;

typedef struct {
    uint64_t file_size;
    char hash[MAX_HASH_LEN + 1];
    RemotePeer peers[DOWNLOADER_MAX_PEERS];
    size_t peer_count;
} TrackerReply;

typedef struct {
    const char *filename;
    uint64_t file_size;
    uint64_t num_pieces;
    size_t piece_size;
    int part_fd;
    const volatile sig_atomic_t *stop_flag;

    pthread_mutex_t mu;
    uint8_t *piece_state;
    uint64_t scan_hint;
    uint64_t done_count;
    bool io_error;
} DownloadCtx;

typedef struct {
    DownloadCtx *ctx;
    RemotePeer peer;
    uint64_t pieces_got;
} WorkerArg;

static int pwrite_all(int fd, const void *buf, size_t len, off_t offset) {
    const uint8_t *src = (const uint8_t *)buf;
    size_t total = 0;

    while (total < len) {
        ssize_t n = pwrite(fd, src + total, len - total, offset + (off_t)total);
        if (n < 0) {
            if (errno == EINTR) {
                continue;
            }
            return -1;
        }
        if (n == 0) {
            errno = EIO;
            return -1;
        }
        total += (size_t)n;
    }

    return 0;
}

static int query_tracker(const char *tracker_ip,
                         uint16_t tracker_port,
                         const char *filename,
                         TrackerReply *out) {
    memset(out, 0, sizeof(*out));

    int fd = net_connect_tcp(tracker_ip, tracker_port, NET_TIMEOUT_SEC);
    if (fd < 0) {
        log_msg("downloader", "cannot connect to tracker %s:%u: %s",
                tracker_ip, (unsigned)tracker_port, strerror(errno));
        return -1;
    }

    if (net_write_fmt(fd, "GET %s\n", filename) != 0) {
        log_msg("downloader", "failed to send GET: %s", strerror(errno));
        close(fd);
        return -1;
    }

    NetReader reader;
    net_reader_init(&reader, fd);

    char line[MAX_LINE_LEN];
    int rc = net_reader_read_line(&reader, line, sizeof(line));
    if (rc != 1) {
        log_msg("downloader", "tracker closed connection on GET");
        close(fd);
        return -1;
    }

    if (strcmp(line, "NOFILE") == 0) {
        log_msg("downloader", "file '%s' not found on tracker (NOFILE)", filename);
        close(fd);
        return -1;
    }

    char *tokens[5];
    int ntokens = split_tokens(line, tokens, 5);
    uint64_t peer_count = 0;
    if (ntokens != 4 ||
        strcmp(tokens[0], "FILE") != 0 ||
        !parse_uint64(tokens[1], &out->file_size) ||
        !is_valid_hash(tokens[2]) ||
        !parse_uint64(tokens[3], &peer_count) ||
        peer_count == 0 ||
        peer_count > DOWNLOADER_MAX_PEERS) {
        log_msg("downloader", "invalid tracker response: %s", line);
        close(fd);
        return -1;
    }

    snprintf(out->hash, sizeof(out->hash), "%s", tokens[2]);

    for (uint64_t i = 0; i < peer_count; ++i) {
        rc = net_reader_read_line(&reader, line, sizeof(line));
        if (rc != 1) {
            log_msg("downloader", "truncated peer list from tracker");
            close(fd);
            return -1;
        }

        char *ptok[3];
        int pnt = split_tokens(line, ptok, 3);
        struct in_addr tmp_addr;
        uint16_t peer_port = 0;
        if (pnt != 2 ||
            inet_pton(AF_INET, ptok[0], &tmp_addr) != 1 ||
            !parse_port(ptok[1], &peer_port, false)) {
            log_msg("downloader", "invalid peer line from tracker");
            close(fd);
            return -1;
        }

        snprintf(out->peers[out->peer_count].ip,
                 sizeof(out->peers[out->peer_count].ip), "%s", ptok[0]);
        out->peers[out->peer_count].port = peer_port;
        out->peer_count++;
    }

    close(fd);
    return 0;
}

static bool take_next_piece(DownloadCtx *ctx, uint64_t *out_idx) {
    pthread_mutex_lock(&ctx->mu);
    for (uint64_t step = 0; step < ctx->num_pieces; ++step) {
        uint64_t idx = (ctx->scan_hint + step) % ctx->num_pieces;
        if (ctx->piece_state[idx] == PIECE_TODO) {
            ctx->piece_state[idx] = PIECE_IN_PROGRESS;
            ctx->scan_hint = (idx + 1ULL) % ctx->num_pieces;
            *out_idx = idx;
            pthread_mutex_unlock(&ctx->mu);
            return true;
        }
    }
    pthread_mutex_unlock(&ctx->mu);
    return false;
}

static void release_piece(DownloadCtx *ctx, uint64_t idx) {
    pthread_mutex_lock(&ctx->mu);
    if (ctx->piece_state[idx] == PIECE_IN_PROGRESS) {
        ctx->piece_state[idx] = PIECE_TODO;
    }
    pthread_mutex_unlock(&ctx->mu);
}

static void mark_piece_done(DownloadCtx *ctx, uint64_t idx) {
    pthread_mutex_lock(&ctx->mu);
    ctx->piece_state[idx] = PIECE_DONE;
    ctx->done_count++;
    pthread_mutex_unlock(&ctx->mu);
}

static void *download_worker(void *arg) {
    WorkerArg *wa = (WorkerArg *)arg;
    DownloadCtx *ctx = wa->ctx;

    int fd = net_connect_tcp(wa->peer.ip, wa->peer.port, NET_TIMEOUT_SEC);
    if (fd < 0) {
        log_msg("downloader", "cannot connect to peer %s:%u: %s",
                wa->peer.ip, (unsigned)wa->peer.port, strerror(errno));
        return NULL;
    }

    NetReader reader;
    net_reader_init(&reader, fd);

    uint8_t buf[DEFAULT_PIECE_SIZE];
    char line[MAX_LINE_LEN];

    while (!(*ctx->stop_flag)) {
        uint64_t idx = 0;
        if (!take_next_piece(ctx, &idx)) {
            break;
        }

        uint64_t offset = idx * (uint64_t)ctx->piece_size;
        uint64_t remaining = ctx->file_size - offset;
        size_t expected_len = (remaining < ctx->piece_size) ? (size_t)remaining : ctx->piece_size;

        if (net_write_fmt(fd, "PIECE %s %" PRIu64 "\n", ctx->filename, idx) != 0) {
            release_piece(ctx, idx);
            break;
        }

        int rc = net_reader_read_line(&reader, line, sizeof(line));
        if (rc != 1) {
            release_piece(ctx, idx);
            break;
        }

        char *tokens[3];
        int ntokens = split_tokens(line, tokens, 3);
        uint64_t resp_len = 0;
        // Сверяемся с ожидаемой длиной куска, не доверяя значению от удалённого пира
        if (ntokens != 2 ||
            strcmp(tokens[0], "DATA") != 0 ||
            !parse_uint64(tokens[1], &resp_len) ||
            resp_len != (uint64_t)expected_len) {
            release_piece(ctx, idx);
            break;
        }

        if (net_reader_read_exact(&reader, buf, expected_len) != 0) {
            release_piece(ctx, idx);
            break;
        }

        if (pwrite_all(ctx->part_fd, buf, expected_len, (off_t)offset) != 0) {
            pthread_mutex_lock(&ctx->mu);
            ctx->io_error = true;
            pthread_mutex_unlock(&ctx->mu);
            release_piece(ctx, idx);
            break;
        }

        mark_piece_done(ctx, idx);
        wa->pieces_got++;
        log_msg("downloader", "piece %" PRIu64 "/%" PRIu64 " (%zu B) from %s:%u",
                idx, ctx->num_pieces, expected_len, wa->peer.ip, (unsigned)wa->peer.port);
    }

    close(fd);
    return NULL;
}

int downloader_fetch(const char *tracker_ip,
                     uint16_t tracker_port,
                     const char *filename,
                     const volatile sig_atomic_t *stop_flag) {
    if (!is_valid_filename(filename)) {
        log_msg("downloader", "invalid filename: %s", filename ? filename : "(null)");
        return -1;
    }

    TrackerReply reply;
    if (query_tracker(tracker_ip, tracker_port, filename, &reply) != 0) {
        return -1;
    }

    char part_path[MAX_FILENAME_LEN + 6];
    int n = snprintf(part_path, sizeof(part_path), "%s.part", filename);
    if (n < 0 || (size_t)n >= sizeof(part_path)) {
        log_msg("downloader", "filename too long for .part");
        return -1;
    }

    int part_fd = open(part_path, O_RDWR | O_CREAT | O_TRUNC, 0644);
    if (part_fd < 0) {
        log_msg("downloader", "cannot create '%s': %s", part_path, strerror(errno));
        return -1;
    }

    if (reply.file_size > 0 && ftruncate(part_fd, (off_t)reply.file_size) != 0) {
        log_msg("downloader", "ftruncate failed on '%s': %s", part_path, strerror(errno));
        close(part_fd);
        unlink(part_path);
        return -1;
    }

    uint64_t num_pieces = (reply.file_size == 0)
        ? 0ULL
        : (1ULL + (reply.file_size - 1ULL) / DEFAULT_PIECE_SIZE);

    log_msg("downloader", "fetching '%s' (%" PRIu64 " B, %" PRIu64 " pieces) from %zu peer(s)",
            filename, reply.file_size, num_pieces, reply.peer_count);

    if (num_pieces > 0) {
        DownloadCtx ctx;
        memset(&ctx, 0, sizeof(ctx));
        ctx.filename = filename;
        ctx.file_size = reply.file_size;
        ctx.num_pieces = num_pieces;
        ctx.piece_size = DEFAULT_PIECE_SIZE;
        ctx.part_fd = part_fd;
        ctx.stop_flag = stop_flag;

        ctx.piece_state = calloc((size_t)num_pieces, sizeof(uint8_t));
        if (ctx.piece_state == NULL) {
            perror("calloc");
            close(part_fd);
            unlink(part_path);
            return -1;
        }

        if (pthread_mutex_init(&ctx.mu, NULL) != 0) {
            perror("pthread_mutex_init");
            free(ctx.piece_state);
            close(part_fd);
            unlink(part_path);
            return -1;
        }

        for (int round = 1; round <= DOWNLOADER_MAX_ROUNDS; ++round) {
            if (round > 1) {
                log_msg("downloader", "retry round %d/%d (%" PRIu64 "/%" PRIu64 " pieces done)",
                        round, DOWNLOADER_MAX_ROUNDS, ctx.done_count, ctx.num_pieces);

                TrackerReply fresh;
                if (query_tracker(tracker_ip, tracker_port, filename, &fresh) == 0 &&
                    fresh.file_size == reply.file_size &&
                    strcmp(fresh.hash, reply.hash) == 0) {
                    reply = fresh;
                }
            }

            pthread_t tids[DOWNLOADER_MAX_PEERS];
            WorkerArg args[DOWNLOADER_MAX_PEERS];
            bool started[DOWNLOADER_MAX_PEERS];
            memset(started, 0, sizeof(started));

            for (size_t i = 0; i < reply.peer_count; ++i) {
                args[i].ctx = &ctx;
                args[i].peer = reply.peers[i];
                args[i].pieces_got = 0;

                int trc = pthread_create(&tids[i], NULL, download_worker, &args[i]);
                if (trc == 0) {
                    started[i] = true;
                } else {
                    log_msg("downloader", "pthread_create failed: %s", strerror(trc));
                }
            }

            for (size_t i = 0; i < reply.peer_count; ++i) {
                if (started[i]) {
                    pthread_join(tids[i], NULL);
                }
            }

            if (ctx.done_count == ctx.num_pieces || ctx.io_error || *stop_flag) {
                break;
            }
        }

        bool complete = (ctx.done_count == ctx.num_pieces) && !ctx.io_error && !(*stop_flag);
        pthread_mutex_destroy(&ctx.mu);
        free(ctx.piece_state);

        if (!complete) {
            log_msg("downloader", "download failed: %" PRIu64 "/%" PRIu64 " pieces received",
                    ctx.done_count, num_pieces);
            close(part_fd);
            unlink(part_path);
            return -1;
        }
    }

    if (close(part_fd) != 0) {
        log_msg("downloader", "close '%s' failed: %s", part_path, strerror(errno));
        unlink(part_path);
        return -1;
    }

    // Проверяем хеш целиком до переименования; при несовпадении удаляем .part
    char actual_hash[SHA256_HEX_LEN + 1];
    if (sha256_file_hex(part_path, actual_hash) != 0) {
        log_msg("downloader", "failed to hash '%s': %s", part_path, strerror(errno));
        unlink(part_path);
        return -1;
    }

    if (strcmp(actual_hash, reply.hash) != 0) {
        log_msg("downloader", "hash mismatch for '%s': expected %s, got %s; removing '%s'",
                filename, reply.hash, actual_hash, part_path);
        unlink(part_path);
        return -1;
    }

    if (rename(part_path, filename) != 0) {
        log_msg("downloader", "rename '%s' -> '%s' failed: %s",
                part_path, filename, strerror(errno));
        unlink(part_path);
        return -1;
    }

    log_msg("downloader", "successfully downloaded and verified '%s' (sha256=%s)",
            filename, actual_hash);
    return 0;
}
