#ifndef SEEDER_H
#define SEEDER_H

#include <signal.h>
#include <stdint.h>

#define SEEDER_MAX_ACTIVE_CLIENTS 128

int seeder_run(const char *tracker_ip,
               uint16_t tracker_port,
               uint16_t listen_port,
               const char *filename,
               const volatile sig_atomic_t *stop_flag);

#endif
