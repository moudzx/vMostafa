/*
 * Runs commands for the dashboard. See jobs.h.
 *
 * Everything from the page is checked here: only known orders, only names
 * without special characters, and no paths except those of disk images. No
 * shell is involved, so there is nothing to escape.
 *
 * A job may take minutes, such as a move. It goes on when the dashboard ends.
 * Its output goes to a file in memory, so it never waits for us either.
 */
#define _GNU_SOURCE
#include "jobs.h"
#include "cli.h"
#include "cluster.h"
#include "json.h"
#include "lab.h"
#include "saved.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define MOST_WORDS    28
#define MOST_ANSWER   (4u << 20)
#define MOST_TEXT     3000               /* of a job, for the page */
#define MOST_IMAGE    1024
#define QUESTION_MS   20000
#define CONSOLE_SIZE  65536u
#define CONSOLE_MS    20000              /* then the page is gone */
/* No VM can have such a name, so these folders are never in the way. */
#define DISKS         ".disks"
#define SNAPSHOTS     ".snapshots"
#define SNAPSHOT_END  ".snap"

struct order {
    char op[16], name[CLUSTER_NAME + 1], place[16], to[CLUSTER_NAME + 1];
    char snapshot[CLUSTER_NAME + 1], memory[16], new_disk[16];
    char disk[MOST_IMAGE], image[MOST_IMAGE], fault[16], strength[16];
    long long cpu, disks, no_net, boot, seconds;
};

static struct job {
    unsigned  id;                        /* 0: this place is free */
    int       pid, end_fd, out_fd;
    bool      running;
    int       code;
    long long ended_ms;
    char      op[16], name[CLUSTER_NAME + 1], place[16];
} jobs[MOST_JOBS];

#define NETWORK_UP    "network-up"
#define NETWORK_DOWN  "network-down"

static struct console {
    unsigned  id;
    int       pid, fd;
    bool      ended;
    long long asked_ms;
    unsigned long long total;            /* all that ever came out of it */
    char      data[CONSOLE_SIZE];        /* the end of it */
} consoles[MOST_CONSOLES];

static unsigned last_id;

long long jobs_now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* ---- Processes ----------------------------------------------------------- */

/*
 * A new process with its input and output. "bound" ends it together with us.
 * Returns 0 in the new process.
 */
static int spawn(int in, int out, int errors, bool bound)
{
    int parent = getpid(), child = fork();
    if (child != 0)
        return child;
    if (bound)
        prctl(PR_SET_PDEATHSIG, SIGKILL);
    if (bound && getppid() != parent)
        _exit(EXIT_FAILED);
    setsid();                            /* Ctrl-C is not for this one */
    int null = open("/dev/null", O_RDWR);
    dup2(in >= 0 ? in : null, 0);
    dup2(out >= 0 ? out : null, 1);
    dup2(errors >= 0 ? errors : null, 2);
    close_range(3, ~0u, 0);              /* also those of other clients */
    static const int normal[] = { SIGPIPE, SIGINT, SIGTERM, SIGHUP };
    for (unsigned i = 0; i < 4; i++)
        signal(normal[i], SIG_DFL);
    return 0;
}

/* This program again, with other words. */
static _Noreturn void become(const char *const *words)
{
    const char *argv[MOST_WORDS + 1] = { "vmostafa" };
    unsigned n = 1;
    for (; words[n - 1] && n < MOST_WORDS; n++)
        argv[n] = words[n - 1];
    execv("/proc/self/exe", (char *const *)argv);
    fail(EXIT_FAILED, "cannot start vmostafa: %s", strerror(errno));
    _exit(EXIT_FAILED);
}

static int run_words(const char *const *words, bool output, bool errors)
{
    fflush(NULL);
    int status, child = fork();
    if (child == 0) {
        int null = open("/dev/null", O_WRONLY | O_CLOEXEC);
        if (!output)
            dup2(null, 1);
        if (!errors)
            dup2(null, 2);
        become(words);
    }
    while (child > 0 && waitpid(child, &status, 0) < 0)
        if (errno != EINTR)
            return EXIT_FAILED;
    return child > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : EXIT_FAILED;
}
int jobs_run(const char *const *words, bool quiet)
{
    return run_words(words, !quiet, true);
}
int jobs_run_silent(const char *const *words)
{
    return run_words(words, false, false);
}

/* It becomes readable when the process ends. */
static int process_fd(int pid)
{
    return (int)syscall(SYS_pidfd_open, pid, 0);
}

