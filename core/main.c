/*
 * vmm - milestone 1: "First breath"
 *
 * Creates a virtual machine with KVM, runs a few bytes of 16-bit machine
 * code inside it, and prints what the guest writes to its serial port.
 *
 * Usage:      vmm-run [hello|invalid|outside|hang]
 * Exit code:  0 guest finished, 1 something failed, 2 wrong usage
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/kvm.h>

/* ---- Guest layout ------------------------------------------------------ */

#define RAM_SIZE        0x100000u  /* 1 MB of guest memory                  */
#define TRAP_ADDR       0x0500u    /* our handler for every CPU exception   */
#define CODE_ADDR       0x1000u    /* the guest program                     */
#define STACK_TOP       0x7000u    /* the stack grows down from here        */

#define PORT_SERIAL     0x3F8      /* guest writes text here                */
#define PORT_RESULT     0x600      /* guest reports a crash here            */

#define TIMEOUT_SECONDS 3          /* stop a guest that never finishes      */

/* ---- Guest programs, as raw machine code ------------------------------- */

static const uint8_t prog_hello[] = {
    0xBA, 0xF8, 0x03,       /* mov dx, 0x3F8     serial port                */
    0xB0, 'A',              /* mov al, 'A'                                  */
    0xEE,                   /* out dx, al        causes a VM exit           */
    0xB0, '\n',             /* mov al, newline                              */
    0xEE,                   /* out dx, al        causes a VM exit           */
    0xF4,                   /* hlt               causes a VM exit           */
};

static const uint8_t prog_invalid[] = {
    0x0F, 0x0B,             /* ud2               always an invalid opcode   */
    0xF4,                   /* hlt               never reached              */
};

static const uint8_t prog_outside[] = {
    0xB8, 0xFF, 0xFF,       /* mov ax, 0xFFFF                               */
    0x8E, 0xD8,             /* mov ds, ax                                   */
    0xA0, 0x10, 0x00,       /* mov al, [0x0010]  = address 0x100000, which  */
                            /*                   is just past the 1 MB RAM  */
    0xF4,                   /* hlt               never reached              */
};

static const uint8_t prog_hang[] = {
    0xEB, 0xFE,             /* jmp $             loops forever              */
};

/* Runs when the guest CPU raises any exception. */
static const uint8_t trap_handler[] = {
    0xBA, 0x00, 0x06,       /* mov dx, 0x600     result port                */
    0xB0, 0xFF,             /* mov al, 0xFF      "I crashed"                */
    0xEE,                   /* out dx, al                                   */
    0xF4,                   /* hlt                                          */
};

struct program {
    const char    *name;
    const uint8_t *code;
    size_t         size;
};

static const struct program programs[] = {
    { "hello",   prog_hello,   sizeof prog_hello   },
    { "invalid", prog_invalid, sizeof prog_invalid },
    { "outside", prog_outside, sizeof prog_outside },
    { "hang",    prog_hang,    sizeof prog_hang    },
};
#define PROGRAM_COUNT (sizeof programs / sizeof programs[0])

/* ---- The virtual machine ----------------------------------------------- */

struct vm {
    int             kvm_fd;     /* /dev/kvm                                 */
    int             vm_fd;      /* this virtual machine                     */
    int             vcpu_fd;    /* its one virtual CPU                      */
    uint8_t        *ram;        /* guest memory, as seen by us              */
    struct kvm_run *run;        /* page shared with KVM: why did we exit?   */
    size_t          run_size;
    unsigned long   exits;      /* VM exits handled by this program         */
};

/* Print "what: reason" and return -1, so callers can: return fail("..."); */
static int fail(const char *what)
{
    fprintf(stderr, "vmm-run: %s: %s\n", what, strerror(errno));
    return -1;
}

static void vm_destroy(struct vm *vm)
{
    if (vm->run)
        munmap(vm->run, vm->run_size);
    if (vm->vcpu_fd >= 0)
        close(vm->vcpu_fd);
    if (vm->vm_fd >= 0)
        close(vm->vm_fd);
    if (vm->ram)
        munmap(vm->ram, RAM_SIZE);
    if (vm->kvm_fd >= 0)
        close(vm->kvm_fd);
}

