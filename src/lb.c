/* src/lb.c — Phase 4: Load Balancing Algorithms */
#include "config.h"
#include "lb.h"
#include <stddef.h>

backend *lb_select_backend(service_config *svc) {
    if (svc->backend_count == 0) return NULL;

    int selected_idx = -1;

    if (svc->strategy == LB_LEAST_CONN) {
        int min_conns = -1;
        for (int i = 0; i < svc->backend_count; i++) {
            if (!svc->backends[i]->healthy) continue;
            
            if (min_conns == -1 || svc->backends[i]->active_connections < min_conns) {
                min_conns = svc->backends[i]->active_connections;
                selected_idx = i;
            }
        }
    } else if (svc->strategy == LB_WEIGHTED_RR) {
        /* Basic Weighted Round Robin */
        int total_weight = 0;
        for (int i = 0; i < svc->backend_count; i++) {
            if (svc->backends[i]->healthy) {
                total_weight += svc->backends[i]->weight;
            }
        }
        
        if (total_weight > 0) {
            int ticket = svc->lb_index % total_weight;
            svc->lb_index = (svc->lb_index + 1) % total_weight;
            
            int running_sum = 0;
            for (int i = 0; i < svc->backend_count; i++) {
                if (svc->backends[i]->healthy) {
                    running_sum += svc->backends[i]->weight;
                    if (ticket < running_sum) {
                        selected_idx = i;
                        break;
                    }
                }
            }
        }
    } else {
        /* Default: Round Robin */
        for (int i = 0; i < svc->backend_count; i++) {
            int idx = (svc->lb_index + i) % svc->backend_count;
            if (svc->backends[idx]->healthy) {
                selected_idx = idx;
                svc->lb_index = (idx + 1) % svc->backend_count;
                break;
            }
        }
    }

    if (selected_idx != -1) {
        return svc->backends[selected_idx];
    }
    
    return NULL; /* all backends down */
}
