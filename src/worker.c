#include "worker.h"
#include "log.h"
#include <stdlib.h>
#include <sys/types.h>

worker_t *worker_spawn(int worker_id, gateway_config *cfg, int *listen_fds) {
    worker_t *w = malloc(sizeof(worker_t));
    if (!w) return NULL;

    if (pipe(w->status_pipe) < 0) {
        free(w);
        return NULL;
    }

    pid_t pid = fork();
    if (pid < 0) {
        log_error("Failed to fork worker %d", worker_id);
        close(w->status_pipe[0]);
        close(w->status_pipe[1]);
        free(w);
        return NULL;
    }

    if (pid == 0) {
        /* Child process */
        close(w->status_pipe[0]); /* close read end */
        /* Change process title if possible, though POSIX doesn't have a standard way. */
        worker_run(worker_id, cfg, listen_fds);
        /* worker_run should never return normally, but just in case */
        exit(0);
    }

    /* Parent process */
    close(w->status_pipe[1]); /* close write end */
    w->pid = pid;
    return w;
}
