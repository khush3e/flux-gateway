/*
 * echo_server.c — Standalone TCP echo server for backend testing.
 *
 * Usage:  ./bin/echo_server <port>
 *
 * Accepts one connection at a time in a simple loop.
 * Reads bytes from the client and writes them straight back.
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

#define BUF_SIZE 4096

static volatile int g_running = 1;

static void handle_signal(int sig) {
    (void)sig;
    g_running = 0;
}

/* Read from client, write every byte back until disconnect or error. */
static void echo_loop(int client_fd) {
    char buf[BUF_SIZE];

    while (g_running) {
        ssize_t n = read(client_fd, buf, sizeof(buf));
        if (n < 0) {
            if (errno == EINTR)                       continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) continue;
            perror("read");
            break;
        }
        if (n == 0) {
            printf("[echo] client disconnected\n");
            break;
        }

        /* Write all received bytes back (guard against partial writes). */
        ssize_t total = 0;
        while (total < n) {
            ssize_t w = write(client_fd, buf + total, (size_t)(n - total));
            if (w < 0) {
                if (errno == EINTR) continue;
                perror("write");
                return;
            }
            total += w;
        }
    }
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

    /* Register graceful-shutdown signals. */
    signal(SIGINT,  handle_signal);
    signal(SIGTERM, handle_signal);

    /* create_listener() already sets O_NONBLOCK on the fd. */
    int listen_fd = create_listener(port);
    if (listen_fd < 0) return EXIT_FAILURE;

    printf("[echo] listening on port %d\n", port);
    fflush(stdout);

    while (g_running) {
        int client_fd = accept(listen_fd, NULL, NULL);
        if (client_fd < 0) {
            if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
                continue;          /* non-blocking listener: retry */
            perror("accept");
            break;
        }

        printf("[echo] accepted connection fd=%d\n", client_fd);
        fflush(stdout);
        echo_loop(client_fd);
        close(client_fd);
    }

    close(listen_fd);
    printf("[echo] shut down cleanly\n");
    return EXIT_SUCCESS;
}
