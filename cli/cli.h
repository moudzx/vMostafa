/* Internal interface of the vmostafa command. */
#ifndef CLI_H
#define CLI_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

struct cluster;

/* Exit codes. Scripts depend on them, so they never change. */
#define EXIT_OK        0
#define EXIT_FAILED    1
#define EXIT_USAGE     2
#define EXIT_NOT_FOUND 3
#define EXIT_REFUSED   4                 /* it would not be safe */

#define NAME_MAX_LENGTH 32
#define MOST_DISKS      4
#define MOST_VMS        32               /* as many as there are addresses */

/* The host's side of the network: 10.77.0.1 is the host, VM n has 10 + n. */
#define NET_BRIDGE     "vmm0"
#define NET_TAP        "vmm-tap"
#define NET_PREFIX     "10.77.0."
#define NET_FIRST      10
/* Each VM has two TAPs, n and n + MOST_VMS, and uses one of them. When it
 * moves between two hosts on one computer, the new copy takes the other one.
 * So nobody has to wait until Linux notices that a cable was moved. */
#define MOST_TAPS      (2 * MOST_VMS)

/* What the user asked for. It is saved, so the VM can be started again. */
struct vm_config {
    char     name[NAME_MAX_LENGTH + 1];
    unsigned number;                     /* 1 to MOST_VMS: its TAP device */
    unsigned identity;                   /* decides the address. Another one
                                          * only for a restored copy. */
    char     kernel[PATH_MAX], initrd[PATH_MAX];       /* "" if there is none */
    char     disk[MOST_DISKS][PATH_MAX];
    bool     disk_read_only[MOST_DISKS];
    unsigned disk_count;
    bool     boot_disk;                  /* Linux starts from the first disk */
    char     memory[16];
    unsigned cpu;
    bool     network;
    char     command[1024];              /* for the guest */
    long long vm_id;                     /* at the controller, 0: unknown */
};

/* How a VM is continued instead of started */
struct restore {
    const char *file;                    /* from a snapshot, or ...         */
    int         incoming_fd;             /* ... from another host           */
    bool        has_net;                 /* the VM has a network card       */
    bool        plugged;                 /* connect it                      */
};