/* What a process has written. The caller frees it. */
static char *read_output(int fd, size_t most)
{
    struct stat st;
    if (fstat(fd, &st) < 0)
        return NULL;
    size_t size = (size_t)st.st_size < most ? (size_t)st.st_size : most;
    char *text = malloc(size + 1);
    ssize_t n = text ? pread(fd, text, size, st.st_size - (off_t)size) : -1;
    if (n < 0) {
        free(text);
        return NULL;
    }
    text[n] = '\0';
    return text;
}

static bool has_ended(int pid, int *code)
{
    int status;
    int done = waitpid(pid, &status, WNOHANG);
    if (done == 0)
        return false;
    *code = done > 0 && WIFEXITED(status) ? WEXITSTATUS(status) : EXIT_FAILED;
    return true;
}

/* ---- Files --------------------------------------------------------------- */

static bool make_folder(const char *name, char path[PATH_MAX])
{
    store_folder(name, path);
    return mkdir(path, 0700) == 0 || errno == EEXIST;
}

static bool snapshot_path(const char *name, char path[PATH_MAX])
{
    char folder[PATH_MAX];
    return make_folder(SNAPSHOTS, folder) &&
           snprintf(path, PATH_MAX, "%.4000s/%s" SNAPSHOT_END, folder, name) <
               PATH_MAX;
}

static bool ends_with(const char *text, const char *end)
{
    size_t a = strlen(text), b = strlen(end);
    return a > b && strcmp(text + a - b, end) == 0;
}

static void print_images(FILE *f, const char *folder, bool *first)
{
    DIR *d = opendir(folder);
    struct dirent *entry;
    unsigned count = 0;
    while (d && (entry = readdir(d)) != NULL && count < 100) {
        char path[PATH_MAX];
        struct stat st;
        snprintf(path, sizeof path, "%.3000s/%s", folder, entry->d_name);
        if (!ends_with(entry->d_name, ".img") || stat(path, &st) < 0 ||
            !S_ISREG(st.st_mode))
            continue;
        fputs(*first ? "" : ", ", f);
        json_quote(f, path);
        *first = false;
        count++;
    }
    if (d)
        closedir(d);
}

static void print_snapshots(FILE *f)
{
    char folder[PATH_MAX];
    store_folder(SNAPSHOTS, folder);
    DIR *d = opendir(folder);
    struct dirent *entry;
    unsigned count = 0;
    while (d && (entry = readdir(d)) != NULL && count < 200) {
        char name[CLUSTER_NAME + 1], path[PATH_MAX];
        struct stat st;
        size_t length = strlen(entry->d_name);
        if (!ends_with(entry->d_name, SNAPSHOT_END) ||
            length - strlen(SNAPSHOT_END) > CLUSTER_NAME)
            continue;
        snprintf(name, sizeof name, "%.*s",
                 (int)(length - strlen(SNAPSHOT_END)), entry->d_name);
        snprintf(path, sizeof path, "%.3000s/%s", folder, entry->d_name);
        if (!store_name_is_valid(name) || stat(path, &st) < 0)
            continue;
        /* Its disks are a part of it. Holes in them need no space. */
        long long size = st.st_blocks * 512, when = st.st_mtim.tv_sec;
        for (unsigned i = 0; i < MOST_DISKS; i++) {
            char disk[PATH_MAX];
            saved_disk_path(path, i, disk, sizeof disk);
            if (stat(disk, &st) == 0)
                size += st.st_blocks * 512;
        }
        bool first = true;
        fputs(count++ ? ", {" : "{", f);
        json_text(f, &first, "name", name);
        json_number(f, &first, "bytes", size);
        json_number(f, &first, "time", when);
        fputc('}', f);
    }
    if (d)
        closedir(d);
}

void jobs_print_files(FILE *f)
{
    char own[PATH_MAX], path[PATH_MAX];
    bool first = true;
    fputs("\"images\": [", f);
    store_folder(DISKS, path);
    print_images(f, path, &first);
    own_folder(own);
    print_images(f, own, &first);
    snprintf(path, sizeof path, "%.3900s/guest/out", own);
    print_images(f, path, &first);
    fputs("], \"snapshots\": [", f);
    print_snapshots(f);
    fputc(']', f);
}

/* ---- Work that needs more than one command ------------------------------- */

