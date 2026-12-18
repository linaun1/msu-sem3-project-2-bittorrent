#ifndef TRACKER_H
#define TRACKER_H

#include "common.h"

#include <pthread.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define TRACKER_MAX_FILES          128
#define TRACKER_MAX_PEERS_PER_FILE 64
#define TRACKER_MAX_ACTIVE_CLIENTS 128

typedef struct {
    char ip[MAX_IP_LEN];
    uint16_t port;
} PeerEndpoint;

typedef struct {
    char name[MAX_FILENAME_LEN + 1];
    uint64_t size;
    char hash[MAX_HASH_LEN + 1];
    PeerEndpoint peers[TRACKER_MAX_PEERS_PER_FILE];
    size_t peer_count;
} FileEntry;

typedef struct {
    pthread_mutex_t mu;
    FileEntry files[TRACKER_MAX_FILES];
    size_t file_count;
} TrackerTable;

typedef enum {
    TRACKER_OK = 0,
    TRACKER_ERR_FULL,
    TRACKER_ERR_CONFLICT
} TrackerStatus;

int tracker_table_init(TrackerTable *table);
void tracker_table_destroy(TrackerTable *table);

TrackerStatus tracker_table_announce(TrackerTable *table,
                                     const char *name,
                                     uint64_t size,
                                     const char *hash,
                                     const char *ip,
                                     uint16_t port);

bool tracker_table_get(TrackerTable *table, const char *name, FileEntry *out_snapshot);

#endif /* TRACKER_H */
