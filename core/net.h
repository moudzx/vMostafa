/* A virtual network card. See net.c. */
#ifndef NET_H
#define NET_H

#include "vm.h"

struct net;
struct virtio_device;

struct net_counters {
    uint64_t sent, sent_bytes;           /* by the guest */
    uint64_t received, received_bytes;
    uint64_t dropped;                    /* refused, or broken */
};

struct net *net_create(struct vm *vm, const char *tap, const uint8_t mac[6],
                       uint64_t address, unsigned irq);
void net_destroy(struct net *net);
struct virtio_device *net_device(struct net *net);
void net_count(struct net *net, struct net_counters *counters);

#endif
