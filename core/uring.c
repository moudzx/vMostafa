/* Direct use of io_uring. See uring.h and "man 7 io_uring". */
#define _GNU_SOURCE
#include "uring.h"

#include <errno.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

static void *map(int fd, size_t size, uint64_t offset)
{
    void *p = mmap(NULL, size, PROT_READ | PROT_WRITE,
                   MAP_SHARED | MAP_POPULATE, fd, (off_t)offset);
    return p == MAP_FAILED ? NULL : p;
}

/* Returns 0, or -1 when io_uring is missing or switched off. */
int uring_create(struct uring *u, unsigned entries, int event_fd)
{
    struct io_uring_params p;
    memset(&p, 0, sizeof p);
    memset(u, 0, sizeof *u);

    u->fd = (int)syscall(SYS_io_uring_setup, entries, &p);
    if (u->fd < 0) {
        u->fd = -1;
        return -1;
    }
    u->sq_size = p.sq_off.array + p.sq_entries * sizeof(uint32_t);
    u->cq_size = p.cq_off.cqes + p.cq_entries * sizeof(struct io_uring_cqe);
    u->sqes_size = p.sq_entries * sizeof(struct io_uring_sqe);
    u->sq_map = map(u->fd, u->sq_size, IORING_OFF_SQ_RING);
    u->cq_map = map(u->fd, u->cq_size, IORING_OFF_CQ_RING);
    u->sqes = map(u->fd, u->sqes_size, IORING_OFF_SQES);
    if (!u->sq_map || !u->cq_map || !u->sqes ||
        syscall(SYS_io_uring_register, u->fd, IORING_REGISTER_EVENTFD,
                &event_fd, 1) < 0) {
        uring_destroy(u);
        return -1;
    }

    char *sq = u->sq_map, *cq = u->cq_map;
    u->sq_tail  = (uint32_t *)(sq + p.sq_off.tail);
    u->sq_mask  = (uint32_t *)(sq + p.sq_off.ring_mask);
    u->sq_array = (uint32_t *)(sq + p.sq_off.array);
    u->cq_head  = (uint32_t *)(cq + p.cq_off.head);
    u->cq_tail  = (uint32_t *)(cq + p.cq_off.tail);
    u->cq_mask  = (uint32_t *)(cq + p.cq_off.ring_mask);
    u->cq_flags = p.cq_off.flags ? (uint32_t *)(cq + p.cq_off.flags) : NULL;
    u->cqes     = (struct io_uring_cqe *)(cq + p.cq_off.cqes);
    return 0;
}

void uring_destroy(struct uring *u)
{
    if (u->sqes)
        munmap(u->sqes, u->sqes_size);
    if (u->cq_map)
        munmap(u->cq_map, u->cq_size);
    if (u->sq_map)
        munmap(u->sq_map, u->sq_size);
    if (u->fd >= 0)
        close(u->fd);
    memset(u, 0, sizeof *u);
    u->fd = -1;
}

struct io_uring_sqe *uring_next(struct uring *u)
{
    uint32_t slot = (*u->sq_tail + u->queued) & *u->sq_mask;
    u->sq_array[slot] = slot;
    u->queued++;
    return memset(&u->sqes[slot], 0, sizeof u->sqes[slot]);
}

int uring_submit(struct uring *u)
{
    /* "Release": the kernel sees the requests before the new tail. */
    __atomic_store_n(u->sq_tail, *u->sq_tail + u->queued, __ATOMIC_RELEASE);
    while (u->queued > 0) {
        long n = syscall(SYS_io_uring_enter, u->fd, u->queued, 0, 0, NULL, 0);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EBUSY))
            continue;
        if (n < 0)
            return -1;
        u->queued -= (unsigned)n;
    }
    return 0;
}

void uring_signal(struct uring *u, bool on)
{
    if (!u->cq_flags)                        /* before Linux 5.8: always on */
        return;
    __atomic_store_n(u->cq_flags, on ? 0 : IORING_CQ_EVENTFD_DISABLED,
                     __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
}

bool uring_result(struct uring *u, uint64_t *user_data, int32_t *result)
{
    uint32_t head = *u->cq_head;
    if (head == __atomic_load_n(u->cq_tail, __ATOMIC_ACQUIRE))
        return false;
    const struct io_uring_cqe *answer = &u->cqes[head & *u->cq_mask];
    *user_data = answer->user_data;
    *result = answer->res;
    __atomic_store_n(u->cq_head, head + 1, __ATOMIC_RELEASE);
    return true;
}
