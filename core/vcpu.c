/* Running the guest and handling every VM exit. */
#define _GNU_SOURCE
#include "vm.h"
#include "control.h"
#include "virtio.h"
#include "vmm_abi.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#define PORT_KEYBOARD   0x64     /* keyboard controller: command, status */
#define PORT_PCI        0xCF8    /* selects a PCI register, 0xCFC reads it */
#define KEYBOARD_RESET  0xFE     /* command: restart the computer         */

enum action { KEEP_RUNNING, GUEST_PASSED, GUEST_FAILED };

/* ---- Debugging ----------------------------------------------------------- */

/* On AMD, KVM resets the CPU after a triple fault, so the values printed
 * then describe a freshly reset CPU and not the moment of the crash. */
void vcpu_dump(struct vm *vm)
{
    struct kvm_regs  r;
    struct kvm_sregs s;

    if (ioctl(vm->vcpu_fd, KVM_GET_REGS, &r) < 0 ||
        ioctl(vm->vcpu_fd, KVM_GET_SREGS, &s) < 0) {
        error_errno("cannot read the registers");
        return;
    }

    fprintf(stderr,
        "---- guest registers ----\n"
        "rip %016llx  rflags %016llx\n"
        "rsp %016llx  rbp    %016llx\n"
        "rax %016llx  rbx    %016llx\n"
        "rcx %016llx  rdx    %016llx\n"
        "rsi %016llx  rdi    %016llx\n"
        "r8  %016llx  r9     %016llx\n"
        "r10 %016llx  r11    %016llx\n"
        "r12 %016llx  r13    %016llx\n"
        "r14 %016llx  r15    %016llx\n"
        "cr0 %016llx  cr2    %016llx\n"
        "cr3 %016llx  cr4    %016llx\n"
        "efer %015llx\n"
        "cs  selector %04x  base %016llx  limit %08x\n"
        "ds  selector %04x  base %016llx  limit %08x\n"
        "ss  selector %04x  base %016llx  limit %08x\n"
        "gdt base %016llx  limit %04x\n"
        "idt base %016llx  limit %04x\n",
        r.rip, r.rflags, r.rsp, r.rbp, r.rax, r.rbx, r.rcx, r.rdx,
        r.rsi, r.rdi, r.r8, r.r9, r.r10, r.r11, r.r12, r.r13, r.r14, r.r15,
        s.cr0, s.cr2, s.cr3, s.cr4, s.efer,
        s.cs.selector, s.cs.base, s.cs.limit,
        s.ds.selector, s.ds.base, s.ds.limit,
        s.ss.selector, s.ss.base, s.ss.limit,
        s.gdt.base, s.gdt.limit, s.idt.base, s.idt.limit);
}

/* ---- Interrupting the guest from outside --------------------------------- */

static struct kvm_run *volatile active_run;
static pthread_t                active_thread;
static int                      wake_fd = -1;    /* ends our own waiting */

static volatile sig_atomic_t    timed_out, stop_requested;
static bool                     pause_requested;  /* these two are atomic */
static bool                     paused;
static pthread_mutex_t          pause_lock = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t           pause_changed = PTHREAD_COND_INITIALIZER;

/*
 * A signal makes KVM_RUN return. Setting immediate_exit as well covers the
 * case where the signal arrives just before KVM_RUN is called.
 */
static void on_signal(int sig)
{
    int saved = errno;
    if (sig == SIGALRM)
        timed_out = 1;
    else if (sig != SIGUSR1 && sig != SIGUSR2)
        stop_requested = 1;
    if (active_run)
        active_run->immediate_exit = 1;
    uint64_t one = 1;
    if (write(wake_fd, &one, sizeof one) < 0) {
        /* It is already full, so the thread will wake up anyway. */
    }
    errno = saved;
}

void vcpu_request_stop(void)
{
    stop_requested = 1;
    pthread_kill(active_thread, SIGUSR1);
}

bool vcpu_was_stopped(void)
{
    return stop_requested;
}

void vcpu_pause(void)
{
    __atomic_store_n(&pause_requested, true, __ATOMIC_SEQ_CST);
    pthread_kill(active_thread, SIGUSR1);
    pthread_mutex_lock(&pause_lock);
    while (!paused && active_run && !stop_requested)
        pthread_cond_wait(&pause_changed, &pause_lock);
    pthread_mutex_unlock(&pause_lock);
}

/* A VM that was paused arrives paused. The first signal stops it. */
void vcpu_start_paused(void)
{
    __atomic_store_n(&pause_requested, true, __ATOMIC_SEQ_CST);
    active_run->immediate_exit = 1;
}

