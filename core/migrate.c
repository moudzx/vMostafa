/*
 * Live migration.
 *
 * All memory is sent while the guest runs. Meanwhile, the guest changes some
 * of it again, so the changed pages are sent once more, and so on. Each round
 * is shorter than the one before. When very little is left, the guest is
 * paused, and the rest follows together with the CPU and the devices.
 *
 * The dangerous moment is the change of the owner. If the connection breaks
 * just then, neither host can know what the other one does. So a third party
 * decides: the controller. For each migration it says "moved" or "cancelled"
 * exactly once, and writes that to its disk before it answers.
 *
 *   - The new host runs the VM only after the answer "moved".
 *   - The old host goes on with a VM that it has given away completely only
 *     after the answer "cancelled".
 *   - Whoever gets no answer asks again, and never guesses.
 */
#define _GNU_SOURCE
#include "migrate.h"
#include "control.h"
#include "disk.h"
#include "fault.h"
#include "json.h"
#include "secure.h"
#include "net.h"
#include "virtio.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define MOST_ROUNDS   30
#define MOST_SECONDS  600
#define STATE_MS      20                 /* for the CPU, devices and answers */
#define MOST_CONSOLE  (128u << 10)       /* old output that moves too        */
#define SAVED_CONSOLE 9                  /* a STATE that only we use         */

struct migrate_progress migrate_progress;
static bool cancelled;

static void set(uint64_t *field, uint64_t value)
{
    __atomic_store_n(field, value, __ATOMIC_RELAXED);
}

static void sleep_ms(long ms)
{
    nanosleep(&(struct timespec){ ms / 1000, (ms % 1000) * 1000000 }, NULL);
}

