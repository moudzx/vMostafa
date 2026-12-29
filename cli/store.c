/*
 * Where VMs are remembered. Each one has a private folder:
 *
 *   ~/.local/share/vmm/NAME/
 *       config.json     what the user asked for
 *       lock            locked by the VM process while it runs
 *       control         socket for commands
 *       console.log     what the guest printed
 *       messages.log    what the hypervisor printed
 *       result.json     how the VM ended
 *
 * VMM_HOME can name another folder than ~/.local/share/vmm.
 */
#define _GNU_SOURCE
#include "cli.h"
#include "control.h"
#include "counters.h"
#include "json.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define CONFIG CONTROL_CONFIG
#define MOST_TEXT (1u << 20)

static char home[PATH_MAX];

int fail(int code, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    fputs("vmostafa: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    return code;
}

/* Letters, digits, "-" and "_", so a name is always safe in a path. */
bool store_name_is_valid(const char *name)
{
    size_t length = strlen(name);
    if (length == 0 || length > NAME_MAX_LENGTH || name[0] == '-')
        return false;
    return strspn(name, "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ"
                        "0123456789-_") == length;
}

int store_make_folders(char *path)
{
    for (char *p = path + 1; *p; p++) {
        if (*p != '/')
            continue;
        *p = '\0';
        int result = mkdir(path, 0755);
        *p = '/';
        if (result < 0 && errno != EEXIST)
            return -1;
    }
    return mkdir(path, 0700) < 0 && errno != EEXIST ? -1 : 0;
}

int store_open(void)
{
    const char *own = getenv("VMM_HOME"), *data = getenv("XDG_DATA_HOME");
    const char *user = getenv("HOME");
    int length;
    if (!user || !*user) {
        struct passwd *entry = getpwuid(getuid());
        user = entry ? entry->pw_dir : "/";
    }
    if (own && *own)
        length = snprintf(home, sizeof home, "%s", own);
    else if (data && *data == '/')
        length = snprintf(home, sizeof home, "%s/vmm", data);
    else
        length = snprintf(home, sizeof home, "%s/.local/share/vmm", user);
    if (length < 0 || (size_t)length >= sizeof home || home[0] != '/')
        return fail(EXIT_FAILED, "the folder for VMs must be a full path");
    if (store_make_folders(home) < 0)
        return fail(EXIT_FAILED, "cannot create %s: %s", home,
                    strerror(errno));
    return 0;
}

/* The lock is released when this program ends. */
int store_lock(void)
{
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%.4000s/.lock", home);
    int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0 || flock(fd, LOCK_EX) < 0)
        return fail(EXIT_FAILED, "cannot lock %s: %s", path, strerror(errno));
    return 0;
}

void store_folder(const char *name, char path[PATH_MAX])
{
    snprintf(path, PATH_MAX, "%.4000s/%s", home, name);
}

void store_file(const char *name, const char *file, char path[PATH_MAX])
{
    snprintf(path, PATH_MAX, "%.4000s/%s/%s", home, name, file);
}

bool store_exists(const char *name)
{
    char path[PATH_MAX];
    store_file(name, CONFIG, path);
    return access(path, F_OK) == 0;
}

char *store_read(const char *name, const char *file)
{
    char path[PATH_MAX];
    store_file(name, file, path);
    FILE *f = fopen(path, "re");
    if (!f)
        return NULL;
    char *text = malloc(MOST_TEXT);
    size_t size = text ? fread(text, 1, MOST_TEXT - 1, f) : 0;
    fclose(f);
    if (text)
        text[size] = '\0';
    return text;
}

/* Written to a new file first, so a crash cannot leave half of it. */
int store_save(const struct vm_config *c)
{
    char folder[PATH_MAX], path[PATH_MAX], temporary[PATH_MAX];
    store_folder(c->name, folder);
    store_file(c->name, CONFIG, path);
    store_file(c->name, CONFIG ".new", temporary);
    if (mkdir(folder, 0700) < 0 && errno != EEXIST)
        return fail(EXIT_FAILED, "cannot create %s: %s", folder,
                    strerror(errno));
    FILE *f = fopen(temporary, "we");
    if (!f)
        return fail(EXIT_FAILED, "cannot write %s: %s", temporary,
                    strerror(errno));
    bool first = true;
    fputc('{', f);
    json_number(f, &first, "version", 1);
    json_text(f, &first, "name", c->name);
    json_number(f, &first, "number", c->number);
    json_number(f, &first, "identity", c->identity);
    json_text(f, &first, "kernel", c->kernel);
    json_text(f, &first, "initrd", c->initrd);
    json_number(f, &first, "disks", c->disk_count);
    for (unsigned i = 0; i < c->disk_count; i++) {
        char key[32];
        snprintf(key, sizeof key, "disk%u", i + 1);
        json_text(f, &first, key, c->disk[i]);
        snprintf(key, sizeof key, "disk%u_read_only", i + 1);
        json_number(f, &first, key, c->disk_read_only[i]);
    }
    json_number(f, &first, "boot_disk", c->boot_disk);
    json_text(f, &first, "memory", c->memory);
    json_number(f, &first, "cpu", c->cpu);
    json_number(f, &first, "network", c->network);
    json_text(f, &first, "command", c->command);
    json_number(f, &first, "vm_id", c->vm_id);
    fputs("}\n", f);
    bool ok = fflush(f) == 0 && fsync(fileno(f)) == 0;
    ok = fclose(f) == 0 && ok;
    if (!ok || rename(temporary, path) < 0)
        return fail(EXIT_FAILED, "cannot write %s: %s", path, strerror(errno));
    return 0;
}

