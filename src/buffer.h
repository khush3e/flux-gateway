/*
 * buffer.h — Generic dynamic ring buffer
 */
#ifndef BUFFER_H
#define BUFFER_H

#include <stddef.h>
#include <stdbool.h>

typedef struct ring_buffer buffer_t;

/* Create a ring buffer with an initial capacity.
 * It can grow automatically up to max_capacity. */
buffer_t *buffer_create(size_t initial_capacity, size_t max_capacity);

/* Free the buffer and its underlying memory. */
void buffer_free(buffer_t *buf);

/* Write data into the buffer. 
 * Returns the number of bytes actually written (may be less than len if max_capacity is reached). */
size_t buffer_write(buffer_t *buf, const void *data, size_t len);

/* Read data out of the buffer, consuming it.
 * Returns the number of bytes actually read. */
size_t buffer_read(buffer_t *buf, void *data, size_t len);

/* Peek at the data without consuming it. */
size_t buffer_peek(const buffer_t *buf, void *data, size_t len);

/* Consume (discard) data from the front of the buffer. */
void buffer_consume(buffer_t *buf, size_t len);

/* Get the number of bytes currently stored in the buffer. */
size_t buffer_available_data(const buffer_t *buf);

/* Get the number of bytes that can be written before hitting max_capacity. */
size_t buffer_available_space(const buffer_t *buf);

#endif /* BUFFER_H */
