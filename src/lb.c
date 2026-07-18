/* src/lb.c — Phase 2 stub. Phase 4 replaces body only. */
#include "config.h"
#include "lb.h"

#include <stddef.h>

backend *lb_select_backend(service_config *svc) {
    /* Phase 2: always pick first healthy backend */
    for (int i = 0; i < svc->backend_count; i++) {
        if (svc->backends[i].healthy)
            return &svc->backends[i];
    }
    return NULL; /* all backends down — caller closes client */
}
