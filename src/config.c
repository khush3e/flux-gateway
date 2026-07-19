#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>

static char *trim_whitespace(char *str) {
    while (isspace((unsigned char)*str)) str++;
    if (*str == '\0') return str;
    char *end = str + strlen(str) - 1;
    while (end > str && isspace((unsigned char)*end)) end--;
    end[1] = '\0';
    return str;
}

static int parse_addr(const char *s, char *host, int *port) {
    char *colon = strchr(s, ':');
    if (!colon) {
        /* If no colon, default host to 0.0.0.0 and parse entire string as port */
        strncpy(host, "0.0.0.0", 255);
        host[255] = '\0';
        *port = atoi(s);
        return (*port > 0 && *port <= 65535) ? 0 : -1;
    }
    size_t host_len = colon - s;
    if (host_len >= 256) host_len = 255;
    strncpy(host, s, host_len);
    host[host_len] = '\0';
    *port = atoi(colon + 1);
    return (*port > 0 && *port <= 65535) ? 0 : -1;
}

static void apply_key(service_config *svc, const char *key, const char *val) {
    if (strcmp(key, "listen") == 0) {
        parse_addr(val, svc->listen_host, &svc->listen_port);
    } else if (strcmp(key, "backend") == 0) {
        /* Append to backends[] array — supports 1 now, N in Phase 4 */
        svc->backends = realloc(svc->backends, (svc->backend_count + 1) * sizeof(backend*));
        if (!svc->backends) return;
        backend *b = calloc(1, sizeof(*b));
        svc->backends[svc->backend_count++] = b;
        b->healthy  = true;
        b->weight   = 1;
        b->probe_fd = -1;
        parse_addr(val, b->host, &b->port);
    } else if (strcmp(key, "weight") == 0) {
        if (svc->backend_count > 0) {
            svc->backends[svc->backend_count - 1]->weight = atoi(val);
        }
    } else if (strcmp(key, "strategy") == 0) {
        /* Stored but ignored by lb.c until Phase 4 */
        if (strcmp(val, "least_conn") == 0)       svc->strategy = LB_LEAST_CONN;
        else if (strcmp(val, "weighted_rr") == 0) svc->strategy = LB_WEIGHTED_RR;
        else                                      svc->strategy = LB_ROUND_ROBIN;
    } else if (strcmp(key, "health_interval") == 0) {
        svc->health_interval = atoi(val);
    } else if (strcmp(key, "health_timeout") == 0) {
        svc->health_timeout = atoi(val);
    } else if (strcmp(key, "unhealthy_threshold") == 0) {
        svc->unhealthy_threshold = atoi(val);
    } else if (strcmp(key, "healthy_threshold") == 0) {
        svc->healthy_threshold = atoi(val);
    } else if (strcmp(key, "max_conn_rate") == 0) {
        svc->max_conn_rate = atoi(val);
    } else {
        /* Unknown key — silently skip. Never error on unknown fields. */
    }
}

static void apply_global_key(gateway_config *cfg, const char *key, const char *val) {
    if (strcmp(key, "admin_port") == 0) {
        cfg->admin_port = atoi(val);
    } else if (strcmp(key, "max_connections") == 0) {
        cfg->max_connections = atoi(val);
    } else if (strcmp(key, "drain_timeout") == 0) {
        cfg->drain_timeout = atoi(val);
    } else if (strcmp(key, "idle_timeout") == 0) {
        cfg->idle_timeout = atoi(val);
    } else if (strcmp(key, "connect_timeout") == 0) {
        cfg->connect_timeout = atoi(val);
    } else if (strcmp(key, "max_conn_rate_ips") == 0) {
        cfg->max_conn_rate_ips = atoi(val);
    } else if (strcmp(key, "buffer_initial_size") == 0) {
        cfg->buffer_initial_size = atoi(val);
    } else if (strcmp(key, "buffer_max_size") == 0) {
        cfg->buffer_max_size = atoi(val);
    } else if (strcmp(key, "workers") == 0) {
        cfg->workers = atoi(val);
    }
    /* Silently skip unknown global keys */
}

