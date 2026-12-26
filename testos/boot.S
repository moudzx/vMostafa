/*
 * The first code that runs in the guest, and the entry points for every
 * interrupt. The hypervisor starts us in 64-bit mode with interrupts off
 * and RSI pointing to struct vmm_boot_info.
 */
    .code64

/* ---- Image header: must match struct vmm_image_header ------------------- */

    .section .head, "ax"
    .globl _start
_start:
    jmp     start64
    .balign 8, 0x90
    .ascii  "VMMTOS01"
    .long   1                       /* VMM_IMAGE_VERSION               */
    .long   _file_size
    .long   _memory_end
    .long   0                       /* checksum, filled in by mkimage  */

/* ---- Startup ------------------------------------------------------------- */

    .text
start64:
    cli
    cld
    leaq    boot_stack_top(%rip), %rsp
    movq    %rsi, %rbx              /* keep the boot information       */

    leaq    _bss_start(%rip), %rdi  /* C expects this memory to be 0   */
    leaq    _memory_end(%rip), %rcx
    subq    %rdi, %rcx
    xorl    %eax, %eax
    rep stosb

    movq    %rbx, %rdi
    call    kernel_main
1:  cli                             /* kernel_main never returns       */
    hlt
    jmp     1b

/* ---- Loading the segment tables ------------------------------------------ */

/* void load_gdt(const struct table_pointer *gdt); */
    .globl load_gdt
load_gdt:
    lgdt    (%rdi)
    movl    $0x10, %eax             /* our data segment                */
    movl    %eax, %ds
    movl    %eax, %es
    movl    %eax, %fs
    movl    %eax, %gs
    movl    %eax, %ss
    popq    %rdi                    /* return address                  */
    pushq   $0x08                   /* our code segment                */
    pushq   %rdi
    lretq                           /* a far return reloads CS         */

/* ---- Interrupt entry points ---------------------------------------------- */

/*
 * One small stub for each of the 256 vectors. The CPU pushes an error code
 * for some exceptions only, so the other stubs push a zero. That way the
 * stack always matches struct interrupt_frame.
 */
    .balign 16
    .globl interrupt_stubs
interrupt_stubs:
    .set    vector, 0
    .rept   256
    .balign 16
    .if (vector == 8) || (vector >= 10 && vector <= 14) || (vector == 17) || (vector == 21) || (vector == 29) || (vector == 30)
    .else
    pushq   $0
    .endif
    pushq   $vector
    jmp     interrupt_common
    .set    vector, vector + 1
    .endr

    .balign 16
interrupt_common:
    pushq   %rax
    pushq   %rbx
    pushq   %rcx
    pushq   %rdx
    pushq   %rsi
    pushq   %rdi
    pushq   %rbp
    pushq   %r8
    pushq   %r9
    pushq   %r10
    pushq   %r11
    pushq   %r12
    pushq   %r13
    pushq   %r14
    pushq   %r15
    cld
    movq    %rsp, %rdi
    call    interrupt_dispatch
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %r11
    popq    %r10
    popq    %r9
    popq    %r8
    popq    %rbp
    popq    %rdi
    popq    %rsi
    popq    %rdx
    popq    %rcx
    popq    %rbx
    popq    %rax
    addq    $16, %rsp               /* vector and error code           */
    iretq

/* ---- Stacks -------------------------------------------------------------- */

/* The guard page is left unmapped, so a stack overflow causes a fault
 * instead of silently overwriting other data. */
    .section .bss.stack, "aw", @nobits
    .balign 4096
    .globl boot_stack_guard
boot_stack_guard:
    .skip   4096
    .skip   16384
boot_stack_top:

    .section .note.GNU-stack, "", @progbits
