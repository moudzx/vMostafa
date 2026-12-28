/*
 * Lets other programs control this VM through a Unix socket. A client sends
 * one line of JSON, such as {"command": "pause"}, and gets one line back.
 * After the command "console", the connection carries the text console.
 *
 * Only the owner can use the socket, because its folder is private.
 */
#define _GNU_SOURCE
#include "control.h"
#include "disk.h"
#include "fault.h"
#include "json.h"
#include "migrate.h"
#include "net.h"
#include "state.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#define MOST_LOG     (4u << 20)          /* then start a new console file */
#define REPLAY       4096                /* old text for a new console    */
#define LINE         8192                /* a file name can be long       */
#define MOST_CONFIG  65536

static struct {
    bool      active;
    int       folder_fd, lock_fd, listen_fd, end_fd;
    struct vm *vm;
    int64_t   started;
    pthread_t thread, stop_thread;
    bool      thread_running, stop_thread_running;
    pthread_t save_thread;
    bool      save_thread_running, saving;           /* saving is atomic */
    struct {
        int  client_fd;
        char file[4096];
        bool stop;
    } save;
    struct migrate_request migrate;
    bool      migrating, moved, arriving;            /* also atomic */

    pthread_mutex_t lock;                /* protects the console          */
    int       log_fd, console_fd;
    uint64_t  log_size;
} control = {
    .folder_fd = -1, .lock_fd = -1, .listen_fd = -1, .end_fd = -1,
    .log_fd = -1, .console_fd = -1, .lock = PTHREAD_MUTEX_INITIALIZER,
};

static struct vm_counters no_folder;     /* then nobody looks at them */
struct vm_counters *counters = &no_folder;