/* Open KVM, then create the VM, its memory and its virtual CPU. */
static int vm_create(struct vm *vm)
{
    memset(vm, 0, sizeof *vm);
    vm->kvm_fd = vm->vm_fd = vm->vcpu_fd = -1;

    vm->kvm_fd = open("/dev/kvm", O_RDWR | O_CLOEXEC);
    if (vm->kvm_fd < 0) {
        int reason = errno;
        fail("cannot open /dev/kvm");
        if (reason == ENOENT)
            fprintf(stderr, "  Turn on VT-x or AMD-V in the BIOS, then load "
                            "the kvm_intel or kvm_amd module.\n");
        else if (reason == EACCES)
            fprintf(stderr, "  Run: sudo usermod -aG kvm $USER   "
                            "then log out and in again.\n");
        return -1;
    }

    int version = ioctl(vm->kvm_fd, KVM_GET_API_VERSION, 0);
    if (version < 0)
        return fail("KVM_GET_API_VERSION");
    if (version != KVM_API_VERSION) {
        fprintf(stderr, "vmm-run: KVM API version is %d, expected %d\n",
                version, KVM_API_VERSION);
        return -1;
    }

    vm->vm_fd = ioctl(vm->kvm_fd, KVM_CREATE_VM, 0);
    if (vm->vm_fd < 0)
        return fail("KVM_CREATE_VM");

    /* Guest RAM is ordinary memory of this process. It starts as zeros. */
    void *ram = mmap(NULL, RAM_SIZE, PROT_READ | PROT_WRITE,
                     MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (ram == MAP_FAILED)
        return fail("mmap guest RAM");
    vm->ram = ram;

    /* Tell KVM: guest addresses 0 to 1 MB are backed by that memory. */
    struct kvm_userspace_memory_region region = {
        .slot            = 0,
        .guest_phys_addr = 0,
        .memory_size     = RAM_SIZE,
        .userspace_addr  = (uint64_t)(uintptr_t)vm->ram,
    };
    if (ioctl(vm->vm_fd, KVM_SET_USER_MEMORY_REGION, &region) < 0)
        return fail("KVM_SET_USER_MEMORY_REGION");

    vm->vcpu_fd = ioctl(vm->vm_fd, KVM_CREATE_VCPU, 0);
    if (vm->vcpu_fd < 0)
        return fail("KVM_CREATE_VCPU");

    int size = ioctl(vm->kvm_fd, KVM_GET_VCPU_MMAP_SIZE, 0);
    if (size < 0)
        return fail("KVM_GET_VCPU_MMAP_SIZE");
    if ((size_t)size < sizeof(struct kvm_run)) {
        fprintf(stderr, "vmm-run: the kvm_run area is too small\n");
        return -1;
    }

    void *run = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED,
                     vm->vcpu_fd, 0);
    if (run == MAP_FAILED)
        return fail("mmap kvm_run");
    vm->run = run;
    vm->run_size = (size_t)size;
    return 0;
}

/* Put the program, exception handler and exception table in guest RAM. */
static void vm_load(struct vm *vm, const struct program *prog)
{
    memcpy(vm->ram + CODE_ADDR, prog->code, prog->size);
    memcpy(vm->ram + TRAP_ADDR, trap_handler, sizeof trap_handler);

    /*
     * In 16-bit mode, address 0 holds 256 entries of 4 bytes each: offset,
     * then segment. Point them all at our handler. Without this, an
     * exception would jump to address 0 and run whatever is there.
     */
    for (unsigned i = 0; i < 256; i++) {
        const uint16_t entry[2] = { TRAP_ADDR, 0 };
        memcpy(vm->ram + i * sizeof entry, entry, sizeof entry);
    }
}