gateway_config *config_load(const char *path) {
    FILE *fp = fopen(path, "r");
    if (!fp) {
        fprintf(stderr, "[ERROR] Failed to open config file: %s\n", path);
        return NULL;
    }

    gateway_config *cfg = calloc(1, sizeof(gateway_config));
    if (!cfg) {
        fclose(fp);
        return NULL;
    }

    cfg->connect_timeout = 3;
    cfg->max_conn_rate_ips = 1024;
    cfg->buffer_initial_size = 4096;
    cfg->buffer_max_size = 65536;

    service_config *current_svc = NULL;
    char line[1024];

    while (fgets(line, sizeof(line), fp)) {
        /* Strip comments starting with '#' or ';' */
        char *comment = strpbrk(line, "#;");
        if (comment) *comment = '\0';

        char *trimmed = trim_whitespace(line);
        if (*trimmed == '\0') continue;

        /* Section header */
        if (trimmed[0] == '[' && trimmed[strlen(trimmed) - 1] == ']') {
            trimmed[strlen(trimmed) - 1] = '\0';
            char *section = trimmed + 1;

            if (strncmp(section, "service:", 8) == 0) {
                cfg->services = realloc(cfg->services, (cfg->service_count + 1) * sizeof(service_config));
                if (!cfg->services) {
                    fclose(fp);
                    config_free(cfg);
                    return NULL;
                }
                current_svc = &cfg->services[cfg->service_count++];
                memset(current_svc, 0, sizeof(*current_svc));

                const char *svc_name = section + 8;
                strncpy(current_svc->name, svc_name, sizeof(current_svc->name) - 1);
                current_svc->name[sizeof(current_svc->name) - 1] = '\0';

                /* Default Phase 4 & Phase 5 values */
                current_svc->strategy            = LB_ROUND_ROBIN;
                current_svc->health_interval     = 5;
                current_svc->health_timeout      = 2;
                current_svc->unhealthy_threshold = 3;
                current_svc->healthy_threshold   = 2;
                memset(&current_svc->last_health_tick, 0, sizeof(current_svc->last_health_tick));
            } else if (strcmp(section, "admin") == 0) {
                current_svc = NULL; /* Switch to global/admin context */
            } else {
                current_svc = NULL; /* Unknown section — skipped */
            }
            continue;
        }

        /* Key-Value pair */
        char *equals = strchr(trimmed, '=');
        if (!equals) continue; /* Ignore lines without '=' */

        *equals = '\0';
        char *key = trim_whitespace(trimmed);
        char *val = trim_whitespace(equals + 1);

        if (current_svc) {
            apply_key(current_svc, key, val);
        } else {
            apply_global_key(cfg, key, val);
        }
    }

    fclose(fp);

    /* Validation */
    if (cfg->service_count == 0) {
        fprintf(stderr, "[ERROR] Config validation failed: No [service:...] sections found in %s\n", path);
        config_free(cfg);
        return NULL;
    }

    for (int i = 0; i < cfg->service_count; i++) {
        service_config *svc = &cfg->services[i];
        if (svc->listen_port <= 0 || svc->listen_port > 65535) {
            fprintf(stderr, "[ERROR] Config validation failed: Service '%s' has missing or invalid listen port\n", svc->name);
            config_free(cfg);
            return NULL;
        }
        if (svc->backend_count == 0) {
            fprintf(stderr, "[ERROR] Config validation failed: Service '%s' has no valid backend defined\n", svc->name);
            config_free(cfg);
            return NULL;
        }
        /* Check for duplicate listen ports across services */
        for (int j = 0; j < i; j++) {
            if (cfg->services[j].listen_port == svc->listen_port) {
                fprintf(stderr, "[ERROR] Config validation failed: Duplicate listen port %d for services '%s' and '%s'\n",
                        svc->listen_port, cfg->services[j].name, svc->name);
                config_free(cfg);
                return NULL;
            }
        }
    }

    return cfg;
}

void config_free(gateway_config *cfg) {
    if (!cfg) return;
    for (int i = 0; i < cfg->service_count; i++) {
        if (cfg->services[i].backends) {
            for (int j = 0; j < cfg->services[i].backend_count; j++) {
                backend *b = cfg->services[i].backends[j];
                if (b) {
                    if (b->ref_count > 0) {
                        b->zombie = true;
                    } else {
                        free(b);
                    }
                }
            }
            free(cfg->services[i].backends);
        }
    }
    if (cfg->services) {
        free(cfg->services);
    }
    free(cfg);
}