/* A new file each time, so that nobody mistakes old numbers for new ones. */
static int open_counters(void)
{
    static const char temporary[] = COUNTERS_FILE ".new";
    int fd = openat(control.folder_fd, temporary,
                    O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    void *page = MAP_FAILED;
    if (fd >= 0 && ftruncate(fd, sizeof *counters) == 0)
        page = mmap(NULL, sizeof *counters, PROT_READ | PROT_WRITE, MAP_SHARED,
                    fd, 0);
    if (fd >= 0)
        close(fd);
    if (page == MAP_FAILED)
        return error_errno("cannot create the counters");
    counters = page;
    counters->size = sizeof *counters;
    counters->pid = getpid();
    counters->magic = COUNTERS_MAGIC;
    if (renameat(control.folder_fd, temporary, control.folder_fd,
                 COUNTERS_FILE) < 0)
        return error_errno("cannot create the counters");
    return 0;
}

static int64_t now_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

bool control_is_active(void)
{
    return control.active;
}

/* ---- The console --------------------------------------------------------- */

static bool write_all(int fd, const void *data, size_t size)
{
    const char *p = data;
    while (size > 0) {
        ssize_t n = write(fd, p, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        p += n;
        size -= (size_t)n;
    }
    return true;
}

static int open_log(bool keep)
{
    control.log_fd = openat(control.folder_fd, CONTROL_CONSOLE,
                            O_RDWR | O_CREAT | O_APPEND | O_CLOEXEC |
                            (keep ? 0 : O_TRUNC), 0600);
    control.log_size = 0;
    if (control.log_fd < 0)
        return error_errno("cannot create the console file");
    off_t end = lseek(control.log_fd, 0, SEEK_END);
    if (end > 0)
        control.log_size = (uint64_t)end;
    return 0;
}

/* Called by the guest's CPU, so it must never wait for long. */
void control_console_output(const void *data, size_t size)
{
    pthread_mutex_lock(&control.lock);
    fault_witness(data, size);
    if (control.log_size > MOST_LOG) {
        close(control.log_fd);
        renameat(control.folder_fd, CONTROL_CONSOLE,
                 control.folder_fd, CONTROL_CONSOLE ".1");
        open_log(false);
    }
    if (control.log_fd >= 0 && write_all(control.log_fd, data, size))
        control.log_size += size;

    const char *p = data;
    while (control.console_fd >= 0 && size > 0) {
        ssize_t n = send(control.console_fd, p, size,
                         MSG_NOSIGNAL | MSG_DONTWAIT);
        struct pollfd wait = { .fd = control.console_fd, .events = POLLOUT };
        if (n > 0) {
            p += n;
            size -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK) ||
                   poll(&wait, 1, 1000) == 0) {
            /* It is gone, or reads nothing. The control thread closes it. */
            shutdown(control.console_fd, SHUT_RDWR);
            break;
        }
    }
    pthread_mutex_unlock(&control.lock);
}

static void console_open(int fd)
{
    char old[REPLAY];
    pthread_mutex_lock(&control.lock);
    if (control.log_fd >= 0) {
        off_t from = control.log_size > sizeof old
                         ? (off_t)(control.log_size - sizeof old) : 0;
        ssize_t n = pread(control.log_fd, old, sizeof old, from);
        if (n > 0 && !write_all(fd, old, (size_t)n)) {
            /* It is gone already, which the control thread will notice. */
        }
    }
    control.console_fd = fd;
    pthread_mutex_unlock(&control.lock);
}

static void console_close(void)
{
    pthread_mutex_lock(&control.lock);
    if (control.console_fd >= 0)
        close(control.console_fd);
    control.console_fd = -1;
    pthread_mutex_unlock(&control.lock);
}

/* ---- Stopping the guest cleanly ------------------------------------------ */

/* Returns true if the VM ended by itself during this time. */
static bool ended_within(int milliseconds)
{
    struct pollfd end = { .fd = control.end_fd, .events = POLLIN };
    int result;
    int64_t until = now_ns() + milliseconds * 1000000ll;
    do {
        int64_t rest = (until - now_ns()) / 1000000;
        result = poll(&end, 1, rest > 0 ? (int)rest : 0);
    } while (result < 0 && errno == EINTR);
    return result > 0;
}

static uint64_t bytes_written(void)
{
    uint64_t sum = 0;
    for (unsigned i = 0; i < control.vm->disk_count; i++) {
        uint64_t in, out;
        disk_count_bytes(control.vm->disks[i], &in, &out);
        sum += out;
    }
    return sum;
}

static bool disks_are_idle(void)
{
    for (unsigned i = 0; i < control.vm->disk_count; i++)
        if (!disk_is_idle(control.vm->disks[i]))
            return false;
    return true;
}

/* Wait until the disks were quiet for a moment, at most 10 seconds. */
static bool wait_for_disks(void)
{
    uint64_t before = bytes_written();
    unsigned quiet = 0;
    for (unsigned i = 0; i < 200 && quiet < 6; i++) {
        if (ended_within(50))
            return true;
        uint64_t after = bytes_written();
        quiet = disks_are_idle() && after == before ? quiet + 1 : 0;
        before = after;
    }
    return false;
}

/*
 * Our VM has no power button. Instead, ask the Linux kernel itself: end all
 * programs, save the disks, make them read-only, and restart the computer.
 * A restart ends the VM.
 */
static void *stop_guest(void *unused)
{
    (void)unused;
    vcpu_resume();
    if (control.vm->guest == GUEST_LINUX) {
        bool asked = serial_send_sysrq(control.vm, 'e');
        if (ended_within(1000))
            return NULL;
        asked = asked && serial_send_sysrq(control.vm, 's');
        if (wait_for_disks())
            return NULL;
        asked = asked && serial_send_sysrq(control.vm, 'u');
        if (wait_for_disks())
            return NULL;
        asked = asked && serial_send_sysrq(control.vm, 'b');
        if (asked && ended_within(5000))
            return NULL;
        error_msg("the guest did not react, so it was stopped by force");
    }
    vcpu_request_stop();
    return NULL;
}

void control_set_arriving(bool arriving)
{
    __atomic_store_n(&control.arriving, arriving, __ATOMIC_SEQ_CST);
}

uint8_t *control_console_tail(size_t most, size_t *size)
{
    pthread_mutex_lock(&control.lock);
    uint64_t start = control.log_size > most ? control.log_size - most : 0;
    uint8_t *data = malloc(most);
    ssize_t n = data && control.log_fd >= 0
                    ? pread(control.log_fd, data, most, (off_t)start) : -1;
    pthread_mutex_unlock(&control.lock);
    if (n <= 0) {
        free(data);
        return NULL;
    }
    *size = (size_t)n;
    return data;
}

void control_console_restore(const void *data, size_t size)
{
    pthread_mutex_lock(&control.lock);
    if (control.log_fd >= 0 && write_all(control.log_fd, data, size))
        control.log_size += size;
    pthread_mutex_unlock(&control.lock);
}

/* ---- Saving the VM ------------------------------------------------------- */

static bool is_saving(void)
{
    return __atomic_load_n(&control.saving, __ATOMIC_SEQ_CST);
}

static void set_saving(bool saving)
{
    if (saving)
        __atomic_fetch_or(&counters->busy, COUNTERS_MOVING, __ATOMIC_RELAXED);
    else
        __atomic_fetch_and(&counters->busy, ~COUNTERS_MOVING,
                           __ATOMIC_RELAXED);
    __atomic_store_n(&control.saving, saving, __ATOMIC_SEQ_CST);
}

/* What the vmm command knows about this VM. It goes into the file too. */
static char *read_config(void)
{
    int fd = openat(control.folder_fd, CONTROL_CONFIG, O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return NULL;
    char *text = calloc(1, MOST_CONFIG + 1);
    ssize_t n = text ? read(fd, text, MOST_CONFIG) : -1;
    close(fd);
    if (n <= 0) {
        free(text);
        return NULL;
    }
    return text;
}

/* It can take seconds, so it has a thread of its own. The client waits for
 * the answer. */
static void *save_vm(void *unused)
{
    (void)unused;
    int fd = control.save.client_fd;
    int64_t start = now_ns();
    uint64_t bytes = 0;
    bool was_paused = vcpu_is_paused();

    vcpu_pause();
    const char *error = "the VM has just ended";
    if (vcpu_has_stopped()) {
        char *config = read_config();
        error = state_save(control.vm, control.save.file, !control.save.stop,
                           config, &bytes);
        free(config);
    }
    int64_t paused = (now_ns() - start) / 1000000;
    if (!error && control.save.stop)
        vcpu_request_stop();
    else if (!was_paused)
        vcpu_resume();
    if (error)
        error_msg("cannot save the VM: %s", error);
    set_saving(false);

    if (error)
        dprintf(fd, "{\"ok\": false, \"error\": \"%s\"}\n", error);
    else
        dprintf(fd, "{\"ok\": true, \"bytes\": %llu, \"paused_ms\": %lld}\n",
                (unsigned long long)bytes, (long long)paused);
    close(fd);
    return NULL;
}

/* ---- Moving the VM to another host ---------------------------------------- */

static uint64_t progress(const uint64_t *field)
{
    return __atomic_load_n(field, __ATOMIC_RELAXED);
}

static void *move_vm(void *unused)
{
    (void)unused;
    int fd = control.save.client_fd;
    char *config = read_config();
    const char *error = config ? migrate_out(control.vm, &control.migrate,
                                             config)
                               : "the configuration cannot be read";
    free(config);
    bool gave_up = !error && vcpu_was_stopped();
    if (gave_up)
        error = "the VM was stopped";
    if (error)
        error_msg("the VM was not moved: %s", error);
    /* It runs on the other host now, so this copy ends. */
    if (!error)
        control.moved = true;
    __atomic_store_n(&control.migrating, false, __ATOMIC_SEQ_CST);
    if (error)
        set_saving(false);
    if (error)
        dprintf(fd, "{\"ok\": false, \"error\": \"%s\"}\n", error);
    else
        dprintf(fd, "{\"ok\": true, \"rounds\": %llu, \"bytes\": %llu, "
                    "\"paused_us\": %llu}\n",
                (unsigned long long)progress(&migrate_progress.rounds),
                (unsigned long long)progress(&migrate_progress.sent_bytes),
                (unsigned long long)progress(&migrate_progress.paused_us));
    close(fd);
    if (control.moved)
        vcpu_request_stop();
    return NULL;
}

/* ---- Commands ------------------------------------------------------------ */

static void reply(int fd, const char *error, FILE *body, char **text)
{
    if (body)
        fclose(body);
    if (error)
        dprintf(fd, "{\"ok\": false, \"error\": \"%s\"}\n", error);
    else
        dprintf(fd, "{\"ok\": true%s}\n", text && *text ? *text : "");
    if (text)
        free(*text);
}

static long long resident_kb(void)
{
    long long pages = 0;
    FILE *f = fopen("/proc/self/statm", "re");
    if (f) {
        if (fscanf(f, "%*d %lld", &pages) != 1)
            pages = 0;
        fclose(f);
    }
    return pages * (sysconf(_SC_PAGESIZE) / 1024);
}

static void reply_status(int fd)
{
    struct vm *vm = control.vm;
    char *text = NULL;
    size_t size;
    FILE *f = open_memstream(&text, &size);
    if (!f) {
        reply(fd, "not enough memory", NULL, NULL);
        return;
    }
    bool first = false;                  /* "ok" is already there */
    json_text(f, &first, "state", control.stop_thread_running ? "stopping"
                                  : control.arriving ? "arriving"
                                  : control.moved ? "moved"
                                  : control.migrating ? "migrating"
                                  : is_saving() ? "saving"
                                  : vcpu_is_paused() ? "paused" : "running");
    json_number(f, &first, "pid", getpid());
    json_number(f, &first, "uptime_ms",
                (now_ns() - control.started) / 1000000);
    json_number(f, &first, "cpu_ms", (long long)(vcpu_time_ns() / 1000000));
    json_number(f, &first, "resident_kb", resident_kb());
    json_number(f, &first, "exits",
                (long long)__atomic_load_n(&vm->exits, __ATOMIC_RELAXED));
    if (control.migrating) {
        json_number(f, &first, "rounds",
                    (long long)progress(&migrate_progress.rounds));
        json_number(f, &first, "sent_bytes",
                    (long long)progress(&migrate_progress.sent_bytes));
        json_number(f, &first, "left_bytes",
                    (long long)progress(&migrate_progress.left_bytes));
        json_number(f, &first, "slowed_by",
                    (long long)progress(&migrate_progress.slowed_by));
    }
    uint64_t in = 0, out = 0;
    for (unsigned i = 0; i < vm->disk_count; i++) {
        uint64_t a, b;
        disk_count_bytes(vm->disks[i], &a, &b);
        in += a;
        out += b;
    }
    json_number(f, &first, "disk_read_bytes", (long long)in);
    json_number(f, &first, "disk_written_bytes", (long long)out);
    if (vm->net) {
        struct net_counters c;
        net_count(vm->net, &c);
        json_number(f, &first, "net_sent_packets", (long long)c.sent);
        json_number(f, &first, "net_sent_bytes", (long long)c.sent_bytes);
        json_number(f, &first, "net_received_packets", (long long)c.received);
        json_number(f, &first, "net_received_bytes",
                    (long long)c.received_bytes);
        json_number(f, &first, "net_dropped_packets", (long long)c.dropped);
    }
    reply(fd, NULL, f, &text);
}

static bool read_line(int fd, char *line, size_t size)
{
    size_t used = 0;
    while (used + 1 < size) {
        ssize_t n = read(fd, line + used, 1);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return false;
        if (line[used] == '\n') {
            line[used] = '\0';
            return true;
        }
        used++;
    }
    return false;
}

/* Saving and moving take long, so they have a thread of their own. It gets
 * the connection too. */
static bool start_thread(int fd, void *(*function)(void *))
{
    if (control.save_thread_running)         /* an older one, long done */
        pthread_join(control.save_thread, NULL);
    control.save.client_fd = fd;
    set_saving(true);
    control.save_thread_running =
        pthread_create(&control.save_thread, NULL, function, NULL) == 0;
    if (!control.save_thread_running) {
        set_saving(false);
        reply(fd, "cannot start a thread", NULL, NULL);
    }
    return control.save_thread_running;
}

static bool start_moving(int fd, const char *line)
{
    struct migrate_request *m = &control.migrate;
    memset(m, 0, sizeof *m);
    if (!json_get_text(line, "cluster", m->cluster, sizeof m->cluster) ||
        !json_get_text(line, "to", m->to, sizeof m->to) ||
        !json_get_number(line, "vm", &m->vm) ||
        !json_get_number(line, "pause_ms", &m->pause_ms) ||
        !json_get_number(line, "speed_mb", &m->speed_mb)) {
        reply(fd, "this is not a command", NULL, NULL);
        return false;
    }
    if (!json_get_number(line, "most_ms", &m->most_ms))
        m->most_ms = 0;
    __atomic_store_n(&control.migrating, true, __ATOMIC_SEQ_CST);
    bool started = start_thread(fd, move_vm);
    if (!started)
        __atomic_store_n(&control.migrating, false, __ATOMIC_SEQ_CST);
    return started;
}

static bool start_saving(int fd, const char *line)
{
    long long stop = 0;
    if (!json_get_text(line, "file", control.save.file,
                       sizeof control.save.file) ||
        control.save.file[0] != '/') {
        reply(fd, "the name of the file is missing", NULL, NULL);
        return false;
    }
    json_get_number(line, "stop", &stop);
    control.save.stop = stop;
    return start_thread(fd, save_vm);
}

/* Returns true if the connection must stay open: somebody else has it now. */
static bool handle_client(int fd)
{
    static char line[LINE];              /* only one thread is here */
    char command[32];
    struct timeval limit = { .tv_sec = 2 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);

    if (!read_line(fd, line, sizeof line))
        return false;
    if (!json_get_text(line, "command", command, sizeof command)) {
        reply(fd, "this is not a command", NULL, NULL);
        return false;
    }
    bool stopping = control.stop_thread_running;

    if (strcmp(command, "status") == 0) {
        reply_status(fd);
    } else if (strcmp(command, "kill") == 0) {
        migrate_cancel();
        vcpu_request_stop();
        reply(fd, NULL, NULL, NULL);
    } else if (control.arriving) {
        reply(fd, "the VM is still arriving from another host", NULL, NULL);
    } else if (strcmp(command, "console") == 0) {
        if (control.console_fd >= 0) {
            reply(fd, "another console is open", NULL, NULL);
            return false;
        }
        reply(fd, NULL, NULL, NULL);
        console_open(fd);
        return true;
    } else if (stopping) {
        reply(fd, "the VM is stopping", NULL, NULL);
    } else if (strcmp(command, "cancel-migration") == 0) {
        if (control.migrating)
            migrate_cancel();
        reply(fd, control.migrating ? NULL : "the VM is not moving", NULL,
              NULL);
    } else if (control.migrating || control.moved) {
        reply(fd, "the VM is moving to another host", NULL, NULL);
    } else if (is_saving()) {
        reply(fd, "the VM is being saved", NULL, NULL);
    } else if (strcmp(command, "snapshot") == 0) {
        return start_saving(fd, line);
    } else if (strcmp(command, "migrate") == 0) {
        return start_moving(fd, line);
    } else if (strcmp(command, "limit") == 0) {
        long long percent = 0;
        bool ok = json_get_number(line, "percent", &percent) && percent >= 1 &&
                  percent <= 100 && vcpu_set_limit((unsigned)percent) == 0;
        reply(fd, ok ? NULL : "the limit must be 1 to 100", NULL, NULL);
    } else if (strcmp(command, "pause") == 0) {
        vcpu_pause();
        reply(fd, NULL, NULL, NULL);
    } else if (strcmp(command, "resume") == 0) {
        vcpu_resume();
        reply(fd, NULL, NULL, NULL);
    } else if (strcmp(command, "stop") == 0) {
        control.stop_thread_running =
            pthread_create(&control.stop_thread, NULL, stop_guest, NULL) == 0;
        reply(fd, control.stop_thread_running ? NULL : "cannot start a thread",
              NULL, NULL);
    } else {
        reply(fd, "unknown command", NULL, NULL);
    }
    return false;
}

static void *control_thread(void *unused)
{
    (void)unused;
    uint8_t input[256];                  /* from the console, not yet given */
    size_t start = 0, count = 0;

    for (;;) {
        /* When the guest takes no input, try again a little later. */
        bool full = count > 0;
        struct pollfd fds[] = {
            { .fd = control.end_fd,                      .events = POLLIN },
            { .fd = control.listen_fd,                   .events = POLLIN },
            { .fd = full ? -1 : control.console_fd,      .events = POLLIN },
        };
        if (poll(fds, 3, full ? 20 : -1) < 0 && errno != EINTR)
            return NULL;
        if (fds[0].revents)
            return NULL;
        if (fds[2].revents) {
            ssize_t n = recv(control.console_fd, input, sizeof input,
                             MSG_DONTWAIT);
            if (n > 0) {
                start = 0;
                count = (size_t)n;
            } else if (n == 0 || (errno != EAGAIN && errno != EINTR)) {
                console_close();
            }
        }
        if (count > 0) {
            size_t given = serial_input(control.vm, input + start, count);
            start += given;
            count -= given;
        }
        if (fds[1].revents & POLLIN) {
            int fd = accept4(control.listen_fd, NULL, NULL, SOCK_CLOEXEC);
            if (fd >= 0 && !handle_client(fd))
                close(fd);
        }
    }
}

/* ---- Create and destroy -------------------------------------------------- */

int control_open(const char *folder, bool keep)
{
    control.folder_fd = open(folder, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (control.folder_fd < 0)
        return error_msg("cannot open the folder %s: %s", folder,
                         strerror(errno));
    control.lock_fd = openat(control.folder_fd, CONTROL_LOCK,
                             O_RDWR | O_CREAT | O_CLOEXEC, 0600);
    if (control.lock_fd < 0)
        return error_errno("cannot open the lock file");
    if (flock(control.lock_fd, LOCK_EX | LOCK_NB) < 0)
        return error_msg("this VM is already running");

    struct sockaddr_un address = { .sun_family = AF_UNIX };
    int length = snprintf(address.sun_path, sizeof address.sun_path, "%s/%s",
                          folder, CONTROL_SOCKET);
    if (length < 0 || (size_t)length >= sizeof address.sun_path)
        return error_msg("the path of the folder is too long: %s", folder);
    unlink(address.sun_path);            /* left over from a crash */
    unlinkat(control.folder_fd, CONTROL_RESULT, 0);
    control.listen_fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (control.listen_fd < 0 ||
        bind(control.listen_fd, (struct sockaddr *)&address,
             sizeof address) < 0 ||
        chmod(address.sun_path, 0600) < 0 || listen(control.listen_fd, 8) < 0)
        return error_errno("cannot create the control socket");
    control.end_fd = eventfd(0, EFD_CLOEXEC);
    if (control.end_fd < 0)
        return error_errno("eventfd");
    if (open_log(keep) < 0 || open_counters() < 0)
        return -1;
    control.active = true;
    return 0;
}

int control_start(struct vm *vm)
{
    control.vm = vm;
    control.started = now_ns();
    /* Signals must reach the vCPU thread, so block them in this one. */
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    int error = pthread_create(&control.thread, NULL, control_thread, NULL);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (error) {
        errno = error;
        return error_errno("pthread_create");
    }
    control.thread_running = true;
    return 0;
}

/* Call this when the guest no longer runs, but before the VM is destroyed. */
void control_finish(int result)
{
    if (!control.active)
        return;
    if (eventfd_write(control.end_fd, 1) < 0)
        error_errno("eventfd_write");
    if (control.thread_running)
        pthread_join(control.thread, NULL);
    if (control.stop_thread_running)
        pthread_join(control.stop_thread, NULL);
    if (control.save_thread_running)
        pthread_join(control.save_thread, NULL);
    console_close();

    int fd = openat(control.folder_fd, CONTROL_RESULT,
                    O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) {
        error_errno("cannot write the result");
        return;
    }
    bool stopped = control.stop_thread_running || vcpu_was_stopped();
    dprintf(fd, "{\"result\": \"%s\"}\n",
            control.moved ? "moved" : stopped ? "stopped" : result == 0 ? "finished" : "failed");
    close(fd);
}

void control_destroy(void)
{
    if (control.listen_fd >= 0) {
        unlinkat(control.folder_fd, CONTROL_SOCKET, 0);
        close(control.listen_fd);
    }
    if (control.log_fd >= 0)
        close(control.log_fd);
    if (control.end_fd >= 0)
        close(control.end_fd);
    if (control.folder_fd >= 0)
        close(control.folder_fd);
    if (control.lock_fd >= 0)
        close(control.lock_fd);          /* now others see that we ended */
    control.active = false;
}
