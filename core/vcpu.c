/* Running the guest and handling every VM exit. */
#define _GNU_SOURCE
#include "vm.h"
#include "disk.h"
#include "virtio.h"
#include "vmm_abi.h"

#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#define PORT_KEYBOARD   0x64     /* keyboard controller: command, status */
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

/* ---- Stopping the guest from outside ------------------------------------- */

static struct kvm_run *volatile active_run;
static pthread_t                active_thread;
static volatile sig_atomic_t    timed_out;
static volatile sig_atomic_t    stop_requested;

/*
 * A signal makes KVM_RUN return. Setting immediate_exit as well covers the
 * case where the signal arrives just before KVM_RUN is called.
 */
static void on_signal(int sig)
{
    if (sig == SIGALRM)
        timed_out = 1;
    else
        stop_requested = 1;
    if (active_run)
        active_run->immediate_exit = 1;
}

/* May be called from any thread while the guest runs. */
void vcpu_request_stop(void)
{
    pthread_kill(active_thread, SIGUSR1);
}

static int install_signals(struct vm *vm, unsigned timeout_seconds)
{
    static const int signals[] = { SIGALRM, SIGUSR1, SIGINT, SIGTERM, SIGHUP };
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;       /* no SA_RESTART: we want EINTR */
    sigemptyset(&sa.sa_mask);

    active_run = vm->run;
    active_thread = pthread_self();
    for (size_t i = 0; i < sizeof signals / sizeof signals[0]; i++)
        if (sigaction(signals[i], &sa, NULL) < 0)
            return error_errno("sigaction");
    alarm(timeout_seconds);          /* 0 means no timeout */
    return 0;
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
 * Linux looks for devices that a normal PC has. On a real machine, an empty
 * address answers with all bits set, and writes to it are lost.
 */
static enum action handle_linux_port(unsigned port, uint8_t *data,
                                     size_t bytes, bool out)
{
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
        return handle_linux_port(port, data, bytes, out);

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
    if (index >= vm->disk_count)
        return false;
    virtio_access(disk_device(vm->disks[index]), address % VIRTIO_STEP, data,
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
    enum action action = KEEP_RUNNING;

    if (install_signals(vm, timeout_seconds) < 0)
        return -1;
    if (vm->guest == GUEST_LINUX &&
        (terminal_enter_raw() < 0 || serial_start_input(vm) < 0)) {
        terminal_restore();
        return -1;
    }

    while (action == KEEP_RUNNING) {
        if (ioctl(vm->vcpu_fd, KVM_RUN, 0) == 0) {
            vm->exits++;
            action = handle_exit(vm);
        } else if (errno == EINTR && stop_requested) {
            terminal_restore();
            error_msg("stopped on request");
            action = GUEST_FAILED;
        } else if (errno == EINTR && timed_out) {
            terminal_restore();
            error_msg("the guest did not finish within %u seconds",
                      timeout_seconds);
            vcpu_dump(vm);
            action = GUEST_FAILED;
        } else if (errno != EINTR && errno != EAGAIN) {
            error_errno("KVM_RUN");
            vcpu_dump(vm);
            action = GUEST_FAILED;
        }
    }

    alarm(0);
    active_run = NULL;
    terminal_restore();
    fprintf(stderr, "vmm-run: %s after %lu VM exits\n",
            action == GUEST_PASSED ? "guest finished" : "guest stopped",
            vm->exits);
    return action == GUEST_PASSED ? 0 : -1;
}
