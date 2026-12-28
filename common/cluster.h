/*
 * Several hosts that can move VMs to each other. One service, the controller,
 * remembers which host each VM belongs to. See cli/controller.c.
 */
#ifndef CLUSTER_H
#define CLUSTER_H

#include <stdbool.h>
#include <stddef.h>

#define CLUSTER_NAME    32               /* longest name of a host or VM    */
#define CLUSTER_ADDRESS 32               /* "127.0.0.1:7700"                */
#define CLUSTER_KEY     64               /* 32 random bytes, as hexadecimal */
#define CLUSTER_REPLY   65536
#define CLUSTER_FILE    "host.json"      /* in the folder with all VMs      */

/* What this host knows about its cluster */
struct cluster {
    char      name[CLUSTER_NAME + 1];    /* of this host */
    char      controller[CLUSTER_ADDRESS];
    char      key[CLUSTER_KEY + 1];      /* without it, nobody is let in */
    char      listen[CLUSTER_ADDRESS];   /* only the IP address */
    long long most_mb;                   /* memory for VMs, 0: no limit */
};
bool cluster_load(const char *path, struct cluster *c);
bool cluster_save(const char *path, const struct cluster *c);

/* A question for the controller. Unused fields may stay 0. */
struct cluster_request {
    const char *op;
    long long   vm, migration, number, avoid;
    const char *name, *to, *address;
    const char *report;                  /* what the host has measured */
};
/*
 * Returns 1 if the controller agreed, 0 if it refused, or -1 if it did not
 * answer. After -1, nobody knows whether it did what we asked for. All its
 * operations can be asked for again, with the same result.
 */
int  cluster_ask(const struct cluster *c, const struct cluster_request *request,
                 char *reply, size_t size);

/* Connections. All waiting is limited to "ms" milliseconds. */
int  cluster_connect(const char *address, int ms);
bool cluster_send(int fd, const void *data, size_t size);
/* Read until the end of a line, and not one byte more. */
bool cluster_read_line(int fd, char *line, size_t size);
bool cluster_split(const char *address, char *ip, size_t size,
                   unsigned *port);
/* Compares without telling through its duration where the difference is. */
bool cluster_same_key(const char *a, const char *b);

#endif