/* A copy of an image, as a disk of the lab. The original stays as it is. */
static int copy_to_lab(const struct order *o, const char *file)
{
    const char *add[] = { "lab", "disk", o->name, "--image", file, NULL };
    int result = lab_copy_image(o->image, file);
    if (result == EXIT_OK && (result = jobs_run(add, true)) != EXIT_OK)
        unlink(file);
    return result;
}

/* A new disk, and then the VM. Without the VM, the disk goes away again. */
static int create_vm(const struct order *o)
{
    const char *words[MOST_WORDS] = { NULL };
    char path[PATH_MAX] = "", file[PATH_MAX] = "", cpu[16];
    bool lab = o->place[0];
    unsigned n = 0;
    int result = EXIT_OK;
    if (o->new_disk[0] && lab) {
        const char *make[] = { "lab", "disk", o->name, "--size", o->new_disk,
                               NULL };
        result = lab_disk_path(o->name, path, file);
        if (result == EXIT_OK)
            result = jobs_run(make, true);
    } else if (o->new_disk[0]) {
        char folder[PATH_MAX];
        if (!make_folder(DISKS, folder))
            return fail(EXIT_FAILED, "cannot create %s: %s", folder,
                        strerror(errno));
        snprintf(path, sizeof path, "%.4000s/%s.img", folder, o->name);
        strcpy(file, path);
        result = make_disk(path, o->new_disk);
    } else if (o->image[0]) {                /* only for the lab */
        result = lab_disk_path(o->name, path, file);
        if (result == EXIT_OK)
            result = copy_to_lab(o, file);
    } else if (o->disk[0] && lab) {
        result = lab_disk_path(o->disk, path, file);
    } else if (o->disk[0]) {
        strcpy(path, o->disk);
    }
    if (result)
        return result;
    if (lab) {
        words[n++] = "--host";
        words[n++] = o->place;
    }
    snprintf(cpu, sizeof cpu, "%lld", o->cpu);
    words[n++] = "run";
    words[n++] = "--name";
    words[n++] = o->name;
    words[n++] = "--mem";
    words[n++] = o->memory;
    words[n++] = "--cpu";
    words[n++] = cpu;
    if (o->no_net)
        words[n++] = "--no-net";
    if (path[0]) {
        words[n++] = o->boot ? "--image" : "--disk";
        words[n++] = path;
    }
    result = jobs_run(words, false);
    if (result && (o->new_disk[0] || o->image[0])) {
        const char *gone[] = { "lab", "disk", o->name, "--remove", NULL };
        if (!lab || jobs_run(gone, true) == EXIT_OK)
            unlink(file);
    }
    return result;
}

/* The disk that was made together with a VM of the lab has the same name. */
static int delete_lab_vm(const struct order *o)
{
    const char *vm[] = { "--host", o->place, "delete", o->name, "--yes",
                         NULL };
    const char *disk[] = { "lab", "disk", o->name, "--remove", NULL };
    char path[PATH_MAX], file[PATH_MAX];
    int result = lab_disk_path(o->name, path, file);
    if (result || (result = jobs_run(vm, false)) ||
        (result = jobs_run(disk, true)))
        return result;
    if (unlink(file) < 0 && errno != ENOENT)
        return fail(EXIT_FAILED, "cannot delete %s: %s", file,
                    strerror(errno));
    puts("Its disk is deleted");
    return EXIT_OK;
}

static int forget_snapshot(const struct order *o)
{
    char path[PATH_MAX];
    if (!snapshot_path(o->snapshot, path) || unlink(path) < 0)
        return fail(EXIT_FAILED, "cannot delete the snapshot '%s': %s",
                    o->snapshot, strerror(errno));
    for (unsigned i = 0; i < MOST_DISKS; i++) {
        char disk[PATH_MAX];
        saved_disk_path(path, i, disk, sizeof disk);
        if (unlink(disk) < 0 && errno != ENOENT)
            return fail(EXIT_FAILED, "cannot delete %s: %s", disk,
                        strerror(errno));
    }
    printf("The snapshot '%s' is deleted\n", o->snapshot);
    return EXIT_OK;
}

/* ---- Orders -------------------------------------------------------------- */

/* Such as 512M or 2G */
static bool is_size(const char *text)
{
    size_t digits = strspn(text, "0123456789");
    return digits >= 1 && digits <= 5 && text[0] != '0' &&
           (strcmp(text + digits, "M") == 0 || strcmp(text + digits, "G") == 0);
}

