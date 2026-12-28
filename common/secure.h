/*
 * Encrypted connections between hosts: TLS 1.3 from OpenSSL.
 *
 * There are no certificates. Both sides know the key of the cluster, and each
 * proves it to the other without sending it. Whoever does not know the key
 * gets no connection, and cannot pretend to be the controller either. Every
 * connection has fresh keys, so old recordings stay secret even if the key is
 * stolen later.
 */
#ifndef SECURE_H
#define SECURE_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

struct secure;

/* "key" is the text in the key file. The socket stays yours to close.
 * NULL: not enough memory, or this is not a key. */
struct secure *secure_new(int fd, const char *key, bool server);
void secure_free(struct secure *s);

/* 1: ready. 0: try again when there is more to read. -1: a stranger.
 * With a socket that waits, 0 means that the other side was too slow. */
int  secure_handshake(struct secure *s);
/* Bytes, 0 at the end, -1 after an error, -2: nothing there yet. */
ssize_t secure_read(struct secure *s, void *data, size_t size);
bool secure_write(struct secure *s, const void *data, size_t size);
bool secure_read_line(struct secure *s, char *line, size_t size);

/*
 * For programs that need a normal socket, such as a VM that moves. Returns one
 * end of a pair. A thread or a process of its own carries everything between
 * it and the encrypted connection, and ends with it. After that, "s" and its
 * socket belong to it. Returns -1 after an error.
 */
int  secure_socket(struct secure *s, bool process);

#endif