void vcpu_resume(void)
{
    __atomic_store_n(&pause_requested, false, __ATOMIC_SEQ_CST);
    pthread_kill(active_thread, SIGUSR1);
}

bool vcpu_is_paused(void)
{
    return __atomic_load_n(&pause_requested, __ATOMIC_SEQ_CST);
}

bool vcpu_has_stopped(void)
{
    pthread_mutex_lock(&pause_lock);
    bool result = paused && active_run && !stop_requested;
    pthread_mutex_unlock(&pause_lock);
    return result;
}

static void count_state(uint32_t bit, bool on)
{
    if (on)
        __atomic_fetch_or(&counters->busy, bit, __ATOMIC_RELAXED);
    else
        __atomic_fetch_and(&counters->busy, ~bit, __ATOMIC_RELAXED);
}

static void set_paused(bool value)
{
    count_state(COUNTERS_PAUSED, value);
    pthread_mutex_lock(&pause_lock);
    paused = value;
    pthread_cond_broadcast(&pause_changed);
    pthread_mutex_unlock(&pause_lock);
}

/* Sleep until a signal arrives, or until the time is over (-1: never). */
static void wait_for_signal(int milliseconds)
{
    struct pollfd wake = { .fd = wake_fd, .events = POLLIN };
    eventfd_t count;
    if (poll(&wake, 1, milliseconds) > 0)
        eventfd_read(wake_fd, &count);
}

static void wait_while_paused(struct vm *vm)
{
    set_paused(true);
    while (vcpu_is_paused() && !stop_requested && !timed_out)
        wait_for_signal(-1);
    set_paused(false);
    /* Tell Linux not to be surprised about the lost time. Not every guest
     * uses the KVM clock, so this may fail. */
    ioctl(vm->vcpu_fd, KVM_KVMCLOCK_CTRL, 0);
}

/* ---- Limiting CPU time --------------------------------------------------- */

/*
 * Time is divided into periods. In each one, the guest may run for its share
 * and then has to wait for the next. A timer that counts only the CPU time
 * of this thread interrupts the guest when its share is used up. If it comes
 * a little late, the next period gets that much less.
 */
#define PERIOD_NS 50000000ll

static struct {
    int64_t share;                       /* CPU time per period, 0: no limit */
    int64_t left;                        /* of this period, may be negative  */
    int64_t used;                        /* CPU time when we last looked     */
    int64_t period_end;
    timer_t timer;
} limit;
static clockid_t cpu_clock;              /* CPU time of the vCPU thread      */

static int64_t  own_share;               /* what the user asked for, atomic  */
static int64_t  slowed_to;               /* a share, atomic. 0: not slowed   */

