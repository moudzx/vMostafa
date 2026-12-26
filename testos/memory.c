/* Handing out pages of memory, and controlling how they are mapped. */
#include "kernel.h"

#define CR0_WRITE_PROTECT (1ull << 16)
#define EFER_NO_EXEC      (1ull << 11)
#define ADDRESS_MASK      0x000FFFFFFFFFF000ull
#define SMALL_PAGES_END   GUEST_KERNEL_LIMIT     /* 4 KB pages below here */

/* Set by linker.ld. Only their addresses matter. */
extern const uint8_t _text_start[], _text_end[], _rodata_end[], _memory_end[];
extern const uint8_t boot_stack_guard[];         /* boot.S */

struct free_page { struct free_page *next; };

static uint64_t ram_end;
static uint64_t next_unused;           /* everything above was never used */
static struct free_page *free_list;    /* pages that were given back      */
static uint64_t free_list_length;
static uint64_t *page_table_root;

/* ---- Allocation ---------------------------------------------------------- */

void *page_alloc(void)
{
    void *page;
    if (free_list) {
        page = free_list;
        free_list = free_list->next;
        free_list_length--;
    } else if (next_unused + PAGE_SIZE <= ram_end) {
        page = (void *)next_unused;
        next_unused += PAGE_SIZE;
    } else {
        return NULL;
    }
    return memset(page, 0, PAGE_SIZE);
}

void page_free(void *page)
{
    uintptr_t address = (uintptr_t)page;
    if (address % PAGE_SIZE || address < (uintptr_t)_memory_end ||
        address >= next_unused)
        panic("page_free: not an allocated page");
    struct free_page *entry = page;
    entry->next = free_list;
    free_list = entry;
    free_list_length++;
}

void *pages_alloc_contiguous(uint64_t count)
{
    if (count == 0 || count > (ram_end - next_unused) / PAGE_SIZE)
        return NULL;
    void *first = (void *)next_unused;
    next_unused += count * PAGE_SIZE;
    return first;
}

uint64_t memory_size(void)
{
    return ram_end;
}

uint64_t memory_free_pages(void)
{
    return (ram_end - next_unused) / PAGE_SIZE + free_list_length;
}

/* ---- Page tables --------------------------------------------------------- */

/* Return the table that an entry points to, creating it if needed. */
static uint64_t *next_table(uint64_t *entry)
{
    if (!(*entry & PAGE_PRESENT)) {
        void *table = page_alloc();
        if (!table)
            panic("no memory left for page tables");
        *entry = (uintptr_t)table | PAGE_PRESENT | PAGE_WRITE;
    } else if (*entry & PAGE_HUGE) {
        panic("this address is already part of a 2 MB page");
    }
    return (uint64_t *)(*entry & ADDRESS_MASK);
}

/* A virtual address holds four indexes of 9 bits, one for each level. */
static unsigned index_at(uint64_t virtual_addr, int level)
{
    return (virtual_addr >> (12 + 9 * level)) & 511;
}

static uint64_t *directory_entry(uint64_t virtual_addr)
{
    uint64_t *table = page_table_root;
    table = next_table(&table[index_at(virtual_addr, 3)]);
    table = next_table(&table[index_at(virtual_addr, 2)]);
    return &table[index_at(virtual_addr, 1)];
}

static uint64_t *page_entry(uint64_t virtual_addr)
{
    return &next_table(directory_entry(virtual_addr))[index_at(virtual_addr, 0)];
}

static void forget_cached(uint64_t virtual_addr)
{
    __asm__ volatile("invlpg (%0)" : : "r"(virtual_addr) : "memory");
}

void page_map(uint64_t virtual_addr, uint64_t physical, uint64_t flags)
{
    *page_entry(virtual_addr) = (physical & ADDRESS_MASK) | flags | PAGE_PRESENT;
    forget_cached(virtual_addr);
}

void page_unmap(uint64_t virtual_addr)
{
    *page_entry(virtual_addr) = 0;
    forget_cached(virtual_addr);
}

/* ---- Setup --------------------------------------------------------------- */

/* Code can be run but not changed. Data can be changed but not run. */
static uint64_t flags_for(uint64_t address)
{
    if (address >= (uintptr_t)_text_start && address < (uintptr_t)_text_end)
        return 0;
    if (address >= (uintptr_t)_text_end && address < (uintptr_t)_rodata_end)
        return PAGE_NO_EXEC;
    return PAGE_WRITE | PAGE_NO_EXEC;
}

void memory_init(uint64_t ram_size)
{
    ram_end = ram_size;
    next_unused = (uintptr_t)_memory_end;

    write_msr(MSR_EFER, read_msr(MSR_EFER) | EFER_NO_EXEC);

    page_table_root = page_alloc();
    if (!page_table_root)
        panic("no memory for page tables");

    /* Every address maps to itself. Page 0 stays unmapped, to catch use of
     * NULL, and so does the guard page below the stack. */
    for (uint64_t a = PAGE_SIZE; a < SMALL_PAGES_END; a += PAGE_SIZE)
        if (a != (uintptr_t)boot_stack_guard)
            page_map(a, a, flags_for(a));
    for (uint64_t a = SMALL_PAGES_END; a < ram_end; a += HUGE_PAGE)
        *directory_entry(a) =
            a | PAGE_PRESENT | PAGE_WRITE | PAGE_HUGE | PAGE_NO_EXEC;

    __asm__ volatile("movq %0, %%cr3" : : "r"(page_table_root) : "memory");
}
