#include "common.h"
#include "downloader.h"
#include "net.h"
#include "seeder.h"

#include <arpa/inet.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
    if (sigaction(SIGINT, &sa, NULL) != 0) {
        return -1;
    }
    if (sigaction(SIGTERM, &sa, NULL) != 0) {
        return -1;
    }
    return 0;
}

static void print_usage(const char *prog) {
    fprintf(stderr,
            "Usage:\n"
            "  %s seed <tracker_ip> <tracker_port> <listen_port> <filename>\n"
            "  %s get  <tracker_ip> <tracker_port> <listen_port> <filename>\n"
            "    (for 'get', listen_port=0 downloads without seeding afterwards)\n",
            prog, prog);
}

int main(int argc, char **argv) {
    if (argc != 6) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    const char *mode = argv[1];
    const char *tracker_ip = argv[2];
    uint16_t tracker_port = 0;
    uint16_t listen_port = 0;
    const char *filename = argv[5];

    bool is_seed = (strcmp(mode, "seed") == 0);
    bool is_get = (strcmp(mode, "get") == 0);
    if (!is_seed && !is_get) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    struct in_addr tmp_addr;
    if (inet_pton(AF_INET, tracker_ip, &tmp_addr) != 1 ||
        !parse_port(argv[3], &tracker_port, false) ||
        !parse_port(argv[4], &listen_port, is_get) ||
        !is_valid_filename(filename)) {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    if (net_ignore_sigpipe() != 0 || install_stop_handlers() != 0) {
        perror("signal setup");
        return EXIT_FAILURE;
    }

    if (is_seed) {
        return (seeder_run(tracker_ip, tracker_port, listen_port, filename, &g_stop) == 0)
            ? EXIT_SUCCESS
            : EXIT_FAILURE;
    }

    if (downloader_fetch(tracker_ip, tracker_port, filename, &g_stop) != 0) {
        return EXIT_FAILURE;
    }

    if (listen_port != 0 && !g_stop) {
        if (seeder_run(tracker_ip, tracker_port, listen_port, filename, &g_stop) != 0) {
            return EXIT_FAILURE;
        }
    }

    return EXIT_SUCCESS;
}