static bool is_image(const char *path)
{
    struct stat st;
    for (const char *p = path; *p; p++)
        if ((unsigned char)*p < 0x20 || *p == 0x7F)
            return false;
    return path[0] == '/' && ends_with(path, ".img") && stat(path, &st) == 0 &&
           S_ISREG(st.st_mode);
}

static bool is_one_of(const char *text, const char *const *list)
{
    for (; *list; list++)
        if (strcmp(text, *list) == 0)
            return true;
    return false;
}

bool jobs_host_exists(const char *name)
{
    char path[PATH_MAX];
    if (strncmp(name, "lab", 3) != 0 || name[3] < '1' ||
        name[3] > '0' + LAB_MOST || name[4] || !lab_is_running())
        return false;
    snprintf(path, sizeof path, "/sys/fs/cgroup/vmm-lab/%s", name);
    return access(path, F_OK) == 0;
}

/* Returns false if one of them is there, but too long. */
static bool get_texts(const char *body, struct order *o)
{
    const struct { const char *name; char *to; size_t size; } texts[] = {
        { "op", o->op, sizeof o->op }, { "name", o->name, sizeof o->name },
        { "place", o->place, sizeof o->place }, { "to", o->to, sizeof o->to },
        { "snapshot", o->snapshot, sizeof o->snapshot },
        { "memory", o->memory, sizeof o->memory },
        { "new_disk", o->new_disk, sizeof o->new_disk },
        { "disk", o->disk, sizeof o->disk },
        { "image", o->image, sizeof o->image },
        { "fault", o->fault, sizeof o->fault },
        { "strength", o->strength, sizeof o->strength },
    };
    const struct { const char *name; long long *to; } numbers[] = {
        { "cpu", &o->cpu }, { "disks", &o->disks }, { "no_net", &o->no_net },
        { "boot", &o->boot }, { "seconds", &o->seconds },
    };
    bool fit = true;
    for (unsigned i = 0; i < sizeof texts / sizeof texts[0]; i++)
        if (!json_get_text(body, texts[i].name, texts[i].to, texts[i].size)) {
            /* Without this, a VM would start without the disk it needs. */
            fit = fit && !texts[i].to[0];
            texts[i].to[0] = '\0';
        }
    for (unsigned i = 0; i < sizeof numbers / sizeof numbers[0]; i++)
        json_get_number(body, numbers[i].name, numbers[i].to);
    return fit && o->op[0] != '\0';
}

/* A VM on this computer or in the lab. */
static const char *check_vm(const struct order *o)
{
    if (!store_name_is_valid(o->name))
        return "a name has 1 to 32 letters, digits, '-' or '_'";
    if (o->place[0] && !jobs_host_exists(o->place))
        return "this host cannot be managed from here";
    return NULL;
}

/*
 * The words of the command, without a check for what "vmostafa" checks anyway.
 * "file" and "number" are space for texts that are needed longer than this
 * function. Returns why it is not possible, or NULL.
 */