static int64_t read_clock(clockid_t clock)
{
    struct timespec t = { 0, 0 };
    clock_gettime(clock, &t);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

uint64_t vcpu_time_ns(void)
{
    return (uint64_t)read_clock(cpu_clock);
}

static int limit_create(unsigned percent)
{
    struct sigevent event;
    memset(&event, 0, sizeof event);
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_signo = SIGUSR2;
    event._sigev_un._tid = (pid_t)syscall(SYS_gettid);
    if (timer_create(CLOCK_THREAD_CPUTIME_ID, &event, &limit.timer) < 0)
        return error_errno("timer_create");
    if (percent > 0 && percent < 100) {
        own_share = PERIOD_NS * percent / 100;
        counters->cpu_percent = percent;
    }
    counters->cpu_thread = (int32_t)event._sigev_un._tid;
    limit.share = limit.left = own_share;
    return 0;
}

static void limit_update(void)
{
    int64_t used = read_clock(CLOCK_THREAD_CPUTIME_ID);
    int64_t now = read_clock(CLOCK_MONOTONIC);
    limit.left -= used - limit.used;
    limit.used = used;
    if (now >= limit.period_end) {
        int64_t periods = (now - limit.period_end) / PERIOD_NS + 1;
        limit.period_end += periods * PERIOD_NS;
        limit.left += periods * limit.share;
        if (limit.left > limit.share)    /* unused time is not saved up */
            limit.left = limit.share;
    }
}

/* Called after each signal: wait if the share is used up. */
static void limit_apply(void)
{
    int64_t slower = __atomic_load_n(&slowed_to, __ATOMIC_SEQ_CST);
    int64_t own = __atomic_load_n(&own_share, __ATOMIC_SEQ_CST), share = own;
    if (slower > 0 && (own == 0 || slower < own))
        share = slower;
    if (limit.share == 0 && share > 0) {     /* it starts now */
        limit.left = share;
        limit.used = read_clock(CLOCK_THREAD_CPUTIME_ID);
        limit.period_end = read_clock(CLOCK_MONOTONIC) + PERIOD_NS;
    }
    if (limit.share > 0 && share == 0) {
        static const struct itimerspec never;
        timer_settime(limit.timer, 0, &never, NULL);
    }
    limit.share = share;
    if (limit.share == 0)
        return;
    limit_update();
    while (limit.left <= 0 && !stop_requested && !timed_out &&
           !vcpu_is_paused()) {
        int64_t rest = limit.period_end - read_clock(CLOCK_MONOTONIC);
        if (rest > 0) {
            wait_for_signal((int)(rest / 1000000) + 1);
            count_add(&counters->held_ns, (uint64_t)
                      (read_clock(CLOCK_MONOTONIC) - limit.period_end + rest));
        }
        limit_update();
    }
    int64_t left = limit.left > 0 ? limit.left : 1;
    struct itimerspec when = { .it_value = { 0, left } };
    if (timer_settime(limit.timer, 0, &when, NULL) < 0)
        error_errno("timer_settime");
}

/* When memory changes faster than it can be sent to another host, the guest
 * has to become slower for a moment. Slower than it is, not than the CPU: a
 * guest can change 100 MB per second with 3% of a CPU. */
void vcpu_slow_down(unsigned percent, unsigned used)
{
    int64_t share = 0;
    used = used < 10 ? 10 : used > 1000 ? 1000 : used;
    if (percent > 0)
        share = PERIOD_NS * used / 1000 * (100 - percent) / 100;
    __atomic_store_n(&slowed_to, share, __ATOMIC_SEQ_CST);
    pthread_kill(active_thread, SIGUSR1);
}

/* The user's own limit can change while the VM runs. */
int vcpu_set_limit(unsigned percent)
{
    if (percent < 1 || percent > 100)
        return -1;
    __atomic_store_n(&own_share, percent == 100 ? 0 : PERIOD_NS * percent / 100,
                     __ATOMIC_SEQ_CST);
    counters->cpu_percent = percent == 100 ? 0 : percent;
    pthread_kill(active_thread, SIGUSR1);
    return 0;
}

/* ---- Preparing ----------------------------------------------------------- */

/* Afterwards, other threads may control the guest. */
int vcpu_prepare(struct vm *vm, unsigned cpu_percent)
{
    static const int signals[] = { SIGALRM, SIGUSR1, SIGUSR2, SIGINT, SIGTERM,
                                   SIGHUP };
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;           /* no SA_RESTART: we want EINTR */
    sigemptyset(&sa.sa_mask);

    wake_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wake_fd < 0)
        return error_errno("eventfd");
    active_run = vm->run;
    active_thread = pthread_self();
    int error = pthread_getcpuclockid(active_thread, &cpu_clock);
    if (error) {
        errno = error;
        return error_errno("pthread_getcpuclockid");
    }
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; i++)
        if (sigaction(signals[i], &sa, NULL) < 0)
            return error_errno("sigaction");
    signal(SIGPIPE, SIG_IGN);            /* a closed console is no problem */
    return limit_create(cpu_percent);
}

/* ---- Hypercalls ---------------------------------------------------------- */

static enum action handle_hypercall(struct vm *vm, uint32_t address)
{
    struct vmm_hypercall *shared =
        vm_guest_ptr(vm, address, sizeof(struct vmm_hypercall));
    if (!shared) {
        error_msg("hypercall request at 0x%x is outside guest memory", address);
        return GUEST_FAILED;
    }

    /* Copy once, then use only the copy: the guest may change the original. */
    struct vmm_hypercall call;
    memcpy(&call, shared, sizeof call);
    int64_t result;

