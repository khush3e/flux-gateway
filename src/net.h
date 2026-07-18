#ifndef NET_H
#define NET_H

#include <stddef.h>
#include <sys/types.h>

// Sets O_NONBLOCK flag on the given socket file descriptor.
int make_socket_nonblocking(int fd);

// Returns listening fd on success, -1 on failure.
int create_listener(int port);

// Initiates a non-blocking connection to host:port.
// Returns the socket fd on success or -1 on failure.
int connect_to_backend(const char *host, int port);

ssize_t safe_read(int fd, void *buf, size_t len, int *is_eof);

// If write returns EAGAIN or EWOULDBLOCK, returns 0 bytes written.
ssize_t safe_write(int fd, const void *buf, size_t len);

// Set SO_SNDTIMEO on a socket so a stalled connect() probe
// times out after timeout_sec seconds. Returns 0/-1.
int set_socket_send_timeout(int fd, int timeout_sec);

#endif // NET_H