static const char *choose_words(const struct order *o, const char **words,
                                char file[PATH_MAX], char number[24])
{
    static const char *const simple[] = { "start", "pause", "resume", "stop",
                                          NULL };
    static const char *const levels[] = { "mild", "medium", "severe", NULL };
    const char *op = o->op, *error;
    unsigned n = 0;
    if (strcmp(op, "mode") == 0 || strcmp(op, "clear") == 0) {
        if (!store_name_is_valid(o->name))
            return "this order is not possible";
        words[n++] = op;
        words[n++] = o->name;
        return NULL;
    }
    if (strcmp(op, "inject") == 0 || strcmp(op, "heal") == 0) {
        if (!jobs_host_exists(o->name))
            return "only hosts of the lab can be made sick";
        words[n++] = "fault";
        words[n++] = op[0] == 'i' ? "inject" : "clear";
        words[n++] = o->name;
        if (op[0] == 'h')
            return NULL;
        unsigned type = 0;
        while (type < LAB_FAULTS &&
               strcmp(lab_faults[type].name, o->fault) != 0)
            type++;
        if (type == LAB_FAULTS || !is_one_of(o->strength, levels) ||
            o->seconds < 0 || o->seconds > 86400)
            return "there is no such fault";
        words[n++] = lab_faults[type].name;
        words[n++] = o->strength;
        if (o->seconds) {
            snprintf(number, 24, "%lld", o->seconds);
            words[n++] = "--for";
            words[n++] = number;
        }
        return NULL;
    }
    if ((error = check_vm(o)))
        return error;
    if (o->place[0]) {
        words[n++] = "--host";
        words[n++] = o->place;
    }
    if (is_one_of(op, simple)) {
        words[n++] = op;
        words[n++] = o->name;
    } else if (strcmp(op, "kill") == 0) {
        words[n++] = "stop";
        words[n++] = o->name;
        words[n++] = "--force";
    } else if (strcmp(op, "delete") == 0) {
        words[n++] = "delete";
        words[n++] = o->name;
        words[n++] = "--yes";
        if (o->disks)
            words[n++] = "--disks";
    } else if (strcmp(op, "limit") == 0) {
        if (o->cpu < 1 || o->cpu > 100)
            return "the limit is 1 to 100 percent of a processor";
        snprintf(number, 24, "%lld", o->cpu);
        words[n++] = "limit";
        words[n++] = o->name;
        words[n++] = number;
    } else if (strcmp(op, "migrate") == 0) {
        if (!store_name_is_valid(o->to))
            return "this is not the name of a host";
        words[n++] = "migrate";
        words[n++] = o->name;
        words[n++] = "--to";
        words[n++] = o->to;
        words[n++] = "--progress";
    } else if (strcmp(op, "cancel") == 0) {
        words[n++] = "migrate";
        words[n++] = o->name;
        words[n++] = "--cancel";
    } else if (strcmp(op, "snapshot") == 0 || strcmp(op, "restore") == 0) {
        if (!store_name_is_valid(o->snapshot))
            return "the name of a snapshot has 1 to 32 letters, digits, '-' "
                   "or '_'";
        if (!snapshot_path(o->snapshot, file))
            return "cannot create the folder for snapshots";
        words[n++] = op;
        if (op[0] == 's')
            words[n++] = o->name;
        words[n++] = file;
        if (op[0] == 'r') {
            words[n++] = "--name";
            words[n++] = o->name;
            if (o->no_net)
                words[n++] = "--no-net";
        }
    } else {
        return "this order is not possible";
    }
    return NULL;
}

/*
 * The plan for a lab. Every option is a text, and none may be missing. The
 * words are the options as they came, because "vmostafa lab setup" reads them in
 * the same way. Returns why it is not possible, or NULL.
 */
#define MOST_VALUE 1024
#define MOST_OPTIONS 12
static const char *read_setup(const char *body, struct lab_advice *a,
                              const char **words)
{
    static char values[MOST_OPTIONS][MOST_VALUE], names[MOST_OPTIONS][24];
    static struct lab_setup s;
    unsigned n = 0;
    memset(a, 0, sizeof *a);
    lab_setup_start(&s);
    words[n++] = "lab";
    words[n++] = "setup";
    for (unsigned i = 0; i < MOST_OPTIONS && lab_setup_options[i]; i++) {
        const char *option = lab_setup_options[i];
        if (!json_get_text(body, option, values[i], MOST_VALUE))
            return "this order is not possible";
        if (!lab_setup_set(&s, option, values[i], a))
            return a->error;
        snprintf(names[i], sizeof names[i], "--%s", option);
        words[n++] = names[i];
        words[n++] = values[i];
    }
    words[n] = NULL;
    return lab_setup_check(&s, a) ? NULL : a->error;
}

void jobs_print_setup(FILE *f, const char *body)
{
    static struct lab_advice a;
    const char *words[MOST_WORDS];
    const char *error = json_is_valid(body) ? read_setup(body, &a, words)
                                            : "this order is not possible";
    bool first = true;
    fputc('{', f);
    json_text(f, &first, "error", error ? error : "");
    json_text(f, &first, "field", a.field);
    json_text(f, &first, "summary", error ? "" : a.summary);
    fputs(", \"notes\": [", f);
    for (unsigned i = 0; !error && i < a.notes; i++) {
        fputs(i ? ", " : "", f);
        json_quote(f, a.note[i]);
    }
    fputs("]}\n", f);
}

/* A large image for a VM of the lab. Nothing is copied here yet. */
static const char *check_copy(const struct order *o)
{
    const char *why = NULL;
    if (!o->place[0])
        return "only hosts of the lab need a copy of an image";
    if (o->disk[0] || o->new_disk[0])
        return "a VM gets only one disk here";
    if (!is_image(o->image))
        return "a disk image needs a full path to a file that ends in .img";
    if (lab_has_vm(o->place, o->name))
        return "there is a VM with this name already";
    int fd = lab_open_image(o->image, &why);
    if (fd >= 0)
        close(fd);
    return why;
}

