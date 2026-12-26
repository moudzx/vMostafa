/* The 16-bit programs from milestone 1, kept as the simplest possible test. */
#include "vm.h"
#include "vmm_abi.h"

#include <string.h>
#include <sys/ioctl.h>

#define TRAP_ADDR  0x0500u     /* our handler for every CPU exception  */
#define CODE_ADDR  0x1000u     /* the program                          */
#define STACK_TOP  0x7000u     /* the stack grows down from here       */

static const uint8_t prog_hello[] = {
    0xBA, 0xF8, 0x03,          /* mov dx, 0x3F8     serial port        */
    0xB0, 'A',                 /* mov al, 'A'                          */
    0xEE,                      /* out dx, al        causes a VM exit   */
    0xB0, '\n',                /* mov al, newline                      */
    0xEE,                      /* out dx, al        causes a VM exit   */
    0xF4,                      /* hlt               causes a VM exit   */
};

static const uint8_t prog_invalid[] = {
    0x0F, 0x0B,                /* ud2               invalid opcode     */
    0xF4,                      /* hlt               never reached      */
};

static const uint8_t prog_outside[] = {
    0xB8, 0xFF, 0xFF,          /* mov ax, 0xFFFF                       */
    0x8E, 0xD8,                /* mov ds, ax                           */
    0xA0, 0x10, 0x00,          /* mov al, [0x0010]  = 0x100000, which  */
                               /*                   is just past 1 MB  */
    0xF4,                      /* hlt               never reached      */
};

static const uint8_t prog_hang[] = {
    0xEB, 0xFE,                /* jmp $             loops forever      */
};

/* Runs when the guest CPU raises any exception. */
static const uint8_t trap_handler[] = {
    0xBA, 0x00, 0x06,          /* mov dx, 0x600     result port        */
    0xB0, 0xFF,                /* mov al, 0xFF      "I crashed"        */
    0xEE,                      /* out dx, al                           */
    0xF4,                      /* hlt                                  */
};

static const struct program {
    const char    *name;
    const uint8_t *code;
    size_t         size;
} programs[] = {
    { "hello",   prog_hello,   sizeof prog_hello   },
    { "invalid", prog_invalid, sizeof prog_invalid },
    { "outside", prog_outside, sizeof prog_outside },
    { "hang",    prog_hang,    sizeof prog_hang    },
};

static const struct program *find(const char *name)
{
    for (size_t i = 0; i < sizeof programs / sizeof programs[0]; i++)
        if (strcmp(programs[i].name, name) == 0)
            return &programs[i];
    return NULL;
}

bool demo_exists(const char *name)
{
    return find(name) != NULL;
}

int demo_load(struct vm *vm, const char *name)
{
    const struct program *prog = find(name);
    if (!prog)
        return error_msg("unknown demo: %s", name);

    memcpy(vm->ram + CODE_ADDR, prog->code, prog->size);
    memcpy(vm->ram + TRAP_ADDR, trap_handler, sizeof trap_handler);

    /* In 16-bit mode, address 0 holds 256 entries: offset, then segment.
     * Point them all at our handler. */
    for (unsigned i = 0; i < 256; i++) {
        const uint16_t entry[2] = { TRAP_ADDR, 0 };
        memcpy(vm->ram + i * sizeof entry, entry, sizeof entry);
    }

    struct kvm_sregs sregs;
    if (ioctl(vm->vcpu_fd, KVM_GET_SREGS, &sregs) < 0)
        return error_errno("KVM_GET_SREGS");
    /* A new x86 CPU starts near the top of memory. We want segment 0. */
    sregs.cs.base     = 0;
    sregs.cs.selector = 0;
    if (ioctl(vm->vcpu_fd, KVM_SET_SREGS, &sregs) < 0)
        return error_errno("KVM_SET_SREGS");

    const struct kvm_regs regs = {
        .rip    = CODE_ADDR,
        .rsp    = STACK_TOP,
        .rflags = 0x2,         /* bit 1 must always be set on x86 */
    };
    if (ioctl(vm->vcpu_fd, KVM_SET_REGS, &regs) < 0)
        return error_errno("KVM_SET_REGS");
    return 0;
}

/* The CPU pushed IP, CS and FLAGS before entering our trap handler. */
void demo_report_exception(struct vm *vm)
{
    struct kvm_regs regs;
    uint16_t frame[2];
    const void *stack = NULL;

    if (ioctl(vm->vcpu_fd, KVM_GET_REGS, &regs) == 0)
        stack = vm_guest_ptr(vm, regs.rsp, sizeof frame);
    if (stack) {
        memcpy(frame, stack, sizeof frame);
        error_msg("the guest raised a CPU exception at %04x:%04x",
                  frame[1], frame[0]);
    } else {
        error_msg("the guest raised a CPU exception");
    }
}
