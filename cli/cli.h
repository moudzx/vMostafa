/* Internal interface of the vmm command. */
#ifndef CLI_H
#define CLI_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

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

int  start_vm(const struct vm_config *config, const struct restore *restore);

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
int  cluster_register(struct vm_config *config, unsigned number);
int  cluster_claim(const struct vm_config *config);
int  cluster_forget(const struct vm_config *config);

/* network.c */
int  command_network(int argc, char **argv);
bool network_is_up(unsigned number);
/* Commands for "ip" that make the bridge with all TAPs of a host. */
size_t network_batch(char *text, size_t size, const char *address,
                     unsigned long owner);
void network_dns(char *address, size_t size);

/* lab/commands.c: simulated hosts */
int  command_lab(int argc, char **argv);
int  command_fault(int argc, char **argv);
/* Run a program inside a host of the lab. "vmm" is this program. */
int  lab_run(const char *host, int argc, char **argv);

#endif
