#include "ratelimit.h"
#include <stdlib.h>
#include <string.h>

typedef struct rl_entry {
    uint32_t ip;
    int tokens;
    struct rl_entry *hash_next;
    struct rl_entry *lru_prev;
    struct rl_entry *lru_next;
} rl_entry_t;

struct ratelimit {
    int max_rate;
    int max_ips;
    int current_ips;

    rl_entry_t *lru_head; /* Most recently used */
    rl_entry_t *lru_tail; /* Least recently used */

    int table_size;
    rl_entry_t **table;
};

/* Simple hash for IPv4 */
static inline uint32_t hash_ip(uint32_t ip, int table_size) {
    uint32_t h = ip ^ (ip >> 16);
    h = (h ^ (h >> 8)) * 0x85ebca6b;
    h = (h ^ (h >> 13)) * 0xc2b2ae35;
    h ^= h >> 16;
    return h % table_size;
}

static void lru_remove(ratelimit_t *rl, rl_entry_t *entry) {
    if (entry->lru_prev) entry->lru_prev->lru_next = entry->lru_next;
    else rl->lru_head = entry->lru_next;

    if (entry->lru_next) entry->lru_next->lru_prev = entry->lru_prev;
    else rl->lru_tail = entry->lru_prev;
}

static void lru_prepend(ratelimit_t *rl, rl_entry_t *entry) {
    entry->lru_next = rl->lru_head;
    entry->lru_prev = NULL;

    if (rl->lru_head) rl->lru_head->lru_prev = entry;
    rl->lru_head = entry;

    if (!rl->lru_tail) rl->lru_tail = entry;
}

ratelimit_t *ratelimit_create(int max_rate, int max_ips) {
    if (max_rate <= 0 || max_ips <= 0) return NULL;

    ratelimit_t *rl = calloc(1, sizeof(ratelimit_t));
    if (!rl) return NULL;

    rl->max_rate = max_rate;
    rl->max_ips = max_ips;
    rl->table_size = max_ips * 2; /* 50% load factor */
    rl->table = calloc(rl->table_size, sizeof(rl_entry_t *));
    
    if (!rl->table) {
        free(rl);
        return NULL;
    }
    return rl;
}

void ratelimit_destroy(ratelimit_t *rl) {
    if (!rl) return;
    rl_entry_t *curr = rl->lru_head;
    while (curr) {
        rl_entry_t *next = curr->lru_next;
        free(curr);
        curr = next;
    }
    free(rl->table);
    free(rl);
}

int ratelimit_check(ratelimit_t *rl, uint32_t client_ip) {
    if (!rl) return 1; /* disabled */

    uint32_t h = hash_ip(client_ip, rl->table_size);
    rl_entry_t *entry = rl->table[h];

    while (entry) {
        if (entry->ip == client_ip) {
            /* Found */
            lru_remove(rl, entry);
            lru_prepend(rl, entry);
            
            if (entry->tokens > 0) {
                entry->tokens--;
                return 1; /* allowed */
            }
            return 0; /* denied */
        }
        entry = entry->hash_next;
    }

    /* Not found, need to create or evict */
    if (rl->current_ips >= rl->max_ips && rl->lru_tail) {
        /* Evict LRU */
        entry = rl->lru_tail;
        lru_remove(rl, entry);
        
        /* Remove from hash table */
        uint32_t old_h = hash_ip(entry->ip, rl->table_size);
        rl_entry_t *e = rl->table[old_h];
        rl_entry_t *p = NULL;
        while (e) {
            if (e == entry) {
                if (p) p->hash_next = e->hash_next;
                else rl->table[old_h] = e->hash_next;
                break;
            }
            p = e;
            e = e->hash_next;
        }
        
        /* Reuse the evicted entry struct */
        entry->ip = client_ip;
        entry->tokens = rl->max_rate - 1; /* consume 1 immediately */
        entry->hash_next = rl->table[h];
        rl->table[h] = entry;
        lru_prepend(rl, entry);
        
        return 1; /* allowed */
    }

    /* Allocate new entry */
    entry = calloc(1, sizeof(rl_entry_t));
    if (!entry) return 1; /* Fail open if OOM */
    
    entry->ip = client_ip;
    entry->tokens = rl->max_rate - 1; /* consume 1 immediately */
    
    /* Insert into hash table */
    entry->hash_next = rl->table[h];
    rl->table[h] = entry;
    
    lru_prepend(rl, entry);
    rl->current_ips++;
    
    return 1; /* allowed */
}

void ratelimit_tick(ratelimit_t *rl) {
    if (!rl) return;
    
    rl_entry_t *curr = rl->lru_head;
    while (curr) {
        curr->tokens = rl->max_rate;
        curr = curr->lru_next;
    }
}