static int64_t time_of_day(void)
{
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

void migrate_cancel(void)
{
    __atomic_store_n(&cancelled, true, __ATOMIC_SEQ_CST);
}

/* ---- The VM leaves: memory ----------------------------------------------- */

struct leaving {
    struct vm            *vm;
    struct stream         stream;
    uint64_t             *pages;         /* one bit for each page to send */
    struct stream_pages   header;
    uint8_t              *copy;          /* of the pages in this message  */
    struct stream_range   zero[512];
    unsigned              zeros;
    uint32_t              parts;
    bool                  given_away;    /* the other host has everything */
    struct saved_disk     disks[MAX_DISKS];
    bool                  let_go;        /* of the disks and the network  */
    uint32_t              needs_tap;     /* there is only one, so give it away */
};

static uint64_t count_pages(const struct leaving *l)
{
    uint64_t count = 0;
    for (size_t i = 0; i < vm_bitmap_words(l->vm); i++)
        count += (uint64_t)__builtin_popcountll(l->pages[i]);
    return count;
}

static int send_zeros(struct leaving *l)
{
    if (l->zeros == 0)
        return 0;
    size_t size = l->zeros * sizeof l->zero[0];
    l->zeros = 0;
    return stream_send(&l->stream, STREAM_ZERO, l->zero, size);
}

static int send_copies(struct leaving *l)
{
    if (l->header.count == 0)
        return 0;
    size_t size = l->header.count * (size_t)VM_PAGE;
    int result = stream_send2(&l->stream, STREAM_PAGES, &l->header,
                              sizeof l->header, l->copy, size);
    memset(&l->header, 0, sizeof l->header);
    set(&migrate_progress.sent_bytes, l->stream.bytes);
    return result;
}

/* Send all pages whose bits are set, and clear the bits. */
static int send_memory(struct leaving *l)
{
    static const uint8_t zero[VM_PAGE];
    uint64_t left = count_pages(l);
    for (size_t word = 0; word < vm_bitmap_words(l->vm); word++) {
        while (l->pages[word]) {
            unsigned bit = (unsigned)__builtin_ctzll(l->pages[word]);
            l->pages[word] &= l->pages[word] - 1;
            uint32_t page = (uint32_t)(word * 64 + bit);
            /* The guest may change the page right now, and then the checksum
             * would be wrong. So send a copy. If it was only half changed,
             * the page is in the next round anyway. */
            uint8_t *copy = l->copy + l->header.count * (size_t)VM_PAGE;
            memcpy(copy, l->vm->ram + page * (uint64_t)VM_PAGE, VM_PAGE);
            if (memcmp(copy, zero, VM_PAGE) == 0) {
                struct stream_range *last =
                    l->zeros > 0 ? &l->zero[l->zeros - 1] : NULL;
                if (last && last->first + last->count == page) {
                    last->count++;
                } else {
                    if (l->zeros == 512 && send_zeros(l) < 0)
                        return -1;
                    l->zero[l->zeros++] = (struct stream_range){ page, 1 };
                }
            } else {
                l->header.number[l->header.count++] = page;
                if (l->header.count == STREAM_PAGES_MOST &&
                    send_copies(l) < 0)
                    return -1;
            }
            left--;
        }
        if (word % 64 == 0) {
            set(&migrate_progress.left_bytes, left * VM_PAGE);
            if (__atomic_load_n(&cancelled, __ATOMIC_SEQ_CST)) {
                snprintf(l->stream.error, sizeof l->stream.error,
                         "cancelled on request");
                return -1;
            }
        }
    }
    return send_zeros(l) < 0 ? -1 : send_copies(l);
}

/* Send memory until so little is left that the pause will be short. */
static int copy_while_running(struct leaving *l,
                              const struct migrate_request *request)
{
    int64_t begin = stream_now();
    uint64_t before = UINT64_MAX;
    unsigned not_smaller = 0, slower = 0, used = 0;
    uint64_t cpu_time = vcpu_time_ns();

    if (vm_log_changes(l->vm, true) < 0) {
        snprintf(l->stream.error, sizeof l->stream.error, "%s", error_last());
        return -1;
    }
    /* Round 0 is everything. */
    uint64_t pages = l->vm->ram_size / VM_PAGE;
    for (uint64_t p = 0; p < pages; p++)
        l->pages[p / 64] |= 1ull << (p % 64);

    for (uint32_t round = 0; ; round++) {
        int64_t start = stream_now();
        uint64_t bytes = l->stream.bytes;
        if (send_memory(l) < 0 ||
            stream_send(&l->stream, STREAM_ROUND_END, &round,
                        sizeof round) < 0 ||
            stream_expect(&l->stream, STREAM_ROUND_ACK, sizeof round) < 0)
            return -1;
        if (round == 0)
            fault_point("first-round", l->stream.fd);
        set(&migrate_progress.rounds, round + 1);
        double seconds = (double)(stream_now() - start) / 1e9 + 1e-6;
        double speed = (double)(l->stream.bytes - bytes) / seconds;

        if (vm_take_changes(l->vm, l->pages) < 0) {
            snprintf(l->stream.error, sizeof l->stream.error, "%s",
                     error_last());
            return -1;
        }
        uint64_t left = count_pages(l) * VM_PAGE;
        set(&migrate_progress.left_bytes, left);
        /* A short round says little about the speed of the network. */
        if (l->stream.speed)
            speed = (double)l->stream.speed;
        else if (speed < 1e8 && l->stream.bytes - bytes < (4u << 20))
            speed = 1e8;
        double pause = (double)left / speed * 1000 + STATE_MS;
        if (pause <= (double)request->pause_ms || vcpu_is_paused())
            return 0;

        bool give_up = round + 1 >= MOST_ROUNDS ||
                       stream_now() - begin > MOST_SECONDS * 1000000000ll;
        /* Not at least a tenth less than before? */
        not_smaller = left > before / 10 * 9 ? not_smaller + 1 : 0;
        before = left;
        if ((give_up || not_smaller >= 3) &&
            pause <= (double)request->most_ms)
            return 0;
        if (give_up) {
            snprintf(l->stream.error, sizeof l->stream.error,
                     "the VM changes its memory faster than it can be sent. "
                     "The pause would be %.0f ms. To accept that, use "
                     "--pause", pause);
            return -1;
        }
        if (not_smaller >= 3 && slower < 90) {
            if (slower == 0)                 /* until now, on average */
                used = (unsigned)((vcpu_time_ns() - cpu_time) * 1000 /
                                  (uint64_t)(stream_now() - begin + 1));
            slower = slower >= 80 ? 90 : slower + 20;
            set(&migrate_progress.slowed_by, slower);
            vcpu_slow_down(slower, used);
        }
    }
}

/* ---- The VM leaves: everything else -------------------------------------- */

static const char *send_part(void *context, enum saved_type type,
                             struct state_buffer *b)
{
    struct leaving *l = context;
    struct stream_state head = { .type = type };
    int result = b->failed ? -1
                           : stream_send2(&l->stream, STREAM_STATE, &head,
                                          sizeof head, b->data, b->size);
    if (b->failed)
        snprintf(l->stream.error, sizeof l->stream.error, "not enough memory");
    free(b->data);
    memset(b, 0, sizeof *b);
    l->parts++;
    return result < 0 ? l->stream.error : NULL;
}

/* The guest is paused. Give away everything that only one can have. */
static const char *send_rest(struct leaving *l, bool was_paused,
                             int64_t paused_at)
{
    struct vm *vm = l->vm;
    struct state_buffer b;
    const char *error;
    memset(&b, 0, sizeof b);

    for (unsigned i = 0; i < vm->device_count; i++)
        virtio_freeze(vm->devices[i]);
    for (unsigned i = 0; i < vm->disk_count; i++) {
        struct saved_disk info;
        memset(&info, 0, sizeof info);
        if (disk_describe(vm->disks[i], &info) < 0) {
            free(b.data);
            return "cannot save a disk";
        }
        state_put(&b, &info, sizeof info);
        l->disks[i] = info;
    }
    l->let_go = true;
    for (unsigned i = 0; i < vm->disk_count; i++)
        disk_unlock(vm->disks[i]);
    if (vm->net && l->needs_tap)
        net_unplug(vm->net);
    fault_point("paused", l->stream.fd);
    /* What the guest and the devices changed until the last moment */
    if (vm_take_changes(vm, l->pages) < 0 || send_memory(l) < 0) {
        free(b.data);
        return l->stream.error[0] ? l->stream.error : error_last();
    }
    fault_point("last-memory", l->stream.fd);
    if ((error = send_part(l, SAVED_DISKS, &b)) ||
        (error = state_save_machine(vm, send_part, l)))
        return error;
    b.data = control_console_tail(MOST_CONSOLE, &b.size);
    if (b.data && (error = send_part(l, SAVED_CONSOLE, &b)))
        return error;
    struct stream_end end = { .parts = l->parts, .paused = was_paused,
                              .paused_at = paused_at };
    fault_point("before-end", l->stream.fd);
    l->given_away = true;
    return stream_send(&l->stream, STREAM_STATE_END, &end, sizeof end) < 0
               ? l->stream.error : NULL;
}

/* Take everything back. The other host may still have it for a moment, until
 * it notices that it does not get the VM. */
static const char *take_back(const struct leaving *l)
{
    struct vm *vm = l->vm;
    for (unsigned i = 0; l->let_go && i < vm->disk_count; i++) {
        struct saved_disk now;
        memset(&now, 0, sizeof now);
        for (unsigned tries = 0; ; tries++) {
            error_silent(tries != 20);       /* say it once, after a second */
            int result = disk_lock(vm->disks[i]);
            error_silent(false);
            if (result == 0)
                break;
            if (vcpu_was_stopped())
                return "the VM was stopped";
            sleep_ms(50);
        }
        /* The guest remembers parts of its disk. If anybody else has changed
         * it, going on would destroy its file system. */
        if (disk_describe(vm->disks[i], &now) < 0 ||
            now.mtime_s != l->disks[i].mtime_s ||
            now.mtime_ns != l->disks[i].mtime_ns)
            return "a disk was changed by somebody else, so the VM was "
                   "stopped";
    }
    if (l->let_go && l->needs_tap && vm->net && net_is_plugged(vm->net)) {
        int result = -1;
        for (unsigned tries = 0; result < 0 && tries <= 100; tries++) {
            error_silent(tries < 100);
            result = net_plug(vm->net);
            error_silent(false);
            if (result < 0)
                sleep_ms(50);
        }
        if (result < 0)
            error_msg("the VM goes on without a network");
    }
    for (unsigned i = 0; i < vm->device_count; i++)
        virtio_thaw(vm->devices[i]);
    if (vm->net)
        net_announce(vm->net);
    return NULL;
}

/* We gave everything away and do not know what happened to it. Returns true
 * if the VM is still ours. */
static bool still_ours(const struct cluster *cluster, long long vm,
                       long long migration)
{
    static char reply[CLUSTER_REPLY];
    struct cluster_request cancel = { .op = "cancel", .vm = vm,
                                      .migration = migration };
    for (unsigned tries = 0; ; tries++) {
        char fate[16];
        if (cluster_ask(cluster, &cancel, reply, sizeof reply) == 1 &&
            json_get_text(reply, "fate", fate, sizeof fate))
            return strcmp(fate, "cancelled") == 0;
        if (vcpu_was_stopped())
            return false;                    /* the user gave up waiting */
        if (tries == 0)
            error_msg("the controller does not answer. The VM stays paused "
                      "until it does");
        sleep_ms(200);
    }
}

/* Ask the other host to take this VM. The connection then carries the
 * migration. */
static const char *say_hello(struct leaving *l, const struct cluster *cluster,
                             const char *address, long long vm,
                             long long migration, const char *config)
{
    static char line[1024];
    char *text = NULL;
    size_t size;
    long long ok = 0;
    int fd = cluster_connect(address, 5000);
    if (fd < 0)
        return "the other host does not answer";
    stream_tune(fd);
    struct secure *secure = secure_new(fd, cluster->key, false);
    int plain = secure && secure_handshake(secure) == 1
                    ? secure_socket(secure, false) : -1;
    if (plain < 0) {
        secure_free(secure);
        close(fd);
        return "the other host has another key, or another version of vmostafa";
    }
    fd = plain;
    struct timeval limit = { .tv_sec = 5 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &limit, sizeof limit);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &limit, sizeof limit);
    FILE *f = open_memstream(&text, &size);
    if (!f) {
        close(fd);
        return "not enough memory";
    }
    bool first = true;
    fputc('{', f);
    json_text(f, &first, "key", cluster->key);
    json_text(f, &first, "command", "receive");
    json_number(f, &first, "vm", vm);
    json_number(f, &first, "network",
                l->vm->net && net_is_plugged(l->vm->net) ? 2
                : l->vm->net ? 1 : 0);
    json_number(f, &first, "memory_mb",
                (long long)(l->vm->ram_size >> 20));
    json_text(f, &first, "config", config);
    fputs("}\n", f);
    bool sent = fclose(f) == 0 && cluster_send(fd, text, size) &&
                cluster_read_line(fd, line, sizeof line);
    free(text);
    if (!sent || !json_get_number(line, "ok", &ok) || !ok) {
        if (!sent || !json_get_text(line, "error", l->stream.error,
                                    sizeof l->stream.error))
            strcpy(l->stream.error, "the other host does not answer");
        close(fd);
        return l->stream.error;
    }
    if (stream_open(&l->stream, fd) < 0)
        return l->stream.error;

    struct stream_hello hello = { migration, vm, l->vm->ram_size };
    struct state_buffer b;
    memset(&b, 0, sizeof b);
    uint64_t sizes[MAX_DISKS];
    for (unsigned i = 0; i < l->vm->disk_count; i++)
        sizes[i] = disk_size(l->vm->disks[i]);
    if (!state_save_config(l->vm, &b)) {
        free(b.data);
        return "not enough memory";
    }
    if (fault_lie("cpu")) {                  /* every feature there is */
        struct kvm_cpuid_entry2 *e =
            (struct kvm_cpuid_entry2 *)(b.data + sizeof(struct saved_config));
        for (uint32_t i = 0; i < l->vm->cpuid->nent; i++)
            if (e[i].function == 7 && e[i].index == 0)
                e[i].ebx = ~0u;
    }
    fault_point("connected", fd);
    int result = stream_send(&l->stream, STREAM_HELLO, &hello, sizeof hello);
    if (result == 0)
        result = stream_send(&l->stream, STREAM_CONFIG, b.data, b.size);
    if (result == 0)
        result = stream_send(&l->stream, STREAM_DISKS, sizes,
                             l->vm->disk_count * sizeof sizes[0]);
    if (result == 0)
        result = stream_expect(&l->stream, STREAM_PREPARED,
                               sizeof l->needs_tap);
    if (result == 0)
        memcpy(&l->needs_tap, l->stream.data, sizeof l->needs_tap);
    free(b.data);
    return result < 0 ? l->stream.error : NULL;
}

