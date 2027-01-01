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
    unsigned  controller;                    /* the host where it runs, or 0:
                                              * outside, where no fault is */
    uid_t     uid;                           /* who may use it */
    gid_t     gid;
    char      user[64], home[PATH_MAX];      /* of that person */
    char      folder[PATH_MAX];              /* everything that is kept */
    char      program[PATH_MAX];             /* vmostafa */
};
/* Runs until somebody stops the lab. */
int  lab_service(const struct lab_options *options);
/* Remove everything that an old lab may have left. */
bool lab_clean(void);
bool lab_has_cores(unsigned count, unsigned cpus);

/* What this computer has */
struct lab_computer {
    unsigned cpus, memory_mb, free_mb, swap_mb;
};
void lab_look(struct lab_computer *c);

/*
 * A complete lab, with VMs that have something to do and hosts that will be
 * sick: for "vmostafa lab setup" and for the window. See setup.c.
 */
enum lab_work { WORK_MIXED, WORK_DISK, WORK_CPU, WORK_MEMORY, WORK_NOTHING,
                /* Real apps, in a Debian. WORK_APPS: each VM another one */
                WORK_WEB, WORK_DATABASE, WORK_CACHE, WORK_WEB_DATABASE,
                WORK_APPS, LAB_WORKS };
struct lab_setup {
    unsigned hosts, cpus, memory_mb, controller;
    unsigned vms[LAB_MOST], vm_counts;       /* one number is for all hosts */
    enum lab_work work;
    double   sick[LAB_MOST][LAB_FAULTS];     /* the strength, 0: healthy */
    unsigned after, seconds;                 /* 0: until somebody heals it */
    unsigned mode;                           /* off, advise, auto */
};
/* What somebody should know before the start */
struct lab_advice {
    char     field[16];                      /* which option is wrong */
    char     error[300];                     /* "" : it is possible */
    char     summary[300];
    char     note[10][300];
    unsigned notes;
};
/* The names of all options, for a terminal and for the page */
extern const char *const lab_setup_options[];
void lab_setup_start(struct lab_setup *s);   /* the defaults */
/* Returns false, and why in "a", if this value can never be right. */
bool lab_setup_set(struct lab_setup *s, const char *option, const char *value,
                   struct lab_advice *a);
/* Do they fit together, and into this computer? */
bool lab_setup_check(const struct lab_setup *s, struct lab_advice *a);
int  lab_setup(int argc, char **argv);
int  lab_remove_demo(void);                  /* its VMs, and their work */
int  lab_forget(const char *host, const char *name);
bool lab_has_vm(const char *host, const char *name);
/* Why so many bytes do not fit into the folder of the lab, or NULL. "what" is
 * the start of that sentence, such as "the copy needs". */
const char *lab_space_error(const char *what, unsigned long long bytes);

/* copy.c: disk images for the lab */
/* Open an image that no VM uses, to read it. Returns -1, and why. */
int  lab_open_image(const char *path, const char **why);
/* SIGTERM stops it. A copy that is not complete leaves nothing behind. */
int  lab_copy_image(const char *from, const char *to);

int  lab_owner(struct lab_options *lab);     /* whose lab it is, and where */
/* If this is root: from now on, be the owner. */
int  lab_be_owner(void);

#endif
