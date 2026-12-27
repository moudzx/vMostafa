/*
 * A small wrapper around io_uring, the fastest way to do file I/O on Linux:
 * requests and answers travel through queues shared with the kernel, much
 * like virtio. It uses the system calls directly, without a library.
 */
#ifndef URING_H
#define URING_H

#include <linux/io_uring.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

struct uring {
    int       fd;                        /* -1: not available */
    uint32_t *sq_tail, *sq_mask, *sq_array;
    uint32_t *cq_head, *cq_tail, *cq_mask, *cq_flags;
    struct io_uring_sqe *sqes;
    struct io_uring_cqe *cqes;
    void     *sq_map, *cq_map;
    size_t    sq_size, cq_size, sqes_size;
    unsigned  queued;                    /* prepared but not submitted */
};

int  uring_create(struct uring *u, unsigned entries, int event_fd);
void uring_destroy(struct uring *u);

/* Get the next free request, cleared. Never call this for more requests than
 * "entries" without uring_submit in between. */
struct io_uring_sqe *uring_next(struct uring *u);
int  uring_submit(struct uring *u);

/* Shall event_fd be signaled for each answer? After switching it on, look
 * once more for answers that came just before. */
void uring_signal(struct uring *u, bool on);

/* Take one answer. Returns false when there is none. */
bool uring_result(struct uring *u, uint64_t *user_data, int32_t *result);

#endif