/* Returns NULL if the VM runs on the other host now. */
static const char *move(struct leaving *l, const struct cluster *cluster,
                        const struct migrate_request *request,
                        long long migration)
{
    static char reply[CLUSTER_REPLY];
    const char *error = NULL;

    fault_point("prepared", l->stream.fd);
    l->stream.speed = (uint64_t)request->speed_mb * 1000000;
    if (copy_while_running(l, request) < 0)
        return l->stream.error;

    /* If the controller fails during the change of the owner, the VM has to
     * wait for it. So look first if it is there. */
    struct cluster_request ping = { .op = "ping" };
    if (cluster_ask(cluster, &ping, reply, sizeof reply) != 1)
        return "the controller does not answer";

    stream_be_patient(&l->stream, STREAM_SILENCE_SHORT);
    bool was_paused = vcpu_is_paused();
    int64_t start = stream_now(), paused_at = time_of_day();
    vcpu_pause();
    if (!vcpu_has_stopped())
        return "the VM has just ended";
    error = send_rest(l, was_paused, paused_at);
    if (!error) {
        fault_point("given-away", l->stream.fd);
        if (stream_expect(&l->stream, STREAM_READY, 0) < 0 ||
            stream_expect(&l->stream, STREAM_RUNNING, 0) < 0)
            error = l->stream.error;
    }
    set(&migrate_progress.paused_us,
        (uint64_t)(stream_now() - start) / 1000);
    if (!error)
        return NULL;
    stream_abort(&l->stream, error);
    shutdown(l->stream.fd, SHUT_RDWR);
    /* Without the last message, the other host can never start the VM. */
    if (l->given_away && !still_ours(cluster, request->vm, migration))
        return NULL;
    const char *problem = take_back(l);
    if (problem) {
        vcpu_request_stop();
        return problem;
    }
    if (!was_paused)
        vcpu_resume();
    return error;
}

