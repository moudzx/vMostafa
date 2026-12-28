/*
 * What a VM process counts about its guest, for whoever measures it. It is a
 * file in the folder of the VM that both processes have in their memory. So
 * looking at it costs the VM nothing, and works even when a disk stands still.
 *
 * Each number has only one writer. Readers may see one number a moment
 * earlier than another, which does not matter for averages.
 */
#ifndef COUNTERS_H
#define COUNTERS_H

#include <stdint.h>

#define COUNTERS_FILE  "counters"
#define COUNTERS_MAGIC 0x314D4D56u           /* "VMM1" */
#define COUNTERS_DISKS 4
#define COUNTERS_TIMES 24

struct disk_counters {
    uint64_t requests, bytes;                /* reads and writes, finished */
    uint64_t time_ns;                        /* how long they took, added up */
    uint64_t times[COUNTERS_TIMES];          /* how many took 2^i us or less */
    uint64_t flushes, flush_ns;              /* "save everything" */
    uint64_t running;                        /* not finished yet */
    uint64_t since_ns;                       /* the last time one finished, or
                                              * the first of them started */
};
struct vm_counters {
    uint32_t magic, size;
    int32_t  pid, cpu_thread;                /* the thread that is the CPU */
    uint64_t exits;
    uint32_t cpu_percent;                    /* its limit, or 0 */
    uint32_t busy;                           /* COUNTERS_PAUSED and so on */
    uint64_t held_ns;                        /* stopped by its own limit */
    uint64_t sent, sent_bytes, received, received_bytes, dropped;
    uint64_t full;                           /* the guest takes no packets */
    struct disk_counters disks[COUNTERS_DISKS];
};
#define COUNTERS_PAUSED 1u
#define COUNTERS_MOVING 2u                   /* or being saved */

static inline void count_set(uint64_t *field, uint64_t value)
{
    __atomic_store_n(field, value, __ATOMIC_RELAXED);
}
static inline void count_add(uint64_t *field, uint64_t value)
{
    count_set(field, *field + value);        /* there is only one writer */
}
static inline uint64_t count_get(const uint64_t *field)
{
    return __atomic_load_n(field, __ATOMIC_RELAXED);
}

#endif