/* store.c: the folder of each VM */
int  fail(int code, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
bool store_name_is_valid(const char *name);
int  store_open(void);                   /* call this first */
int  store_make_folders(char *path);
int  store_lock(void);                   /* nobody else creates or deletes */
void store_folder(const char *name, char path[PATH_MAX]);
void store_file(const char *name, const char *file, char path[PATH_MAX]);
bool store_exists(const char *name);
int  store_save(const struct vm_config *config);
int  store_load(const char *name, struct vm_config *config);
bool store_parse(const char *text, struct vm_config *config);
#define STORE_ARRIVING "arriving"        /* an empty file: not ours yet */
int  store_remove(const char *name);
bool store_is_running(const char *name);
char *store_read(const char *name, const char *file);     /* NULL if missing */
unsigned store_list(char names[][NAME_MAX_LENGTH + 1], unsigned most);

/* client.c: talk to a running VM */
int  client_connect(const char *name);
int  client_command(int fd, const char *command, char *reply, size_t size);
int  client_ask(const char *name, const char *command, char *reply,
                size_t size);
int  client_console(const char *name);
int  client_send(const char *name, const char *command, char *reply,
                 size_t size);            /* a complete line, no time limit */
int  client_snapshot(const char *name, const char *file, bool stop,
                     char *reply, size_t size);

/* commands.c */
int  command_run(int argc, char **argv);
int  command_start(int argc, char **argv);
int  command_list(int argc, char **argv);
int  command_show(int argc, char **argv);
int  command_pause(int argc, char **argv);
int  command_resume(int argc, char **argv);
int  command_stop(int argc, char **argv);
int  command_delete(int argc, char **argv);
int  command_console(int argc, char **argv);
int  command_snapshot(int argc, char **argv);
int  command_restore(int argc, char **argv);
int  command_log(int argc, char **argv);
int  command_limit(int argc, char **argv);

int  start_vm(const struct vm_config *config, const struct restore *restore);
void own_folder(char path[PATH_MAX]);    /* where this program is */
/* A new, empty image with a file system. "size" is a text such as 512M. */
int  make_disk(const char *path, const char *size);

/* daemon.c: services in the background */
int  daemon_lock(const char *path);
int  daemon_pid(const char *path);
int  daemon_stop(const char *path);
int  daemon_start(const char *log);
extern const char *daemon_greeting;      /* printed when it is ready */
void daemon_ready(void);
void daemon_forget(void);                /* another process will report */
void service_say(const char *format, ...)
    __attribute__((format(printf, 1, 2)));

/* controller.c and host.c: several hosts */
int  command_controller(int argc, char **argv);
int  command_host(int argc, char **argv);
int  command_hosts(int argc, char **argv);
int  command_migrate(int argc, char **argv);
int  controller_folder(char path[PATH_MAX]);
/* Returns a socket, and the address it really has. -1 after an error. */
int  service_listen(const char *address, char *actual, size_t size);
/* Every VM of a host in a cluster is known to the controller. All of these
 * do nothing and return 0 if this host has no cluster. */
/* The cluster of this host, or NULL. */
const struct cluster *cluster_own(void);
int  cluster_refused(int answer, const char *reply);
int  cluster_register(struct vm_config *config, unsigned number);
int  cluster_claim(const struct vm_config *config);
int  cluster_forget(const struct vm_config *config);

/* measure.c: what this host and its VMs do, ten times per second. Runs in a
 * process of its own. Returns its number, or -1. */
int  measure_start(const struct cluster *self, const char *address);

/* automation.c: verdicts and moves, inside the controller */
/* "decide" writes a line into the journal, and then applies it. */
bool find_supplied(const char *file, char result[PATH_MAX]);
int  automation_open(const char *folder,
                     void (*decide)(const char *format, ...));
/* A line of the controller's journal, or false if it is not one of ours. */
bool automation_apply(const char *line);
/* Write what is still true into a new journal. */
bool automation_rewrite(bool (*write)(int fd, const char *line), int fd);
void automation_tick(void);
void automation_host(const char *host, bool online);
/* Adds an order to the answer, if there is one. */
void automation_report(FILE *f, bool *first, const char *host,
                       const char *report);
bool automation_refuses(const char *host);   /* it gets no VMs */
const char *automation_health(const char *host);
void automation_event(const char *type, const char *host, const char *vm,
                      const char *format, ...)
    __attribute__((format(printf, 4, 5)));
/* These answer a person. They return why it is not possible, or NULL. */
const char *automation_mode(FILE *f, const char *mode);
const char *automation_clear(FILE *f, const char *host);
const char *automation_why(FILE *f, const char *host);
void automation_events(FILE *f, long long after);

/* events.c: commands for people */
int  command_mode(int argc, char **argv);
int  command_watch(int argc, char **argv);
int  command_why(int argc, char **argv);
int  command_clear(int argc, char **argv);

/* dashboard.c: the same for a browser */
int  command_dashboard(int argc, char **argv);

/* network.c */
int  command_network(int argc, char **argv);
bool network_is_up(unsigned number);
int  network_from_window(bool up);       /* asks for the password */
/* Commands for "ip" that make the bridge with all TAPs of a host. */
size_t network_batch(char *text, size_t size, const char *address,
                     unsigned long owner);
void network_dns(char *address, size_t size);

/* lab/commands.c: simulated hosts */
int  command_lab(int argc, char **argv);
int  command_fault(int argc, char **argv);
/* Run a program inside a host of the lab. "vmostafa" is this program. */
int  lab_run(const char *host, int argc, char **argv);
bool lab_is_running(void);
/* Where hosts of the lab see a disk, and the file that is behind it if it was
 * made with --size. */
int  lab_disk_path(const char *name, char path[PATH_MAX], char file[PATH_MAX]);
/* Without a cluster of our own, commands about hosts mean those of the lab. */
int  command_in_lab(int argc, char **argv);

#endif
