#ifndef WORKER_H
#define WORKER_H

#include "config.h"
#include <unistd.h>

typedef struct {
    pid_t pid;
    int   status_pipe[2]; /* worker writes heartbeat/status, coordinator reads (for future expansion) */
} worker_t;

/**
 * Spawns a new worker process.
 * The child process will never return from this function; it enters worker_run().
 * The parent returns a worker_t representing the child.
 */
worker_t *worker_spawn(int worker_id, gateway_config *cfg, int *listen_fds);

/**
 * The main event loop for a worker process.
 */
void worker_run(int id, gateway_config *cfg, int *listen_fds);

#endif /* WORKER_H */
