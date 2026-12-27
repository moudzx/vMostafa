/* Saving a VM and continuing it later. See state.c. */
#ifndef STATE_H
#define STATE_H

#include "saved.h"
#include "vm.h"

/* A list of bytes that grows, to put a section together. */
struct state_buffer {
    uint8_t *data;
    size_t   size, space;
    bool     failed;                 /* not enough memory */
};
void state_put(struct state_buffer *b, const void *data, size_t size);

/* A section that was read. Taking more than there is fails. */
struct state_cursor {
    const uint8_t *data;
    size_t         left;
};
bool state_take(struct state_cursor *c, void *data, size_t size);

/*
 * Save the VM to a new file. The guest must be paused. "config" is text for
 * the vmm command, or NULL. Returns NULL, or what went wrong.
 *
 * With "copy_disks", every writable disk is copied next to the file, and the
 * VM may go on. Without, the VM must end now: its devices stay frozen, so
 * that nothing can change the disks any more.
 */
const char *state_save(struct vm *vm, const char *file, bool copy_disks,
                       const char *config, uint64_t *bytes);

/* Open a file and find out how much memory the VM needs. */
int state_open(const char *file, struct saved_reader *r, uint64_t *ram_size);
/* Then load it into a new VM that has the same devices. */
int state_load(struct vm *vm, struct saved_reader *r);

#endif
