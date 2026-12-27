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

/* The parts of a VM, except memory and disks. "emit" gets each of them and
 * frees the buffer. The same functions serve files and live migration. */
typedef const char *state_emit(void *context, enum saved_type type,
                               struct state_buffer *b);
bool state_save_config(struct vm *vm, struct state_buffer *b);
const char *state_save_machine(struct vm *vm, state_emit *emit, void *context);

struct state_loader {
    bool     config, disks, serial;  /* already loaded */
    unsigned devices;
    uint8_t *vcpu, *platform;
    size_t   vcpu_size, platform_size;
    uint64_t away_ns;                /* the clocks of the guest go forward */
};
bool state_load_part(struct vm *vm, struct state_loader *l, uint32_t type,
                     uint8_t *data, size_t size);
int  state_load_end(struct vm *vm, struct state_loader *l);
void state_load_free(struct state_loader *l);
void state_continue(struct vm *vm);

/* Open a file and find out how much memory the VM needs. */
int state_open(const char *file, struct saved_reader *r, uint64_t *ram_size);
/* Then load it into a new VM that has the same devices. */
int state_load(struct vm *vm, struct saved_reader *r);

#endif
