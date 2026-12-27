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
/* During a migration, the cable moves from one process to the other. */
void net_unplug(struct net *net);
int  net_plug(struct net *net);
bool net_is_plugged(const struct net *net);  /* false: created without one */
bool net_has_cable(const struct net *net);   /* right now */
void net_wait_for_link(struct net *net);     /* until packets can pass */
void net_announce(struct net *net);
void net_count(struct net *net, struct net_counters *counters);

#endif