const char *migrate_out(struct vm *vm, const struct migrate_request *request,
                        const char *config)
{
    static char reply[CLUSTER_REPLY], reason[256];
    static struct leaving l;             /* one at a time, and it is large */
    struct cluster cluster;
    char address[CLUSTER_ADDRESS];
    long long migration = 0;
    struct cluster_request q = { .op = "begin", .vm = request->vm,
                                 .to = request->to };

    memset(&l, 0, sizeof l);
    memset(&migrate_progress, 0, sizeof migrate_progress);
    __atomic_store_n(&cancelled, false, __ATOMIC_SEQ_CST);
    l.vm = vm;
    l.stream.fd = -1;
    fault_role("source");
    if (!cluster_load(request->cluster, &cluster))
        return "this host has no cluster. Run: vmostafa host start";
    int answer;
    for (long long again = 1; ; sleep_ms(200)) {
        answer = cluster_ask(&cluster, &q, reply, sizeof reply);
        if (answer != 0 || !json_get_number(reply, "again", &again) || !again)
            break;                           /* or it has only just started */
    }
    if (answer < 0)
        return "the controller does not answer";
    if (answer == 0 || !json_get_number(reply, "migration", &migration) ||
        !json_get_text(reply, "address", address, sizeof address))
        return json_get_text(reply, "error", reason, sizeof reason)
                   ? reason : "the controller refused";

    l.pages = calloc(vm_bitmap_words(vm), sizeof *l.pages);
    l.copy = malloc(STREAM_PAGES_MOST * (size_t)VM_PAGE);
    const char *error = "not enough memory";
    if (l.pages && l.copy)
        error = say_hello(&l, &cluster, address, request->vm, migration,
                          config);
    if (!error)
        error = move(&l, &cluster, request, migration);
    if (error) {
        /* "error" may point into the stream, which is about to go. */
        snprintf(reason, sizeof reason, "%s", error);
        error = reason;
        if (l.stream.fd >= 0 && !l.given_away)
            stream_abort(&l.stream, reason);
        /* So the next one need not wait. It makes no other difference. */
        struct cluster_request cancel = { .op = "cancel", .vm = request->vm,
                                          .migration = migration };
        cluster_ask(&cluster, &cancel, reply, sizeof reply);
        vm_log_changes(vm, false);
        vcpu_slow_down(0, 0);
        set(&migrate_progress.slowed_by, 0);
    }
    if (l.stream.data)
        stream_close(&l.stream);
    free(l.pages);
    free(l.copy);
    return error;
}

