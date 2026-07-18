#ifndef RATELIMIT_H
#define RATELIMIT_H

#include <stdint.h>
#include <time.h>

typedef struct ratelimit ratelimit_t;

/* Create a rate limiter.
 *   max_rate  — maximum new connections per second per IP.
 *   max_ips   — max number of unique IPs to track simultaneously.
 *               LRU eviction when full. */
ratelimit_t *ratelimit_create(int max_rate, int max_ips);
void         ratelimit_destroy(ratelimit_t *rl);

/* Returns 1 if the connection is ALLOWED, 0 if DENIED.
 * Uses a token bucket: each IP gets max_rate tokens per second.
 * Each new connection consumes 1 token. Tokens refill over time. */
int ratelimit_check(ratelimit_t *rl, uint32_t client_ip);

/* Called once per second from the main loop to refill tokens */
void ratelimit_tick(ratelimit_t *rl);

#endif // RATELIMIT_H