static const char *check_create(const struct order *o)
{
    const char *error = check_vm(o);
    if (error)
        return error;
    if (!is_size(o->memory))
        return "the memory needs a size such as 512M or 2G";
    if (o->cpu < 1 || o->cpu > 100)
        return "the limit is 1 to 100 percent of a processor";
    if (o->new_disk[0] && (o->disk[0] || !is_size(o->new_disk)))
        return "a new disk needs a size such as 512M or 2G";
    if (o->disk[0] && !o->place[0] && !is_image(o->disk))
        return "a disk image needs a full path to a file that ends in .img";
    if (o->disk[0] && o->place[0] && !store_name_is_valid(o->disk))
        return "there is no such disk in the lab";
    if (o->boot && o->new_disk[0])
        return "a new disk is empty, so Linux cannot start from it";
    if (o->boot && !o->disk[0] && !o->image[0])
        return "Linux can only start from a disk, and none was chosen";
    return o->image[0] ? check_copy(o) : NULL;
}

static char *job_text(const struct job *j);

/* The job that copies an image for this VM now, or NULL */
static struct job *find_copy(const struct order *o)
{
    for (unsigned i = 0; i < MOST_JOBS; i++) {
        struct job *j = &jobs[i];
        if (!j->id || !j->running || strcmp(j->op, "create") != 0 ||
            strcmp(j->name, o->name) != 0 || strcmp(j->place, o->place) != 0)
            continue;
        char *text = job_text(j);
        bool copies = text && strncmp(text, "Copying", 7) == 0;
        free(text);
        if (copies)
            return j;
    }
    return NULL;
}

static struct job *free_job(void)
{
    struct job *oldest = NULL;
    for (unsigned i = 0; i < MOST_JOBS; i++) {
        if (!jobs[i].id)
            return &jobs[i];
        if (!jobs[i].running &&
            (!oldest || jobs[i].ended_ms < oldest->ended_ms))
            oldest = &jobs[i];
    }
    if (oldest)
        close(oldest->out_fd);
    return oldest;
}

/* Why the network cannot be turned on or off now, or NULL */
static const char *check_network(bool up)
{
    for (unsigned i = 0; i < MOST_JOBS; i++)
        if (jobs[i].id && jobs[i].running &&
            (strcmp(jobs[i].op, NETWORK_UP) == 0 ||
             strcmp(jobs[i].op, NETWORK_DOWN) == 0))
            return "this is going on already";
    if (up == network_is_up(1))
        return up ? "the network is on already" : "the network is off already";
    return NULL;
}

unsigned jobs_order(const char *body, const char **why)
{
    static struct order o;
    const char *words[MOST_WORDS] = { NULL };
    char file[PATH_MAX], number[24];
    memset(&o, 0, sizeof o);
    *why = "this order is not possible";
    if (!json_is_valid(body) || !get_texts(body, &o))
        return 0;
    bool create = strcmp(o.op, "create") == 0;
    bool forget = strcmp(o.op, "forget") == 0;
    const char *error = create ? check_create(&o) : NULL;
    if (forget && !store_name_is_valid(o.snapshot))
        error = "this is not the name of a snapshot";
    bool net_up = strcmp(o.op, NETWORK_UP) == 0;
    bool net = net_up || strcmp(o.op, NETWORK_DOWN) == 0;
    bool halt = strcmp(o.op, "stop-copy") == 0;
    /* it needs one command only */
    bool alone = !create && !forget && !net && !halt;
    struct job *copy = halt ? find_copy(&o) : NULL;
    if (halt && !copy)
        error = "no image is being copied for this VM";
    static struct lab_advice advice;
    bool up = strcmp(o.op, "lab-up") == 0, down = strcmp(o.op, "lab-down") == 0;
    if (up || down)
        strcpy(o.name, "the lab");
    if (net) {
        strcpy(o.name, "the network");
        o.place[0] = '\0';
        error = check_network(net_up);
    }
    if (up && lab_is_running()) {
        error = "a lab is running already. Stop it first";
    } else if (down && !lab_is_running()) {
        error = "there is no lab";
    } else if (up) {
        error = read_setup(body, &advice, words);
    } else if (down) {
        words[0] = "lab";
        words[1] = "down";
        words[2] = "--demo";
    } else if (alone) {
        error = choose_words(&o, words, file, number);
    }
    if (error) {
        *why = error;
        return 0;
    }
    bool both = strcmp(o.op, "delete") == 0 && o.disks && o.place[0];
    struct job *j = free_job();
    if (!j) {
        *why = "too much is going on. Wait until something is done";
        return 0;
    }
    /* Nobody else waits for this process, so its number is still right. */
    if (copy)
        kill(copy->pid, SIGTERM);
    memset(j, 0, sizeof *j);
    j->out_fd = memfd_create("job", MFD_CLOEXEC);
    fflush(NULL);
    j->pid = j->out_fd >= 0 ? spawn(-1, j->out_fd, j->out_fd, false) : -1;
    if (j->pid == 0) {
        if (alone && !both)
            become(words);
        if (halt)
            printf("The copy for %s is being stopped\n", o.name);
        int code = halt ? EXIT_OK : create ? create_vm(&o)
                 : both ? delete_lab_vm(&o) : net ? network_from_window(net_up)
                 : forget_snapshot(&o);
        fflush(NULL);
        _exit(code);
    }
    if (j->pid < 0) {
        if (j->out_fd >= 0)
            close(j->out_fd);
        *why = "cannot start another process";
        return 0;
    }
    j->end_fd = process_fd(j->pid);
    j->running = true;
    strcpy(j->op, o.op);
    strcpy(j->name, forget ? o.snapshot : o.name);
    strcpy(j->place, o.place);
    return j->id = ++last_id;
}