/* Set the registers so that the CPU starts at CODE_ADDR. */
static int vcpu_init(struct vm *vm)
{
    struct kvm_sregs sregs;
    if (ioctl(vm->vcpu_fd, KVM_GET_SREGS, &sregs) < 0)
        return fail("KVM_GET_SREGS");

    /* A new x86 CPU starts near the top of memory. We want segment 0. */
    sregs.cs.base     = 0;
    sregs.cs.selector = 0;
    if (ioctl(vm->vcpu_fd, KVM_SET_SREGS, &sregs) < 0)
        return fail("KVM_SET_SREGS");

    struct kvm_regs regs = {
        .rip    = CODE_ADDR,
        .rsp    = STACK_TOP,
        .rflags = 0x2,          /* bit 1 must always be set on x86 */
    };
    if (ioctl(vm->vcpu_fd, KVM_SET_REGS, &regs) < 0)
        return fail("KVM_SET_REGS");
    return 0;
}

/* ---- Debugging --------------------------------------------------------- */

static void dump_regs(struct vm *vm)
{
    struct kvm_regs  r;
    struct kvm_sregs s;

    if (ioctl(vm->vcpu_fd, KVM_GET_REGS, &r) < 0 ||
        ioctl(vm->vcpu_fd, KVM_GET_SREGS, &s) < 0) {
        fail("cannot read the registers");
        return;
    }

    fprintf(stderr,
        "---- guest registers ----\n"
        "rip %016llx  rflags %016llx\n"
        "rsp %016llx  rbp    %016llx\n"
        "rax %016llx  rbx    %016llx\n"
        "rcx %016llx  rdx    %016llx\n"
        "rsi %016llx  rdi    %016llx\n"
        "cr0 %016llx  cr2    %016llx\n"
        "cr3 %016llx  cr4    %016llx\n"
        "efer %015llx\n"
        "cs  selector %04x  base %016llx  limit %08x\n"
        "ds  selector %04x  base %016llx  limit %08x\n"
        "ss  selector %04x  base %016llx  limit %08x\n",
        r.rip, r.rflags, r.rsp, r.rbp, r.rax, r.rbx, r.rcx, r.rdx,
        r.rsi, r.rdi, s.cr0, s.cr2, s.cr3, s.cr4, s.efer,
        s.cs.selector, s.cs.base, s.cs.limit,
        s.ds.selector, s.ds.base, s.ds.limit,
        s.ss.selector, s.ss.base, s.ss.limit);
}

/* The CPU pushed IP, CS and FLAGS before entering our trap handler. */
static void report_guest_exception(struct vm *vm)
{
    struct kvm_regs r;
    uint16_t frame[2];

    if (ioctl(vm->vcpu_fd, KVM_GET_REGS, &r) == 0 &&
        r.rsp <= RAM_SIZE - sizeof frame) {
        memcpy(frame, vm->ram + r.rsp, sizeof frame);
        fprintf(stderr, "vmm-run: the guest raised a CPU exception at "
                        "%04x:%04x\n", frame[1], frame[0]);
    } else {
        fprintf(stderr, "vmm-run: the guest raised a CPU exception\n");
    }
}

/* ---- Timeout ----------------------------------------------------------- */

static struct kvm_run *volatile alarm_run;
static volatile sig_atomic_t    timed_out;

/*
 * The signal makes KVM_RUN return. Setting immediate_exit as well covers
 * the case where the signal arrives just before KVM_RUN is called.
 */
static void on_alarm(int sig)
{
    (void)sig;
    timed_out = 1;
    if (alarm_run)
        alarm_run->immediate_exit = 1;
}

static int start_timeout(struct vm *vm)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alarm;       /* no SA_RESTART: we want EINTR */
    sigemptyset(&sa.sa_mask);
    alarm_run = vm->run;
    if (sigaction(SIGALRM, &sa, NULL) < 0)
        return fail("sigaction");
    alarm(TIMEOUT_SECONDS);
    return 0;
}

static void stop_timeout(void)
{
    alarm(0);
    alarm_run = NULL;
}

/* ---- Running the guest ------------------------------------------------- */

