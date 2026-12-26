/* Text output, memory helpers and talking to the hypervisor. */
#include "kernel.h"

#include <stdarg.h>

/* The compiler may call these four by itself, so they must exist. */

void *memset(void *target, int value, size_t size)
{
    void *start = target;
    __asm__ volatile("rep stosb" : "+D"(target), "+c"(size)
                                 : "a"(value) : "memory");
    return start;
}

void *memcpy(void *target, const void *source, size_t size)
{
    void *start = target;
    __asm__ volatile("rep movsb" : "+D"(target), "+S"(source), "+c"(size)
                                 : : "memory");
    return start;
}

void *memmove(void *target, const void *source, size_t size)
{
    if ((uintptr_t)target - (uintptr_t)source >= size)
        return memcpy(target, source, size);

    /* The areas overlap: copy backwards, from the last byte. */
    uint8_t *to = (uint8_t *)target + size - 1;
    const uint8_t *from = (const uint8_t *)source + size - 1;
    __asm__ volatile("std; rep movsb; cld" : "+D"(to), "+S"(from), "+c"(size)
                                           : : "memory", "cc");
    return target;
}

int memcmp(const void *a, const void *b, size_t size)
{
    const uint8_t *x = a, *y = b;
    for (; size > 0; size--, x++, y++)
        if (*x != *y)
            return *x < *y ? -1 : 1;
    return 0;
}

bool text_equal(const char *a, const char *b)
{
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return *a == *b;
}

static uint64_t random_state = 1;

void random_seed(uint64_t seed)
{
    random_state = seed * 0x9E3779B97F4A7C15ull | 1;
}

uint64_t random(void)
{
    random_state ^= random_state << 13;
    random_state ^= random_state >> 7;
    random_state ^= random_state << 17;
    return random_state;
}

uint64_t pattern(uint64_t page, uint64_t version, uint64_t position)
{
    uint64_t x = page * 0x9E3779B97F4A7C15ull ^ version * 0xC2B2AE3D27D4EB4Full
                 ^ position;
    x ^= x >> 31;
    return x * 0x94D049BB133111EBull;
}

/* ---- Output -------------------------------------------------------------- */

static void put_char(char c)
{
    while (!(inb(PORT_SERIAL + 5) & 0x20))     /* wait until it can send */
        ;
    outb(PORT_SERIAL, (uint8_t)c);
}

static void put_text(const char *text)
{
    while (*text)
        put_char(*text++);
}

static void put_number(uint64_t value, unsigned base, int width, char padding)
{
    char digits[20];                           /* enough for 64 bits */
    int count = 0;
    do {
        digits[count++] = "0123456789abcdef"[value % base];
        value /= base;
    } while (value);
    for (int i = count; i < width; i++)
        put_char(padding);
    while (count)
        put_char(digits[--count]);
}

void print(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    for (; *format; format++) {
        if (*format != '%') {
            put_char(*format);
            continue;
        }
        format++;

        char padding = ' ';
        int width = 0;
        bool is_long = false;
        if (*format == '0') {
            padding = '0';
            format++;
        }
        while (*format >= '0' && *format <= '9')
            width = width * 10 + (*format++ - '0');
        while (*format == 'l') {
            is_long = true;
            format++;
        }

        switch (*format) {
        case 's':
            put_text(va_arg(args, const char *));
            break;
        case 'c':
            put_char((char)va_arg(args, int));
            break;
        case 'd': {
            int64_t value = is_long ? va_arg(args, long) : va_arg(args, int);
            if (value < 0)
                put_char('-');
            put_number(value < 0 ? 0 - (uint64_t)value : (uint64_t)value,
                       10, width, padding);
            break;
        }
        case 'u':
        case 'x': {
            uint64_t value = is_long ? va_arg(args, unsigned long)
                                     : va_arg(args, unsigned);
            put_number(value, *format == 'u' ? 10 : 16, width, padding);
            break;
        }
        case '%':
            put_char('%');
            break;
        case '\0':                             /* format ended after '%' */
            va_end(args);
            return;
        default:
            put_char('?');
            break;
        }
    }
    va_end(args);
}

/* ---- The hypervisor ------------------------------------------------------ */

_Noreturn void finish(uint8_t result)
{
    interrupts_off();
    outb(PORT_RESULT, result);
    for (;;)
        wait_for_interrupt();
}

_Noreturn void panic(const char *message)
{
    print("PANIC: %s\n", message);
    finish(RESULT_CRASH);
}

int64_t hypercall(uint64_t number, uint64_t a, uint64_t b, uint64_t c)
{
    /* Virtual and physical addresses are equal for all kernel memory, and
     * the kernel sits below 4 MB, so a 32-bit address is enough. */
    volatile struct vmm_hypercall request = {
        .number = number, .arg = { a, b, c }, .result = HC_ERR_UNKNOWN,
    };
    outl(PORT_HYPERCALL, (uint32_t)(uintptr_t)&request);
    return request.result;
}