/* What somebody at a terminal would see now. */
static char *job_text(const struct job *j)
{
    char *text = read_output(j->out_fd, MOST_TEXT), *to = text, *line = text;
    if (!text)
        return NULL;
    for (const char *p = text; *p; p++) {
        if (*p == '\r') {                /* back to the start of the line */
            if (p[1] && p[1] != '\n')
                to = line;
            continue;
        }
        *to++ = *p;
        if (*p == '\n')
            line = to;
    }
    while (to > text && (to[-1] == '\n' || to[-1] == ' '))
        to--;
    *to = '\0';
    return text;
}

bool jobs_result(unsigned id, int *code, char **text)
{
    for (unsigned i = 0; i < MOST_JOBS; i++) {
        if (jobs[i].id != id)
            continue;
        if (jobs[i].running)
            return false;
        *code = jobs[i].code;
        *text = job_text(&jobs[i]);
        return true;
    }
    *code = EXIT_FAILED;                 /* forgotten already */
    *text = NULL;
    return true;
}

void jobs_print(FILE *f)
{
    bool any = false;
    fputc('[', f);
    for (unsigned i = 0; i < MOST_JOBS; i++) {
        const struct job *j = &jobs[i];
        if (!j->id)
            continue;
        bool first = true;
        char *text = job_text(j);
        fputs(any ? ", {" : "{", f);
        json_number(f, &first, "id", j->id);
        json_text(f, &first, "op", j->op);
        json_text(f, &first, "name", j->name);
        json_text(f, &first, "place", j->place);
        json_number(f, &first, "running", j->running);
        json_number(f, &first, "code", j->code);
        json_text(f, &first, "text", text ? text : "");
        fputc('}', f);
        free(text);
        any = true;
    }
    fputc(']', f);
}

/* ---- Questions ----------------------------------------------------------- */

void jobs_ask(struct question_job *q, const char *const *words)
{
    if (q->pid)
        return;                          /* it has not answered yet */
    q->fd = memfd_create("question", MFD_CLOEXEC);
    q->pid = q->fd >= 0 ? spawn(-1, q->fd, -1, true) : -1;
    if (q->pid == 0)
        become(words);
    q->started_ms = jobs_now_ms();
    if (q->pid < 0) {
        if (q->fd >= 0)
            close(q->fd);
        q->pid = 0;
        q->failed = true;
    }
}

void jobs_check(struct question_job *q)
{
    int code = 0;
    if (!q->pid)
        return;
    if (!has_ended(q->pid, &code)) {
        if (jobs_now_ms() - q->started_ms > QUESTION_MS)
            kill(q->pid, SIGKILL);
        return;
    }
    char *text = code == EXIT_OK ? read_output(q->fd, MOST_ANSWER) : NULL;
    close(q->fd);
    q->pid = 0;
    q->failed = !text;
    if (text) {
        free(q->text);
        q->text = text;
        q->answered_ms = q->started_ms;
    }
}

/* ---- Consoles ------------------------------------------------------------ */

static struct console *find_console(unsigned id)
{
    for (unsigned i = 0; i < MOST_CONSOLES; i++)
        if (id && consoles[i].id == id)
            return &consoles[i];
    return NULL;
}

