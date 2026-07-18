/*
 * echo_server.c — Standalone concurrent TCP echo server for backend testing.
 *
 * Usage:  ./bin/echo_server <port>
 *
 * Uses select() to handle many connections concurrently.
 * Reads bytes from each client and writes them straight back.
 * Clean shutdown on SIGINT / SIGTERM.
 */

#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/select.h>

#define BUF_SIZE  4096
#define MAX_CONNS 1024

static volatile int g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

int main(int argc, char *argv[]) {
    if (argc != 2) {
        fprintf(stderr, "Usage: %s <port>\n", argv[0]);
        return EXIT_FAILURE;
    }

    int port = atoi(argv[1]);
    if (port <= 0 || port > 65535) {
        fprintf(stderr, "Invalid port: %s\n", argv[1]);
        return EXIT_FAILURE;
    }

    signal(SIGINT,  handle_signal);
    signal(SIGTERM, handle_signal);

    int listen_fd = create_listener(port);
    if (listen_fd < 0) return EXIT_FAILURE;

    printf("[echo] listening on port %d\n", port);
    fflush(stdout);

    /* Track all active client fds */
    int clients[MAX_CONNS];
    for (int i = 0; i < MAX_CONNS; i++) clients[i] = -1;

    char buf[BUF_SIZE];

    while (g_running) {
        fd_set rfds, wfds;
        FD_ZERO(&rfds);
        FD_ZERO(&wfds);

        FD_SET(listen_fd, &rfds);
        int max_fd = listen_fd;

        for (int i = 0; i < MAX_CONNS; i++) {
            if (clients[i] >= 0) {
                FD_SET(clients[i], &rfds);
                if (clients[i] > max_fd) max_fd = clients[i];
            }
        }

        struct timeval tv = {1, 0};
        int n = select(max_fd + 1, &rfds, &wfds, NULL, &tv);
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("select");
            break;
        }

        /* Accept new connections */
        if (FD_ISSET(listen_fd, &rfds)) {
            int cfd = accept(listen_fd, NULL, NULL);
            if (cfd >= 0) {
                int placed = 0;
                for (int i = 0; i < MAX_CONNS; i++) {
                    if (clients[i] < 0) {
                        clients[i] = cfd;
                        placed = 1;
                        printf("[echo] accepted connection fd=%d\n", cfd);
                        fflush(stdout);
                        break;
                    }
                }
                if (!placed) {
                    fprintf(stderr, "[echo] too many connections, dropping fd=%d\n", cfd);
                    close(cfd);
                }
            }
        }

        /* Service existing clients */
        for (int i = 0; i < MAX_CONNS; i++) {
            int cfd = clients[i];
            if (cfd < 0) continue;

            if (FD_ISSET(cfd, &rfds)) {
                ssize_t r = read(cfd, buf, sizeof(buf));
                if (r <= 0) {
                    /* EOF or error */
                    printf("[echo] client fd=%d disconnected\n", cfd);
                    fflush(stdout);
                    close(cfd);
                    clients[i] = -1;
                    continue;
                }
                /* Echo all bytes back */
                ssize_t written = 0;
                while (written < r) {
                    ssize_t w = write(cfd, buf + written, (size_t)(r - written));
                    if (w < 0) {
                        if (errno == EINTR) continue;
                        perror("write");
                        close(cfd);
                        clients[i] = -1;
                        break;
                    }
                    written += w;
                }
            }
        }
    }

    close(listen_fd);
    for (int i = 0; i < MAX_CONNS; i++) {
        if (clients[i] >= 0) close(clients[i]);
    }
    printf("[echo] shut down cleanly\n");
    return EXIT_SUCCESS;
}