    switch (call.number) {
    case HC_VERSION:
        result = HC_INTERFACE;
        break;

    case HC_TIME_NS: {
        struct timespec now;
        clock_gettime(CLOCK_MONOTONIC, &now);
        result = (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
        break;
    }

    case HC_PRINT: {
        uint64_t length = call.arg[1];
        const void *text = vm_guest_ptr(vm, call.arg[0], length);
        if (length > HC_PRINT_MAX)
            result = HC_ERR_BAD_ARGUMENT;
        else if (!text)
            result = HC_ERR_BAD_ADDRESS;
        else if (serial_print(text, length) < 0)
            return GUEST_FAILED;
        else
            result = (int64_t)length;
        break;
    }

    default:
        result = HC_ERR_UNKNOWN;
        break;
    }

    memcpy((uint8_t *)shared + offsetof(struct vmm_hypercall, result),
           &result, sizeof result);
    vm_wrote(vm, shared, sizeof *shared);
    return KEEP_RUNNING;
}

/* ---- I/O ports ----------------------------------------------------------- */

static enum action handle_result(struct vm *vm, uint8_t code)
{
    if (vm->guest == GUEST_DEMO) {   /* demos only report exceptions */
        demo_report_exception(vm);
        vcpu_dump(vm);
        return GUEST_FAILED;
    }
    if (code == RESULT_PASS)
        return GUEST_PASSED;
    if (code == RESULT_CRASH)
        error_msg("the guest OS reported a crash");
    else
        error_msg("the guest reported failure, code %u", code);
    return GUEST_FAILED;
}

static enum action handle_serial(struct vm *vm, unsigned reg, uint8_t *data,
                                 size_t size, uint32_t count, bool out)
{
    if (size != 1) {                 /* the chip knows only single bytes */
        if (!out)
            memset(data, 0xFF, size * count);
        return KEEP_RUNNING;
    }
    for (uint32_t i = 0; i < count; i++) {
        if (!out)
            data[i] = serial_read(vm, reg);
        else if (serial_write(vm, reg, data[i]) < 0)
            return GUEST_FAILED;
    }
    return KEEP_RUNNING;
}

/*
 * We have no PCI devices. But Linux reports an error if there is not even a
 * bus, so show it one that is empty except for the bridge to the CPU. The
 * bridge has only a name and a type, and nothing in it can be changed.
 */
static bool handle_pci(struct vm *vm, unsigned port, uint8_t *data,
                       size_t bytes, bool out)
{
    if (port < PORT_PCI || port + bytes > PORT_PCI + 8 || bytes > 4)
        return false;
    if (port == PORT_PCI && bytes == 4) {
        if (out)
            memcpy(&vm->pci_address, data, 4);
        else
            memcpy(data, &vm->pci_address, 4);
        return true;
    }
    if (out)
        return true;
    memset(data, 0xFF, bytes);
    uint32_t address = vm->pci_address;
    if (port >= PORT_PCI + 4 && port + bytes <= PORT_PCI + 8 &&
        (address & 0xFFFFFF00u) == 0x80000000u) {     /* bus, device 0 */
        uint32_t value = 0;
        if ((address & 0xFC) == 0x00)
            value = 0x00081B36;              /* a generic host bridge */
        else if ((address & 0xFC) == 0x08)
            value = 0x06000000;              /* type: host bridge     */
        memcpy(data, (uint8_t *)&value + (port - PORT_PCI - 4), bytes);
    }
    return true;
}

/*
 * Linux looks for devices that a normal PC has. On a real machine, an empty
 * address answers with all bits set, and writes to it are lost.
 */
static enum action handle_linux_port(struct vm *vm, unsigned port,
                                     uint8_t *data, size_t bytes, bool out)
{
    if (handle_pci(vm, port, data, bytes, out))
        return KEEP_RUNNING;
    if (port == PORT_KEYBOARD) {
        if (out && data[0] == KEYBOARD_RESET)
            return GUEST_PASSED;     /* how Linux restarts the computer */
        if (!out)
            memset(data, 0, bytes);  /* "ready for a command" */
        return KEEP_RUNNING;
    }
    if (!out)
        memset(data, 0xFF, bytes);
    return KEEP_RUNNING;
}

static enum action handle_io(struct vm *vm)
{
    struct kvm_run *run = vm->run;
    uint8_t *data = (uint8_t *)run + run->io.data_offset;
    size_t bytes = (size_t)run->io.size * run->io.count;
    unsigned port = run->io.port;
    bool out = run->io.direction == KVM_EXIT_IO_OUT;

    if (port >= PORT_SERIAL && port < PORT_SERIAL + 8)
        return handle_serial(vm, port - PORT_SERIAL, data, run->io.size,
                             run->io.count, out);
    if (vm->guest == GUEST_LINUX)
        return handle_linux_port(vm, port, data, bytes, out);

    if (port == PORT_RESULT && out && bytes == 1)
        return handle_result(vm, data[0]);

    if (port == PORT_HYPERCALL && out && bytes == sizeof(uint32_t)) {
        uint32_t address;
        memcpy(&address, data, sizeof address);
        return handle_hypercall(vm, address);
    }