unsigned console_start(const char *body, const char **why)
{
    static struct order o;
    const char *words[8] = { NULL };
    struct console *c = NULL;
    int ends[2];
    unsigned n = 0;
    memset(&o, 0, sizeof o);
    *why = "this order is not possible";
    if (!json_is_valid(body))
        return 0;
    get_texts(body, &o);
    if ((*why = check_vm(&o)))
        return 0;
    for (unsigned i = 0; i < MOST_CONSOLES; i++)
        c = consoles[i].id ? c : &consoles[i];
    *why = "too many consoles are open";
    if (!c || socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, ends) < 0)
        return 0;
    if (o.place[0]) {
        words[n++] = "--host";
        words[n++] = o.place;
    }
    words[n++] = "console";
    words[n++] = o.name;
    int pid = spawn(ends[1], ends[1], ends[1], true);
    if (pid == 0)
        become(words);
    close(ends[1]);
    if (pid < 0) {
        close(ends[0]);
        *why = "cannot start another process";
        return 0;
    }
    memset(c, 0, sizeof *c);
    c->pid = pid;
    c->fd = ends[0];
    c->asked_ms = jobs_now_ms();
    return c->id = ++last_id;
}

bool console_send(unsigned id, const char *text, size_t size)
{
    struct console *c = find_console(id);
    return c && !c->ended && send(c->fd, text, size, MSG_NOSIGNAL |
                                  MSG_DONTWAIT) == (ssize_t)size;
}

/* When its input ends, the command leaves the console. */
bool console_end(unsigned id)
{
    struct console *c = find_console(id);
    int code;
    if (!c)
        return false;
    close(c->fd);
    for (unsigned i = 0; !has_ended(c->pid, &code); i++) {
        if (i == 25)
            kill(c->pid, SIGKILL);
        nanosleep(&(struct timespec){ .tv_nsec = 10000000 }, NULL);
    }
    c->id = 0;
    return true;
}

const char *console_read(unsigned id, unsigned long long from, size_t *size,
                         unsigned long long *next, bool *ended)
{
    static char part[CONSOLE_SIZE];
    struct console *c = find_console(id);
    if (!c)
        return NULL;
    c->asked_ms = jobs_now_ms();
    unsigned long long oldest = c->total > CONSOLE_SIZE
                                    ? c->total - CONSOLE_SIZE : 0;
    if (from < oldest || from > c->total)
        from = oldest;
    *size = (size_t)(c->total - from);
    for (size_t i = 0; i < *size; i++)
        part[i] = c->data[(from + i) % CONSOLE_SIZE];
    *next = c->total;
    *ended = c->ended;
    return part;
}

static void read_console(struct console *c)
{
    char text[16384];
    for (unsigned round = 0; round < 8; round++) {
        ssize_t n = recv(c->fd, text, sizeof text, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            return;
        if (n <= 0) {
            c->ended = true;
            return;
        }
        for (ssize_t i = 0; i < n; i++)
            c->data[c->total++ % CONSOLE_SIZE] = text[i];
    }
}

/* ---- The main loop ------------------------------------------------------- */

unsigned jobs_poll(struct pollfd *fds)
{
    unsigned n = 0;
    for (unsigned i = 0; i < MOST_JOBS; i++)
        if (jobs[i].id && jobs[i].running)
            fds[n++] = (struct pollfd){ jobs[i].end_fd, POLLIN, 0 };
    for (unsigned i = 0; i < MOST_CONSOLES; i++)
        if (consoles[i].id && !consoles[i].ended)
            fds[n++] = (struct pollfd){ consoles[i].fd, POLLIN, 0 };
    return n;
}

void jobs_work(void)
{
    for (unsigned i = 0; i < MOST_JOBS; i++) {
        struct job *j = &jobs[i];
        if (!j->id || !j->running || !has_ended(j->pid, &j->code))
            continue;
        j->running = false;
        j->ended_ms = jobs_now_ms();
        if (j->end_fd >= 0)
            close(j->end_fd);
    }
    for (unsigned i = 0; i < MOST_CONSOLES; i++) {
        struct console *c = &consoles[i];
        if (c->id && !c->ended)
            read_console(c);
        if (c->id && jobs_now_ms() - c->asked_ms > CONSOLE_MS)
            console_end(c->id);
    }
}

void jobs_end(void)
{
    for (unsigned i = 0; i < MOST_CONSOLES; i++)
        if (consoles[i].id)
            console_end(consoles[i].id);
}