/* Returns 0 to keep running, or -1 to stop with an error. */
static int handle_io(struct vm *vm)
{
    const struct kvm_run *run = vm->run;
    const uint8_t *data = (const uint8_t *)run + run->io.data_offset;
    size_t bytes = (size_t)run->io.size * run->io.count;

    if (run->io.direction == KVM_EXIT_IO_OUT && run->io.port == PORT_SERIAL) {
        if (fwrite(data, 1, bytes, stdout) != bytes || fflush(stdout) != 0)
            return fail("cannot write the guest's output");
        return 0;
    }

    if (run->io.direction == KVM_EXIT_IO_OUT && run->io.port == PORT_RESULT) {
        report_guest_exception(vm);
        dump_regs(vm);
        return -1;
    }

    fprintf(stderr, "vmm-run: unexpected %s port 0x%x\n",
            run->io.direction == KVM_EXIT_IO_OUT ? "write to" : "read from",
            run->io.port);
    dump_regs(vm);
    return -1;
}

/* Returns 0 when the guest halts normally, or -1 on any failure. */
static int vm_run(struct vm *vm)
{
    for (;;) {
        if (ioctl(vm->vcpu_fd, KVM_RUN, 0) < 0) {
            if (errno == EINTR && timed_out) {
                fprintf(stderr, "vmm-run: the guest did not finish within "
                                "%d seconds\n", TIMEOUT_SECONDS);
                dump_regs(vm);
                return -1;
            }
            if (errno == EINTR || errno == EAGAIN)
                continue;
            fail("KVM_RUN");
            dump_regs(vm);
            return -1;
        }

        vm->exits++;

        switch (vm->run->exit_reason) {
        case KVM_EXIT_IO:
            if (handle_io(vm) < 0)
                return -1;
            break;

        case KVM_EXIT_HLT:
            return 0;

        case KVM_EXIT_MMIO:
            fprintf(stderr, "vmm-run: the guest tried to %s address 0x%llx, "
                            "outside its memory\n",
                    vm->run->mmio.is_write ? "write to" : "read from",
                    vm->run->mmio.phys_addr);
            dump_regs(vm);
            return -1;

        case KVM_EXIT_SHUTDOWN:
            fprintf(stderr, "vmm-run: the guest crashed (triple fault)\n");
            dump_regs(vm);
            return -1;

        case KVM_EXIT_FAIL_ENTRY:
            fprintf(stderr, "vmm-run: the CPU refused to start the guest, "
                            "hardware reason 0x%llx\n",
                    vm->run->fail_entry.hardware_entry_failure_reason);
            dump_regs(vm);
            return -1;

        case KVM_EXIT_INTERNAL_ERROR:
            fprintf(stderr, "vmm-run: KVM internal error %u\n",
                    vm->run->internal.suberror);
            dump_regs(vm);
            return -1;

        default:
            fprintf(stderr, "vmm-run: unexpected exit reason %u\n",
                    vm->run->exit_reason);
            dump_regs(vm);
            return -1;
        }
    }
}

/* ---- Entry point ------------------------------------------------------- */

static const struct program *find_program(const char *name)
{
    for (size_t i = 0; i < PROGRAM_COUNT; i++)
        if (strcmp(programs[i].name, name) == 0)
            return &programs[i];
    return NULL;
}

int main(int argc, char **argv)
{
    const struct program *prog = find_program(argc > 1 ? argv[1] : "hello");
    if (argc > 2 || !prog) {
        fprintf(stderr, "usage: %s [hello|invalid|outside|hang]\n", argv[0]);
        return 2;
    }

    struct vm vm;
    int result = vm_create(&vm);
    if (result == 0) {
        vm_load(&vm, prog);
        result = vcpu_init(&vm);
    }
    if (result == 0)
        result = start_timeout(&vm);
    if (result == 0) {
        result = vm_run(&vm);
        stop_timeout();
        fprintf(stderr, "vmm-run: %s after %lu VM exits\n",
                result == 0 ? "guest finished" : "guest stopped", vm.exits);
    }

    vm_destroy(&vm);
    return result == 0 ? 0 : 1;
}
