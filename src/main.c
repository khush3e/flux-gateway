/*
 * main.c — Layer 4 TCP Traffic Gateway Entry Point.
 *
 * Usage: ./bin/gateway --port <local_port> --backend <backend_host>:<backend_port>
 * Example: ./bin/gateway --port 8080 --backend 127.0.0.1:9000
 */

#include "event_loop.h"
#include "connection.h"
#include "net.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>

static volatile int g_running = 1;

static void print_usage(const char *prog) {
    fprintf(stderr, "Usage: %s --port <port> --backend <host>:<port>\n", prog);
    fprintf(stderr, "Example: %s --port 8080 --backend 127.0.0.1:9000\n", prog);
}

int main(int argc, char *argv[]) {
    int local_port = 0;
    char backend_host[256] = {0};
    int backend_port = 0;

    /* Parse CLI arguments (--port and --backend) */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc) {
            local_port = atoi(argv[++i]);
        } else if (strcmp(argv[i], "--backend") == 0 && i + 1 < argc) {
            const char *arg = argv[++i];
            const char *colon = strchr(arg, ':');
            if (!colon) {
                fprintf(stderr, "Invalid --backend format. Expected <host>:<port>\n");
                return EXIT_FAILURE;
            }
            size_t host_len = (size_t)(colon - arg);
            if (host_len >= sizeof(backend_host)) host_len = sizeof(backend_host) - 1;
            strncpy(backend_host, arg, host_len);
            backend_host[host_len] = '\0';
            backend_port = atoi(colon + 1);
        } else {
            print_usage(argv[0]);
            return EXIT_FAILURE;
        }
    }

    if (local_port <= 0 || local_port > 65535 || backend_port <= 0 || backend_port > 65535 || backend_host[0] == '\0') {
        print_usage(argv[0]);
        return EXIT_FAILURE;
    }

    /* Setup non-blocking signal handlers for graceful shutdown */
    event_loop_setup_signals(&g_running);

    /* Create non-blocking listener socket */
    int listen_fd = create_listener(local_port);
    if (listen_fd < 0) {
        fprintf(stderr, "[gateway] Failed to create listener on port %d\n", local_port);
        return EXIT_FAILURE;
    }

    /* Initialize cross-platform event loop (capacity for up to 1024 descriptors) */
    event_loop_t *loop = event_loop_create(1024);
    if (!loop) {
        close(listen_fd);
        return EXIT_FAILURE;
    }

    /* Register listening socket to accept new connections */
    if (event_loop_add(loop, listen_fd, EV_READ, NULL) < 0) {
        fprintf(stderr, "[gateway] Failed to register listening socket\n");
        event_loop_destroy(loop);
        close(listen_fd);
        return EXIT_FAILURE;
    }

    printf("[gateway] Traffic Gateway started on 0.0.0.0:%d -> forwarding to %s:%d\n",
           local_port, backend_host, backend_port);
    fflush(stdout);

    /* Main Event Loop Orchestration */
    while (g_running) {
        int n = event_loop_wait(loop, 500); /* 500ms timeout to check g_running flag periodically */
        if (n < 0) {
            if (errno == EINTR) continue;
            perror("[gateway] event_loop_wait error");
            break;
        }

        for (int i = 0; i < n; i++) {
            int fd = event_loop_fd(loop, i);
            uint32_t events = event_loop_events(loop, i);
            void *udata = event_loop_udata(loop, i);

            if (fd == listen_fd && (events & EV_READ)) {
                /* Accept incoming client connection */
                while (1) {
                    struct sockaddr_in client_addr;
                    socklen_t addr_len = sizeof(client_addr);
                    int client_fd = accept(listen_fd, (struct sockaddr *)&client_addr, &addr_len);
                    if (client_fd < 0) {
                        if (errno == EINTR) continue;
                        if (errno == EAGAIN || errno == EWOULDBLOCK) break;
                        perror("[gateway] accept error");
                        break;
                    }

                    if (make_socket_nonblocking(client_fd) < 0) {
                        close(client_fd);
                        continue;
                    }

                    /* Initiate non-blocking connection to backend */
                    int backend_fd = connect_to_backend(backend_host, backend_port);
                    if (backend_fd < 0) {
                        fprintf(stderr, "[gateway] Failed to initiate connection to backend %s:%d\n",
                                backend_host, backend_port);
                        close(client_fd);
                        continue;
                    }

                    int is_connecting = (errno == EINPROGRESS) ? 1 : 0;
                    connection_pair_t *pair = connection_create(loop, client_fd, backend_fd, is_connecting);
                    if (!pair) {
                        fprintf(stderr, "[gateway] Failed to allocate connection pair\n");
                        close(client_fd);
                        close(backend_fd);
                        continue;
                    }

                    char ip_str[INET_ADDRSTRLEN];
                    inet_ntop(AF_INET, &client_addr.sin_addr, ip_str, sizeof(ip_str));
                    printf("[gateway] New connection accepted from %s:%d (client_fd=%d <-> backend_fd=%d)\n",
                           ip_str, ntohs(client_addr.sin_port), client_fd, backend_fd);
                    fflush(stdout);
                }
            } else if (udata != NULL) {
                /* Dispatch event to the active connection pair */
                connection_on_event((connection_pair_t *)udata, fd, events);
            }
        }
    }

    printf("[gateway] Shutting down cleanly...\n");
    event_loop_del(loop, listen_fd);
    close(listen_fd);
    event_loop_destroy(loop);
    printf("[gateway] Goodbye!\n");
    return EXIT_SUCCESS;
}