/* ---- The VM arrives ------------------------------------------------------ */

/* Tell the other host what went wrong here. */
static int refuse(struct incoming *in, const char *reason)
{
    if (reason != error_last())
        error_msg("%s", reason);
    stream_abort(&in->stream, reason);
    return -1;
}

int migrate_in_open(struct incoming *in, int fd, const char *cluster)
{
    memset(in, 0, sizeof *in);
    fault_role("destination");
    if (stream_open(&in->stream, fd) < 0)
        return error_msg("%s", in->stream.error);
    if (!cluster_load(cluster, &in->cluster))
        return refuse(in, "the settings of this host cannot be read");
    if (stream_expect(&in->stream, STREAM_HELLO, sizeof in->hello) < 0)
        return refuse(in, in->stream.error);
    memcpy(&in->hello, in->stream.data, sizeof in->hello);
    uint64_t size = in->hello.ram_size;
    if (size == 0 || size % (2u << 20) || size > VM_MOST_MEMORY)
        return refuse(in, "the VM has an impossible memory size");
    return 0;
}

static bool take_pages(struct vm *vm, const struct stream *s)
{
    struct stream_pages p;
    if (s->size < sizeof p)
        return false;
    memcpy(&p, s->data, sizeof p);
    if (p.count == 0 || p.count > STREAM_PAGES_MOST ||
        s->size != sizeof p + p.count * (size_t)VM_PAGE)
        return false;
    for (uint32_t i = 0; i < p.count; i++) {
        void *to = vm_guest_ptr(vm, p.number[i] * (uint64_t)VM_PAGE, VM_PAGE);
        if (!to)
            return false;
        memcpy(to, s->data + sizeof p + i * (size_t)VM_PAGE, VM_PAGE);
    }
    return true;
}

