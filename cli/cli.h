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
};

/* store.c: the folder of each VM */
int  fail(int code, const char *format, ...)
    __attribute__((format(printf, 2, 3)));
bool store_name_is_valid(const char *name);
int  store_open(void);                   /* call this first */
int  store_lock(void);                   /* nobody else creates or deletes */
void store_folder(const char *name, char path[PATH_MAX]);
void store_file(const char *name, const char *file, char path[PATH_MAX]);
bool store_exists(const char *name);
int  store_save(const struct vm_config *config);
int  store_load(const char *name, struct vm_config *config);
bool store_parse(const char *text, struct vm_config *config);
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

/* network.c */
int  command_network(int argc, char **argv);
bool network_is_up(unsigned number);
void network_dns(char *address, size_t size);

#endif
