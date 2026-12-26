/* Where each part of the test OS goes in guest memory. */
OUTPUT_FORMAT("elf64-x86-64")
ENTRY(_start)

PHDRS
{
    code PT_LOAD FLAGS(5);      /* read, execute */
    ro   PT_LOAD FLAGS(4);      /* read          */
    data PT_LOAD FLAGS(6);      /* read, write   */
}

SECTIONS
{
    . = 0x100000;                            /* GUEST_KERNEL_ADDR */

    .text : {
        _text_start = .;
        *(.head)
        *(.text .text.*)
        . = ALIGN(4096);
        _text_end = .;
    } :code

    .rodata : {
        *(.rodata .rodata.*)
        . = ALIGN(4096);
        _rodata_end = .;
    } :ro

    .data : {
        *(.data .data.*)
        . = ALIGN(16);
        _data_end = .;
    } :data

    .bss : {
        _bss_start = .;
        *(.bss.stack)
        *(.bss .bss.* COMMON)
        . = ALIGN(4096);
        _memory_end = .;
    } :data

    _file_size = _data_end - _text_start;

    /DISCARD/ : { *(.comment) *(.note .note.*) *(.eh_frame) }
}

ASSERT(_memory_end <= 0x400000, "the test OS must end below 4 MB")
