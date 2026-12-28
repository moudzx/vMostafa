/* Live migration: moving a running VM to another host. See migrate.c. */
#ifndef MIGRATE_H
#define MIGRATE_H

#include "cluster.h"
#include "state.h"
#include "stream.h"
#include "vm.h"

struct migrate_request {
    char      cluster[4096];             /* file with the settings of the host */
    char      to[CLUSTER_NAME + 1];
    long long vm;                        /* its number at the controller */
    long long pause_ms;                  /* go when the pause will be shorter */
    long long most_ms;                   /* or, if it does not get shorter, when
                                          * it is not longer than this */
    long long speed_mb;                  /* per second, 0: no limit */
};

/* These change while it runs. Everything is atomic. */
struct migrate_progress {
    uint64_t rounds, sent_bytes, left_bytes, slowed_by, paused_us;
};
extern struct migrate_progress migrate_progress;

/* The VM leaves. "config" is the text of config.json. Returns NULL if it runs
 * on the other host now. Otherwise the reason, and it goes on here. */
const char *migrate_out(struct vm *vm, const struct migrate_request *request,
                        const char *config);
void migrate_cancel(void);

/* The VM arrives over the connection "fd". Call these in this order. */
struct incoming {
    struct stream       stream;
    struct cluster      cluster;
    struct stream_hello hello;
    struct state_loader loader;
    uint32_t            parts;
    bool                paused;
};
int  migrate_in_open(struct incoming *in, int fd, const char *cluster);
int  migrate_in_load(struct incoming *in, struct vm *vm);
/* Everything else is ready. Ask for the VM, and let its devices go. */
int  migrate_in_commit(struct incoming *in, struct vm *vm);
void migrate_in_close(struct incoming *in, bool failed);

#endif