static bool take_zeros(struct vm *vm, const struct stream *s)
{
    static const uint8_t zero[VM_PAGE];
    struct stream_range range;
    if (s->size % sizeof range)
        return false;
    for (size_t at = 0; at < s->size; at += sizeof range) {
        memcpy(&range, s->data + at, sizeof range);
        uint8_t *to = vm_guest_ptr(vm, range.first * (uint64_t)VM_PAGE,
                                   range.count * (uint64_t)VM_PAGE);
        if (!to)
            return false;
        /* New memory is zero already. Writing would only use it up. */
        for (uint32_t i = 0; i < range.count; i++, to += VM_PAGE)
            if (memcmp(to, zero, VM_PAGE) != 0)
                memset(to, 0, VM_PAGE);
    }
    return true;
}

static bool take_state(struct incoming *in, struct vm *vm)
{
    struct stream *s = &in->stream;
    struct stream_state head;
    if (s->size < sizeof head)
        return false;
    memcpy(&head, s->data, sizeof head);
    size_t size = s->size - sizeof head;
    in->parts++;
    if (head.type == SAVED_CONSOLE) {
        control_console_restore(s->data + sizeof head, size);
        return true;
    }
    if (head.type == SAVED_CONFIG)           /* it has its own message */
        return false;
    uint8_t *copy = malloc(size + 1);
    if (!copy)
        return false;
    memcpy(copy, s->data + sizeof head, size);
    return state_load_part(vm, &in->loader, head.type, copy, size);
}

static int check_config(struct incoming *in, struct vm *vm)
{
    struct stream *s = &in->stream;
    if (stream_receive(s) < 0)
        return refuse(in, s->error);
    uint8_t *copy = s->type == STREAM_CONFIG ? malloc(s->size + 1) : NULL;
    if (!copy)
        return refuse(in, "an unexpected message arrived");
    memcpy(copy, s->data, s->size);
    if (!state_load_part(vm, &in->loader, SAVED_CONFIG, copy, s->size))
        return refuse(in, error_last());

    uint64_t sizes[MAX_DISKS];
    if (stream_expect(s, STREAM_DISKS, vm->disk_count * sizeof sizes[0]) < 0)
        return refuse(in, s->error);
    memcpy(sizes, s->data, s->size);
    for (unsigned i = 0; i < vm->disk_count; i++)
        if (sizes[i] != disk_size(vm->disks[i]))
            return refuse(in, "a disk has another size on this host");
    fault_point("arrived", s->fd);
    uint32_t needs_tap = vm->net && net_is_plugged(vm->net) &&
                         !net_has_cable(vm->net);
    if (vm->net)
        net_wait_for_link(vm->net);          /* the VM still runs there */
    return stream_send(s, STREAM_PREPARED, &needs_tap, sizeof needs_tap) < 0
               ? -1 : 0;
}