/* Returns false if the text is not a complete configuration. */
bool store_parse(const char *text, struct vm_config *c)
{
    memset(c, 0, sizeof *c);
    long long version = 0, number = 0, disks = 0, boot = 0, cpu = 0, net = 0;
    bool ok = json_get_number(text, "version", &version) && version == 1 &&
              json_get_text(text, "name", c->name, sizeof c->name) &&
              store_name_is_valid(c->name) &&
              json_get_number(text, "number", &number) && number >= 1 &&
              number <= MOST_VMS &&
              json_get_text(text, "kernel", c->kernel, sizeof c->kernel) &&
              json_get_text(text, "initrd", c->initrd, sizeof c->initrd) &&
              json_get_number(text, "disks", &disks) && disks >= 0 &&
              disks <= MOST_DISKS &&
              json_get_number(text, "boot_disk", &boot) &&
              json_get_text(text, "memory", c->memory, sizeof c->memory) &&
              json_get_number(text, "cpu", &cpu) && cpu >= 1 && cpu <= 100 &&
              json_get_number(text, "network", &net) &&
              json_get_text(text, "command", c->command, sizeof c->command);
    for (unsigned i = 0; ok && i < disks; i++) {
        char key[32];
        long long read_only = 0;
        snprintf(key, sizeof key, "disk%u", i + 1);
        ok = json_get_text(text, key, c->disk[i], sizeof c->disk[i]);
        snprintf(key, sizeof key, "disk%u_read_only", i + 1);
        ok = ok && json_get_number(text, key, &read_only);
        c->disk_read_only[i] = read_only;
    }
    /* VMs from v0.2 do not have this one. */
    long long identity = number;
    if (ok && json_get_number(text, "identity", &identity))
        ok = identity >= 1 && identity <= MOST_VMS;
    long long id = 0;
    json_get_number(text, "vm_id", &id);
    c->vm_id = id > 0 ? id : 0;
    c->number = (unsigned)number;
    c->identity = (unsigned)identity;
    c->disk_count = (unsigned)disks;
    c->boot_disk = boot;
    c->cpu = (unsigned)cpu;
    c->network = net;
    return ok;
}

int store_load(const char *name, struct vm_config *c)
{
    if (!store_name_is_valid(name))
        return fail(EXIT_USAGE, "'%s' is not a valid name", name);
    char *text = store_exists(name) ? store_read(name, CONFIG) : NULL;
    if (!text)
        return fail(EXIT_NOT_FOUND, "there is no VM named '%s'", name);
    bool ok = store_parse(text, c) && strcmp(c->name, name) == 0;
    free(text);
    if (!ok)
        return fail(EXIT_FAILED, "the configuration of '%s' is damaged", name);
    return 0;
}

int store_remove(const char *name)
{
    static const char *const files[] = {
        CONFIG, CONFIG ".new", CONTROL_SOCKET, CONTROL_LOCK, CONTROL_CONSOLE,
        CONTROL_CONSOLE ".1", CONTROL_RESULT, "messages.log",
        COUNTERS_FILE, COUNTERS_FILE ".new", STORE_ARRIVING,
    };
    char path[PATH_MAX];
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        store_file(name, files[i], path);
        if (unlink(path) < 0 && errno != ENOENT)
            return fail(EXIT_FAILED, "cannot delete %s: %s", path,
                        strerror(errno));
    }
    store_folder(name, path);
    if (rmdir(path) < 0)
        return fail(EXIT_FAILED, "cannot delete %s: %s", path,
                    strerror(errno));
    return 0;
}

/* The VM process holds a lock while it lives. The kernel releases it in
 * every case, even after a crash, so this is always right. */
bool store_is_running(const char *name)
{
    char path[PATH_MAX];
    store_file(name, CONTROL_LOCK, path);
    int fd = open(path, O_RDWR | O_CLOEXEC);
    if (fd < 0)
        return false;
    bool running = flock(fd, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK;
    close(fd);
    return running;
}

static int compare(const void *a, const void *b)
{
    return strcmp(a, b);
}

unsigned store_list(char names[][NAME_MAX_LENGTH + 1], unsigned most)
{
    unsigned count = 0;
    DIR *folder = opendir(home);
    if (!folder)
        return 0;
    struct dirent *entry;
    while ((entry = readdir(folder)) != NULL && count < most)
        if (store_name_is_valid(entry->d_name) && store_exists(entry->d_name))
            strcpy(names[count++], entry->d_name);
    closedir(folder);
    qsort(names, count, sizeof names[0], compare);
    return count;
}
