/*
 * The fault lab: several simulated hosts on one computer, which can be made
 * sick on purpose. See service.c.
 */
#ifndef LAB_H
#define LAB_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define LAB_RUN      "/run/vmm-lab"
#define LAB_SOCKET   LAB_RUN "/socket"
#define LAB_LOCK     LAB_RUN "/lock"
#define LAB_MOST     8                       /* hosts */
#define LAB_MESSAGE  32768                   /* most bytes of a request */
#define LAB_WORDS    256

enum lab_fault {
    DISK_DELAY, DISK_STALL, PACKET_LOSS, NET_DELAY, CPU_LIMIT, MEMORY_LIMIT,
    LAB_FAULTS
};
struct lab_fault_type {
    const char *name, *unit, *help;
    double      level[3];                    /* mild, medium, severe */
    double      least, most;
};
extern const struct lab_fault_type lab_faults[LAB_FAULTS];

struct lab_options {
    unsigned  hosts, cpus;                   /* processors for each host */
    unsigned  memory_mb;                     /* for each host */
    uid_t     uid;                           /* who may use it */
    gid_t     gid;
    char      user[64], home[PATH_MAX];      /* of that person */
    char      folder[PATH_MAX];              /* everything that is kept */
    char      program[PATH_MAX];             /* vmm */
};
/* Runs until somebody stops the lab. */
int  lab_service(const struct lab_options *options);
/* Remove everything that an old lab may have left. */
bool lab_clean(void);

#endif
