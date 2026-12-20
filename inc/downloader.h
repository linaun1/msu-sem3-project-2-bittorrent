#ifndef DOWNLOADER_H
#define DOWNLOADER_H

#include <signal.h>
#include <stdint.h>

#define DOWNLOADER_MAX_PEERS  64
#define DOWNLOADER_MAX_ROUNDS 3

int downloader_fetch(const char *tracker_ip,
                     uint16_t tracker_port,
                     const char *filename,
                     const volatile sig_atomic_t *stop_flag);

#endif