    error_msg("unexpected %s port 0x%x", out ? "write to" : "read from", port);
    vcpu_dump(vm);
    return GUEST_FAILED;
}

/* ---- Memory-mapped devices ----------------------------------------------- */

static bool handle_device(struct vm *vm, uint64_t address, uint8_t *data,
                          uint32_t size, bool is_write)
{
    if (address < VIRTIO_ADDR)
        return false;
    uint64_t index = (address - VIRTIO_ADDR) / VIRTIO_STEP;
    if (index >= vm->device_count)
        return false;
    virtio_access(vm->devices[index], address % VIRTIO_STEP, data,
                  size, is_write);
    return true;
}

/* ---- The main loop ------------------------------------------------------- */

static enum action handle_exit(struct vm *vm)
{
    struct kvm_run *run = vm->run;

    switch (run->exit_reason) {
    case KVM_EXIT_IO:
        return handle_io(vm);

    case KVM_EXIT_HLT:               /* only without KVM's interrupt chip */
        return GUEST_PASSED;

    case KVM_EXIT_MMIO:
        if (handle_device(vm, run->mmio.phys_addr, run->mmio.data,
                          run->mmio.len, run->mmio.is_write))
            return KEEP_RUNNING;
        if (vm->guest == GUEST_LINUX) {      /* an empty address, as above */
            if (!run->mmio.is_write)
                memset(run->mmio.data, 0xFF, sizeof run->mmio.data);
            return KEEP_RUNNING;
        }
        error_msg("the guest tried to %s address 0x%llx, outside its memory",
                  run->mmio.is_write ? "write to" : "read from",
                  run->mmio.phys_addr);
        break;

    case KVM_EXIT_SHUTDOWN:
        error_msg("the guest crashed (triple fault)");
        break;

    case KVM_EXIT_FAIL_ENTRY:
        error_msg("the CPU refused to start the guest, hardware reason 0x%llx",
                  run->fail_entry.hardware_entry_failure_reason);
        break;

    case KVM_EXIT_INTERNAL_ERROR:
        error_msg("KVM internal error %u", run->internal.suberror);
        break;

    default:
        error_msg("unexpected exit reason %u", run->exit_reason);
        break;
    }
    vcpu_dump(vm);
    return GUEST_FAILED;
}

int vcpu_run(struct vm *vm, unsigned timeout_seconds)
{
    vm->tsc_khz = ioctl(vm->vcpu_fd, KVM_GET_TSC_KHZ, 0);
    enum action action = KEEP_RUNNING;

    alarm(timeout_seconds);              /* 0 means no timeout */
    if (vm->guest == GUEST_LINUX && !control_is_active() &&
        (terminal_enter_raw() < 0 || serial_start_input(vm) < 0)) {
        terminal_restore();
        return -1;
    }
    limit.period_end = read_clock(CLOCK_MONOTONIC);
    limit.used = read_clock(CLOCK_THREAD_CPUTIME_ID);
    limit_apply();

    while (action == KEEP_RUNNING) {
        if (ioctl(vm->vcpu_fd, KVM_RUN, 0) == 0) {
            vm->exits++;
            count_set(&counters->exits, vm->exits);
            action = handle_exit(vm);
            continue;
        }
        if (errno == EAGAIN)
            continue;
        if (errno != EINTR) {
            error_errno("KVM_RUN");
            vcpu_dump(vm);
            action = GUEST_FAILED;
            break;
        }
        /* First clear this, then look. A signal that arrives in between
         * sets it again, so nothing is missed. */
        vm->run->immediate_exit = 0;
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        if (vcpu_is_paused())
            wait_while_paused(vm);
        limit_apply();
        if (stop_requested) {
            terminal_restore();
            error_msg("stopped on request");
            action = GUEST_FAILED;
        } else if (timed_out) {
            terminal_restore();
            error_msg("the guest did not finish within %u seconds",
                      timeout_seconds);
            vcpu_dump(vm);
            action = GUEST_FAILED;
        }
    }

    alarm(0);
    pthread_mutex_lock(&pause_lock);
    active_run = NULL;
    pthread_cond_broadcast(&pause_changed);
    pthread_mutex_unlock(&pause_lock);
    terminal_restore();
    fprintf(stderr, "vmostafa-run: %s after %lu VM exits\n",
            action == GUEST_PASSED ? "guest finished" : "guest stopped",
            vm->exits);
    return action == GUEST_PASSED ? 0 : -1;
}