/* Take the rights to use the disks and the network. The old copy has given
 * them back, but Linux may need a moment. */
static int take_over(struct vm *vm)
{
    for (unsigned i = 0; i < vm->disk_count; i++) {
        if (disk_lock(vm->disks[i]) < 0)
            return -1;
        disk_forget_cache(vm->disks[i]);
    }
    return vm->net && net_is_plugged(vm->net) ? net_plug(vm->net) : 0;
}

int migrate_in_load(struct incoming *in, struct vm *vm)
{
    struct stream *s = &in->stream;
    if (check_config(in, vm) < 0)
        return -1;
    for (;;) {
        if (stream_receive(s) < 0)
            return refuse(in, s->error);
        if (vcpu_was_stopped())
            return refuse(in, "stopped on request");
        bool ok = false;
        if (s->type == STREAM_PAGES) {
            ok = in->parts == 0 && take_pages(vm, s);
        } else if (s->type == STREAM_ZERO) {
            ok = in->parts == 0 && take_zeros(vm, s);
        } else if (s->type == STREAM_ROUND_END && s->size == 4) {
            uint32_t round;
            memcpy(&round, s->data, sizeof round);
            ok = stream_send(s, STREAM_ROUND_ACK, &round, sizeof round) == 0;
        } else if (s->type == STREAM_STATE) {
            if (!take_state(in, vm))
                return refuse(in, error_last()[0] ? error_last()
                                                  : "a message is damaged");
            ok = true;
        } else if (s->type == STREAM_STATE_END) {
            break;
        }
        if (!ok)
            return refuse(in, "an unexpected message arrived");
    }
    struct stream_end end;
    if (s->size != sizeof end)
        return refuse(in, "a message is damaged");
    memcpy(&end, s->data, sizeof end);
    if (end.parts != in->parts)
        return refuse(in, "parts of the VM are missing");
    in->paused = end.paused;
    /* The clocks of the guest shall include the pause. But two hosts may not
     * agree about the time, so believe only a sensible value. */
    int64_t away = time_of_day() - end.paused_at;
    if (!in->paused && away > 0 && away < 10000000000)
        in->loader.away_ns = (uint64_t)away;
    if (state_load_end(vm, &in->loader) < 0 || take_over(vm) < 0)
        return refuse(in, error_last());
    fault_point("loaded", s->fd);
    return 0;
}

int migrate_in_commit(struct incoming *in, struct vm *vm)
{
    static char reply[CLUSTER_REPLY];
    struct stream *s = &in->stream;
    struct cluster_request q = { .op = "transfer", .vm = in->hello.vm,
                                 .migration = in->hello.migration };
    stream_send(s, STREAM_READY, NULL, 0);
    fault_point("asking", s->fd);
    for (bool told = false; ; sleep_ms(200)) {
        int answer = cluster_ask(&in->cluster, &q, reply, sizeof reply);
        if (answer == 1)
            break;                           /* it belongs to this host now */
        if (answer == 0)
            return refuse(in, "the migration was cancelled");
        if (vcpu_was_stopped())
            return refuse(in, "stopped on request");
        if (!told)
            error_msg("the controller does not answer. Asking again");
        told = true;
    }
    fault_point("granted", s->fd);
    vm->incoming = false;
    if (in->paused)
        vcpu_start_paused();
    state_continue(vm);
    if (vm->net)
        net_announce(vm->net);
    stream_send(s, STREAM_RUNNING, NULL, 0);
    fault_point("running", s->fd);
    return 0;
}

void migrate_in_close(struct incoming *in, bool failed)
{
    if (failed && in->stream.data)
        stream_abort(&in->stream, error_last());
    state_load_free(&in->loader);
    if (in->stream.data)
        stream_close(&in->stream);
}
