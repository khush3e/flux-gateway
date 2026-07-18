#include "buffer.h"
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

struct ring_buffer {
    uint8_t *data;
    size_t capacity;
    size_t max_capacity;
    size_t head;
    size_t tail;
    size_t count;
};

buffer_t *buffer_create(size_t initial_capacity, size_t max_capacity) {
    if (initial_capacity == 0 || initial_capacity > max_capacity) return NULL;
    
    buffer_t *buf = malloc(sizeof(buffer_t));
    if (!buf) return NULL;
    
    buf->data = malloc(initial_capacity);
    if (!buf->data) {
        free(buf);
        return NULL;
    }
    
    buf->capacity = initial_capacity;
    buf->max_capacity = max_capacity;
    buf->head = 0;
    buf->tail = 0;
    buf->count = 0;
    
    return buf;
}

void buffer_free(buffer_t *buf) {
    if (buf) {
        free(buf->data);
        free(buf);
    }
}

size_t buffer_available_data(const buffer_t *buf) {
    return buf ? buf->count : 0;
}

size_t buffer_available_space(const buffer_t *buf) {
    return buf ? (buf->max_capacity - buf->count) : 0;
}

static bool buffer_resize(buffer_t *buf, size_t needed_space) {
    size_t target_capacity = buf->capacity;
    size_t current_free = buf->capacity - buf->count;
    
    if (current_free >= needed_space) return true;
    
    while (target_capacity - buf->count < needed_space) {
        size_t next = target_capacity * 2;
        if (next > buf->max_capacity || next < target_capacity) {
            target_capacity = buf->max_capacity;
            if (target_capacity - buf->count < needed_space) {
                /* Can't satisfy request even at max capacity, just grow to max */
                break;
            }
        } else {
            target_capacity = next;
        }
    }

    if (target_capacity <= buf->capacity) return false;

    uint8_t *new_data = malloc(target_capacity);
    if (!new_data) return false;

    /* Linearize existing data into the new contiguous buffer */
    if (buf->count > 0) {
        if (buf->head < buf->tail) {
            memcpy(new_data, buf->data + buf->head, buf->count);
        } else {
            size_t first_part = buf->capacity - buf->head;
            memcpy(new_data, buf->data + buf->head, first_part);
            memcpy(new_data + first_part, buf->data, buf->tail);
        }
    }

    free(buf->data);
    buf->data = new_data;
    buf->capacity = target_capacity;
    buf->head = 0;
    buf->tail = buf->count;
    if (buf->tail == buf->capacity) buf->tail = 0;
    
    return true;
}

size_t buffer_write(buffer_t *buf, const void *data, size_t len) {
    if (!buf || !data || len == 0) return 0;
    
    size_t space_in_current = buf->capacity - buf->count;
    if (len > space_in_current) {
        buffer_resize(buf, len);
    }

    size_t space_total = buf->max_capacity - buf->count;
    size_t to_write = (len > space_total) ? space_total : len;
    if (to_write == 0) return 0;

    const uint8_t *src = (const uint8_t *)data;
    size_t first_chunk = buf->capacity - buf->tail;
    
    if (to_write <= first_chunk) {
        memcpy(buf->data + buf->tail, src, to_write);
    } else {
        memcpy(buf->data + buf->tail, src, first_chunk);
        memcpy(buf->data, src + first_chunk, to_write - first_chunk);
    }

    buf->tail = (buf->tail + to_write) % buf->capacity;
    buf->count += to_write;
    return to_write;
}

size_t buffer_peek(const buffer_t *buf, void *data, size_t len) {
    if (!buf || !data || len == 0) return 0;

    size_t avail = buf->count;
    size_t to_read = (len > avail) ? avail : len;
    if (to_read == 0) return 0;

    uint8_t *dst = (uint8_t *)data;
    size_t first_chunk = buf->capacity - buf->head;
    
    if (to_read <= first_chunk) {
        memcpy(dst, buf->data + buf->head, to_read);
    } else {
        memcpy(dst, buf->data + buf->head, first_chunk);
        memcpy(dst + first_chunk, buf->data, to_read - first_chunk);
    }

    return to_read;
}

void buffer_consume(buffer_t *buf, size_t len) {
    if (!buf || len == 0) return;
    size_t avail = buf->count;
    size_t to_consume = (len > avail) ? avail : len;
    buf->head = (buf->head + to_consume) % buf->capacity;
    buf->count -= to_consume;
}

size_t buffer_read(buffer_t *buf, void *data, size_t len) {
    size_t read_bytes = buffer_peek(buf, data, len);
    buffer_consume(buf, read_bytes);
    return read_bytes;
}
