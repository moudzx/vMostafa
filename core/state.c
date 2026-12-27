/*
 * Saving a VM and continuing it later, exactly where it was.
 *
 * A guest must not notice that it was away. So everything it could look at
 * has to be saved: registers, memory, interrupts that are on their way, the
 * timers, the clock, and the state of each device.
 *
 * Nothing in a file is trusted. A damaged one is refused before the guest
 * runs. A file that was changed on purpose can only make a guest that behaves
 * strangely: every address in it is checked like those from a guest.
 */
#define _GNU_SOURCE
#include "state.h"
#include "disk.h"
#include "fault.h"
#include "virtio.h"

#include <errno.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#define PAGE             4096u
#define MOST_PAGES       256u                /* in one memory section: 1 MB  */
#define MOST_SMALL       (1u << 20)          /* bytes in any other section   */

#define MSR_TSC          0x10
#define MSR_TSC_DEADLINE 0x6E0
#define MSR_HYPERV_FIRST 0x40000000          /* belongs to another product   */
#define MSR_HYPERV_LAST  0x400001FF

/* ---- Helpers ------------------------------------------------------------- */

void state_put(struct state_buffer *b, const void *data, size_t size)
{
    if (b->failed)
        return;
    if (b->size + size > b->space) {
        size_t space = (b->size + size) * 2;
        uint8_t *bigger = realloc(b->data, space);
        if (!bigger) {
            b->failed = true;
            return;
        }
        b->data = bigger;
        b->space = space;
    }
    memcpy(b->data + b->size, data, size);
    b->size += size;
}

bool state_take(struct state_cursor *c, void *data, size_t size)
{
    if (size > c->left)
        return false;
    memcpy(data, c->data, size);
    c->data += size;
    c->left -= size;
    return true;
}

static bool is_zero_page(const uint8_t *page)
{
    return page[0] == 0 && memcmp(page, page + 1, PAGE - 1) == 0;
}

/* An error in KVM: print it here, because only we know the name. */
static bool kvm(int fd, unsigned long request, const void *argument,
                const char *name)
{
    if (ioctl(fd, request, argument) >= 0)
        return true;
    error_errno(name);
    return false;
}
#define KVM(fd, request, argument) kvm(fd, request, argument, #request)

/* ---- The virtual CPU ----------------------------------------------------- */

static bool get_msr(struct vm *vm, uint32_t index, uint64_t *value)
{
    struct { struct kvm_msrs header; struct kvm_msr_entry entry; } m = {
        .header.nmsrs = 1, .entry.index = index,
    };
    if (ioctl(vm->vcpu_fd, KVM_GET_MSRS, &m) != 1)
        return false;
    *value = m.entry.data;
    return true;
}

static bool set_msr(struct vm *vm, uint32_t index, uint64_t value)
{
    struct { struct kvm_msrs header; struct kvm_msr_entry entry; } m = {
        .header.nmsrs = 1, .entry = { .index = index, .data = value },
    };
    return ioctl(vm->vcpu_fd, KVM_SET_MSRS, &m) == 1;
}

/* KVM has a list of the registers that belong to the state of a CPU. */
static struct kvm_msr_list *list_msrs(struct vm *vm)
{
    struct kvm_msr_list probe = { .nmsrs = 0 }, *list;
    if (ioctl(vm->kvm_fd, KVM_GET_MSR_INDEX_LIST, &probe) < 0 &&
        errno != E2BIG)
        return NULL;
    list = calloc(1, sizeof *list + probe.nmsrs * sizeof list->indices[0]);
    if (!list)
        return NULL;
    list->nmsrs = probe.nmsrs;
    if (ioctl(vm->kvm_fd, KVM_GET_MSR_INDEX_LIST, list) < 0) {
        free(list);
        return NULL;
    }
    return list;
}

/* The size of the FPU and vector registers depends on the CPU. */
static size_t xsave_size(struct vm *vm)
{
    int size = ioctl(vm->vm_fd, KVM_CHECK_EXTENSION, KVM_CAP_XSAVE2);
    return size > (int)sizeof(struct kvm_xsave) ? (size_t)size
                                                : sizeof(struct kvm_xsave);
}

static bool save_vcpu(struct vm *vm, struct state_buffer *b)
{
    struct kvm_mp_state mp;
    struct kvm_regs regs;
    struct kvm_sregs sregs;
    struct kvm_xcrs xcrs;
    struct kvm_lapic_state lapic;
    struct kvm_vcpu_events events;
    struct kvm_debugregs debug;
    memset(&mp, 0, sizeof mp);
    memset(&xcrs, 0, sizeof xcrs);
    memset(&debug, 0, sizeof debug);

    /* First this one: reading it can still change other parts. */
    if (!KVM(vm->vcpu_fd, KVM_GET_MP_STATE, &mp) ||
        !KVM(vm->vcpu_fd, KVM_GET_REGS, &regs) ||
        !KVM(vm->vcpu_fd, KVM_GET_SREGS, &sregs) ||
        !KVM(vm->vcpu_fd, KVM_GET_XCRS, &xcrs) ||
        !KVM(vm->vcpu_fd, KVM_GET_LAPIC, &lapic) ||
        !KVM(vm->vcpu_fd, KVM_GET_VCPU_EVENTS, &events) ||
        !KVM(vm->vcpu_fd, KVM_GET_DEBUGREGS, &debug))
        return false;
    state_put(b, &mp, sizeof mp);
    state_put(b, &regs, sizeof regs);
    state_put(b, &sregs, sizeof sregs);
    state_put(b, &xcrs, sizeof xcrs);
    state_put(b, &lapic, sizeof lapic);
    state_put(b, &events, sizeof events);
    state_put(b, &debug, sizeof debug);

    uint32_t size = (uint32_t)xsave_size(vm);
    void *xsave = calloc(1, size);
    bool ok = xsave && (size > sizeof(struct kvm_xsave)
                            ? KVM(vm->vcpu_fd, KVM_GET_XSAVE2, xsave)
                            : KVM(vm->vcpu_fd, KVM_GET_XSAVE, xsave));
    if (ok) {
        state_put(b, &size, sizeof size);
        state_put(b, xsave, size);
    }
    free(xsave);
    if (!ok)
        return false;

    struct kvm_msr_list *list = list_msrs(vm);
    if (!list) {
        error_errno("KVM_GET_MSR_INDEX_LIST");
        return false;
    }
    struct kvm_msr_entry *entries = calloc(list->nmsrs + 1, sizeof *entries);
    uint32_t count = 0;
    for (uint32_t i = 0; entries && i < list->nmsrs; i++) {
        uint32_t index = list->indices[i];
        if (index >= MSR_HYPERV_FIRST && index <= MSR_HYPERV_LAST)
            continue;
        /* Some in the list do not exist on this CPU. */
        uint64_t value;
        if (get_msr(vm, index, &value))
            entries[count++] = (struct kvm_msr_entry){ .index = index,
                                                       .data = value };
    }
    if (entries) {
        state_put(b, &count, sizeof count);
        state_put(b, entries, count * sizeof *entries);
    }
    free(entries);
    free(list);
    return entries != NULL;
}

/*
 * Set the cycle counter of the guest. Writing the register itself is not
 * exact: if the value is close to what KVM expects, KVM assumes that we want
 * to synchronize CPUs, and keeps its own. So move the offset between the
 * counters of host and guest instead, which newer kernels allow.
 */
static bool set_tsc(struct vm *vm, uint64_t wanted)
{
    uint64_t offset, now;
    struct kvm_device_attr attribute = {
        .group = KVM_VCPU_TSC_CTRL, .attr = KVM_VCPU_TSC_OFFSET,
        .addr = (uintptr_t)&offset,
    };
    if (ioctl(vm->vcpu_fd, KVM_HAS_DEVICE_ATTR, &attribute) < 0 ||
        ioctl(vm->vcpu_fd, KVM_GET_DEVICE_ATTR, &attribute) < 0 ||
        !get_msr(vm, MSR_TSC, &now))
        return set_msr(vm, MSR_TSC, wanted);
    offset += wanted - now;
    return ioctl(vm->vcpu_fd, KVM_SET_DEVICE_ATTR, &attribute) == 0;
}

static bool load_msrs(struct vm *vm, struct state_cursor *c, uint64_t away_ns)
{
    uint32_t count;
    uint64_t tsc = 0, deadline = 0;
    if (!state_take(c, &count, sizeof count))
        return false;
    for (uint32_t i = 0; i < count; i++) {
        struct kvm_msr_entry e;
        uint64_t now;
        if (!state_take(c, &e, sizeof e))
            return false;
        if (e.index == MSR_TSC) {
            tsc = e.data;
        } else if (e.index == MSR_TSC_DEADLINE) {
            deadline = e.data;
        } else if (get_msr(vm, e.index, &now) && now == e.data) {
            continue;                /* this also covers read-only ones */
        } else if (!set_msr(vm, e.index, e.data)) {
            error_msg("this computer cannot set the CPU register 0x%x of the "
                      "guest", e.index);
            return false;
        }
    }
    /* The time that passed since the VM was saved, if it shall notice it */
    int khz = ioctl(vm->vcpu_fd, KVM_GET_TSC_KHZ, 0);
    if (khz > 0)
        tsc += away_ns * (uint64_t)khz / 1000000;
    /* The deadline is a value of the counter, so it comes last. */
    return set_tsc(vm, tsc) &&
           (deadline == 0 || set_msr(vm, MSR_TSC_DEADLINE, deadline));
}

/* The order matters. The local APIC, for example, has to come before the
 * MSRs, or a timer that is already set would be lost. */
static bool load_vcpu(struct vm *vm, struct state_cursor *c, uint64_t away_ns)
{
    struct kvm_mp_state mp;
    struct kvm_regs regs;
    struct kvm_sregs sregs;
    struct kvm_xcrs xcrs;
    struct kvm_lapic_state lapic;
    struct kvm_vcpu_events events;
    struct kvm_debugregs debug;
    uint32_t size;

    if (!state_take(c, &mp, sizeof mp) || !state_take(c, &regs, sizeof regs) ||
        !state_take(c, &sregs, sizeof sregs) ||
        !state_take(c, &xcrs, sizeof xcrs) ||
        !state_take(c, &lapic, sizeof lapic) ||
        !state_take(c, &events, sizeof events) ||
        !state_take(c, &debug, sizeof debug) ||
        !state_take(c, &size, sizeof size) || size > c->left ||
        size < sizeof(struct kvm_xsave))
        return false;
    size_t space = xsave_size(vm);
    if (size > space) {
        error_msg("the saved CPU has more vector registers than this one");
        return false;
    }
    void *xsave = calloc(1, space);
    if (!xsave || !state_take(c, xsave, size)) {
        free(xsave);
        return false;
    }
    bool ok = KVM(vm->vcpu_fd, KVM_SET_MP_STATE, &mp) &&
              KVM(vm->vcpu_fd, KVM_SET_REGS, &regs) &&
              KVM(vm->vcpu_fd, KVM_SET_SREGS, &sregs) &&
              KVM(vm->vcpu_fd, KVM_SET_XSAVE, xsave) &&
              KVM(vm->vcpu_fd, KVM_SET_XCRS, &xcrs) &&
              KVM(vm->vcpu_fd, KVM_SET_LAPIC, &lapic) &&
              load_msrs(vm, c, away_ns) &&
              KVM(vm->vcpu_fd, KVM_SET_VCPU_EVENTS, &events) &&
              KVM(vm->vcpu_fd, KVM_SET_DEBUGREGS, &debug);
    free(xsave);
    return ok;
}

/* ---- Interrupt chips, timer and clock ------------------------------------ */

#ifdef VMM_FAULTS
/* For a test: as if every line were in the middle of a pulse. */
static void raise_lines(struct kvm_irqchip *chip)
{
    if (chip->chip_id == KVM_IRQCHIP_IOAPIC)
        chip->chip.ioapic.irr = 0xFFFFFF;
    else
        chip->chip.pic.last_irr = 0xFF;
}
#else
#define raise_lines(chip) ((void)0)
#endif

/*
 * Timers and devices interrupt with a short pulse: a line goes up and down
 * again. The chips look for the moment when it goes up. If we saved them just
 * between the two, the line would stay up here, and the next pulse would not
 * be noticed. The timer of KVM would then even wait forever for an answer. So
 * all these lines start low. If one interrupt comes twice, that does no harm.
 * The serial port, which holds its line, raises it again in serial_continue.
 */
static void lower_lines(struct kvm_irqchip *chip)
{
    if (chip->chip_id != KVM_IRQCHIP_IOAPIC) {
        chip->chip.pic.last_irr = 0;
        return;
    }
    struct kvm_ioapic_state *io = &chip->chip.ioapic;
    for (unsigned i = 0; i < KVM_IOAPIC_NUM_PINS; i++)
        if (!io->redirtbl[i].fields.trig_mode)
            io->irr &= ~(1u << i);
}

static bool save_platform(struct vm *vm, struct state_buffer *b)
{
    for (uint32_t i = 0; i < KVM_NR_IRQCHIPS; i++) {
        struct kvm_irqchip chip;
        memset(&chip, 0, sizeof chip);
        chip.chip_id = i;
        if (!KVM(vm->vm_fd, KVM_GET_IRQCHIP, &chip))
            return false;
        if (fault_lie("pulse"))              /* the worst possible moment */
            raise_lines(&chip);
        state_put(b, &chip, sizeof chip);
    }
    struct kvm_pit_state2 pit;
    struct kvm_clock_data clock;
    memset(&pit, 0, sizeof pit);
    memset(&clock, 0, sizeof clock);
    if (!KVM(vm->vm_fd, KVM_GET_PIT2, &pit) ||
        !KVM(vm->vm_fd, KVM_GET_CLOCK, &clock))
        return false;
    state_put(b, &pit, sizeof pit);
    state_put(b, &clock.clock, sizeof clock.clock);
    return true;
}

/* The clock is set separately, just before the guest continues. */
static bool load_platform(struct vm *vm, struct state_cursor *c,
                          uint64_t *clock)
{
    for (uint32_t i = 0; i < KVM_NR_IRQCHIPS; i++) {
        struct kvm_irqchip chip;
        if (!state_take(c, &chip, sizeof chip) || chip.chip_id != i)
            return false;
        lower_lines(&chip);
        if (!KVM(vm->vm_fd, KVM_SET_IRQCHIP, &chip))
            return false;
    }
    struct kvm_pit_state2 pit;
    return state_take(c, &pit, sizeof pit) &&
           state_take(c, clock, sizeof *clock) &&
           KVM(vm->vm_fd, KVM_SET_PIT2, &pit);
}

/* ---- Saving -------------------------------------------------------------- */

static int write_buffer(struct saved_writer *w, enum saved_type type,
                        struct state_buffer *b)
{
    int result = -1;
    if (b->failed) {
        w->error = "not enough memory";
    } else {
        struct iovec piece = { b->data, b->size };
        result = saved_write(w, type, SAVED_REQUIRED, &piece, 1);
    }
    free(b->data);
    memset(b, 0, sizeof *b);
    return result;
}

bool state_save_config(struct vm *vm, struct state_buffer *b)
{
    struct saved_config c = {
        .ram_size = vm->ram_size, .guest = vm->guest,
        .device_count = vm->device_count, .pci_address = vm->pci_address,
        .tsc_khz = (uint32_t)ioctl(vm->vcpu_fd, KVM_GET_TSC_KHZ, 0),
        .cpuid_count = vm->cpuid->nent,
    };
    state_put(b, &c, sizeof c);
    state_put(b, vm->cpuid->entries,
              c.cpuid_count * sizeof vm->cpuid->entries[0]);
    return !b->failed;
}

const char *state_save_machine(struct vm *vm, state_emit *emit, void *context)
{
    struct state_buffer b;
    const char *error;
    memset(&b, 0, sizeof b);

    if (!save_vcpu(vm, &b)) {
        free(b.data);
        return "cannot read the state of the CPU";
    }
    if ((error = emit(context, SAVED_VCPU, &b)))
        return error;
    if (!save_platform(vm, &b)) {
        free(b.data);
        return "cannot read the state of the interrupt chips";
    }
    if ((error = emit(context, SAVED_PLATFORM, &b)))
        return error;
    serial_save(vm, &b);
    if ((error = emit(context, SAVED_SERIAL, &b)))
        return error;
    for (unsigned i = 0; i < vm->device_count; i++) {
        virtio_save(vm->devices[i], &b);
        if ((error = emit(context, SAVED_DEVICE, &b)))
            return error;
    }
    return NULL;
}

/* Pages of zeros are left out, because new memory is zero anyway. */
static int write_memory(struct vm *vm, struct saved_writer *w)
{
    uint64_t at = 0;
    while (at < vm->ram_size) {
        if (is_zero_page(vm->ram + at)) {
            at += PAGE;
            continue;
        }
        uint64_t end = at + PAGE;
        while (end < vm->ram_size && end - at < MOST_PAGES * PAGE &&
               !is_zero_page(vm->ram + end))
            end += PAGE;
        struct iovec pieces[] = { { &at, sizeof at },
                                  { vm->ram + at, end - at } };
        if (saved_write(w, SAVED_MEMORY, SAVED_REQUIRED, pieces, 2) < 0)
            return -1;
        at = end;
    }
    return 0;
}

static const char *copy_disk(struct vm *vm, unsigned index, const char *file,
                             struct saved_disk *info, unsigned *copies)
{
    char path[PATH_MAX];
    saved_disk_path(file, index, path, sizeof path);
    int fd = open(path, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    if (fd < 0)
        return errno == EEXIST ? "a copy of a disk with this name exists"
                               : "cannot create the copy of a disk";
    *copies |= 1u << index;
    bool ok = saved_copy_disk(disk_file(vm->disks[index]), fd, info->size,
                              &info->copy_crc) == 0 &&
              fsync(fd) == 0;
    if (close(fd) < 0 || !ok)
        return "cannot copy a disk. Is there enough space?";
    info->copied = 1;
    return NULL;
}

static const char *write_part(void *context, enum saved_type type,
                              struct state_buffer *b)
{
    struct saved_writer *w = context;
    return write_buffer(w, type, b) < 0 ? w->error : NULL;
}

static const char *save_everything(struct vm *vm, struct saved_writer *w,
                                   const char *file, bool copy_disks,
                                   const char *config, unsigned *copies)
{
    struct state_buffer b;
    memset(&b, 0, sizeof b);

    if (saved_write_start(w, w->fd) < 0)
        return w->error;
    if (config) {
        struct iovec piece = { (void *)(uintptr_t)config, strlen(config) };
        if (saved_write(w, SAVED_VM_CONFIG, 0, &piece, 1) < 0)
            return w->error;
    }

    state_save_config(vm, &b);
    if (write_buffer(w, SAVED_CONFIG, &b) < 0)
        return w->error;

    for (unsigned i = 0; i < vm->disk_count; i++) {
        struct saved_disk info;
        memset(&info, 0, sizeof info);
        if (disk_describe(vm->disks[i], &info) < 0)
            return "cannot save a disk";
        if (copy_disks && !disk_is_read_only(vm->disks[i])) {
            const char *error = copy_disk(vm, i, file, &info, copies);
            if (error)
                return error;
        }
        state_put(&b, &info, sizeof info);
    }
    if (write_buffer(w, SAVED_DISKS, &b) < 0)
        return w->error;

    if (write_memory(vm, w) < 0)
        return w->error;
    const char *error = state_save_machine(vm, write_part, w);
    if (error)
        return error;
    if (saved_write_end(w) < 0)
        return w->error;
    return fsync(w->fd) < 0 ? strerror(errno) : NULL;
}

/* A file name is safe on disk only when its folder is. */
static void sync_folder(const char *file)
{
    char path[PATH_MAX];
    snprintf(path, sizeof path, "%s", file);
    int fd = open(dirname(path), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0)
        return;
    if (fsync(fd) < 0)
        error_errno("cannot save the folder");
    close(fd);
}

const char *state_save(struct vm *vm, const char *file, bool copy_disks,
                       const char *config, uint64_t *bytes)
{
    char temporary[PATH_MAX];
    if (snprintf(temporary, sizeof temporary, "%s.new", file) >=
        (int)sizeof temporary - 8)
        return "the name of the file is too long";

    struct saved_writer w = { .fd = open(temporary, O_WRONLY | O_CREAT |
                                         O_EXCL | O_CLOEXEC, 0600) };
    if (w.fd < 0)
        return errno == EEXIST ? "another snapshot uses this name right now"
                               : strerror(errno);

    /* No device may touch the memory of the guest from here on. */
    for (unsigned i = 0; i < vm->device_count; i++)
        virtio_freeze(vm->devices[i]);
    unsigned copies = 0;                     /* one bit for each we made */
    const char *error = save_everything(vm, &w, file, copy_disks, config,
                                        &copies);
    if (close(w.fd) < 0 && !error)
        error = strerror(errno);
    /* The final name appears only when everything is complete. Unlike
     * rename, link never replaces a file that exists. */
    if (!error && link(temporary, file) < 0)
        error = errno == EEXIST ? "this file exists already" : strerror(errno);
    unlink(temporary);
    for (unsigned i = 0; error && i < vm->disk_count; i++) {
        char path[PATH_MAX];
        saved_disk_path(file, i, path, sizeof path);
        if (copies & 1u << i)
            unlink(path);
    }
    for (unsigned i = 0; (error || copy_disks) && i < vm->device_count; i++)
        virtio_thaw(vm->devices[i]);
    if (error)
        return error;
    sync_folder(file);
    *bytes = w.bytes;
    return NULL;
}

/* ---- Loading ------------------------------------------------------------- */

static int refuse(const char *reason)
{
    return error_msg("cannot restore: %s", reason ? reason
                                                  : "the file is damaged");
}

/* Read a whole section into memory. */
static uint8_t *read_section(struct saved_reader *r)
{
    size_t size = (size_t)r->section.length;
    if (r->section.length > MOST_SMALL) {
        r->error = "the file is damaged";
        return NULL;
    }
    uint8_t *data = malloc(size + 1);
    if (!data) {
        r->error = "not enough memory";
        return NULL;
    }
    if (saved_read(r, data, size) < 0 || saved_finish(r) < 0) {
        free(data);
        return NULL;
    }
    return data;
}

int state_open(const char *file, struct saved_reader *r, uint64_t *ram_size)
{
    int fd = open(file, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    struct stat st;
    if (fd < 0)
        return error_msg("cannot open %s: %s", file, strerror(errno));
    if (fstat(fd, &st) < 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return error_msg("this is not a file: %s", file);
    }
    /* The configuration is at the front. Read it, then go back. */
    struct saved_config c;
    int result = saved_read_start(r, fd);
    while (result == 0 && (result = saved_next(r)) == 0 &&
           r->section.type != SAVED_CONFIG)
        result = r->section.flags & SAVED_REQUIRED ? -1 : saved_skip(r);
    if (result == 0)
        result = saved_read(r, &c, sizeof c);
    if (result == 0 && lseek(fd, 0, SEEK_SET) == 0 &&
        c.ram_size % (2u << 20) == 0 && c.ram_size > 0 &&
        c.ram_size <= VM_MOST_MEMORY) {
        *ram_size = c.ram_size;
        return saved_read_start(r, fd);
    }
    refuse(r->error);
    close(fd);
    r->fd = -1;
    return -1;
}

static int load_config(struct vm *vm, struct state_cursor *c)
{
    struct saved_config config;
    if (!state_take(c, &config, sizeof config) ||
        config.ram_size != vm->ram_size ||
        (config.guest != GUEST_LINUX && config.guest != GUEST_TEST_OS) ||
        config.cpuid_count > VM_MOST_CPUID ||
        c->left != config.cpuid_count * sizeof(struct kvm_cpuid_entry2))
        return refuse(NULL);
    if (config.device_count != vm->device_count)
        return refuse("the VM had other devices");
    vm->guest = config.guest;
    vm->pci_address = config.pci_address;
    if (vm_set_cpuid(vm, (const struct kvm_cpuid_entry2 *)c->data,
                     config.cpuid_count) < 0)
        return -1;

    /* The guest measured the speed of its counter when it started. */
    int khz = ioctl(vm->vcpu_fd, KVM_GET_TSC_KHZ, 0);
    if (config.tsc_khz != (uint32_t)khz &&
        ioctl(vm->vcpu_fd, KVM_SET_TSC_KHZ, config.tsc_khz) < 0)
        return refuse("the clock of this CPU runs at another speed");
    return 0;
}

static int check_disks(struct vm *vm, struct state_cursor *c)
{
    if (c->left != vm->disk_count * sizeof(struct saved_disk))
        return refuse("the VM had another number of disks");
    for (unsigned i = 0; i < vm->disk_count; i++) {
        struct saved_disk saved, now;
        memset(&now, 0, sizeof now);
        state_take(c, &saved, sizeof saved);
        if (disk_describe(vm->disks[i], &now) < 0)
            return -1;
        if (saved.size != now.size)
            return refuse("a disk has another size");
        /* The guest remembers parts of its disk. If something else changed
         * it, going on would destroy its file system. */
        if (!saved.copied && (saved.mtime_s != now.mtime_s ||
                              saved.mtime_ns != now.mtime_ns))
            return refuse("a disk was changed after the VM was saved");
    }
    return 0;
}

static int load_memory(struct vm *vm, struct saved_reader *r, uint64_t *next)
{
    uint64_t at, size = r->section.length - sizeof at;
    if (r->section.length < sizeof at + PAGE || size % PAGE ||
        saved_read(r, &at, sizeof at) < 0)
        return refuse(r->error);
    void *place = at % PAGE || at < *next ? NULL : vm_guest_ptr(vm, at, size);
    if (!place)
        return refuse(NULL);
    *next = at + size;
    if (saved_read(r, place, size) < 0 || saved_finish(r) < 0)
        return refuse(r->error);
    return 0;
}

/* Load one section. The parts for KVM are kept until everything is there.
 * "data" belongs to this function from now on. */
bool state_load_part(struct vm *vm, struct state_loader *l, uint32_t type,
                     uint8_t *data, size_t size)
{
    struct state_cursor c = { data, size };
    bool ok = l->config || type == SAVED_CONFIG;     /* it must be first */
    bool complained = false;
    if (type == SAVED_CONFIG && !l->config) {
        l->config = true;
        complained = load_config(vm, &c) < 0;
    } else if (type == SAVED_DISKS && !l->disks) {
        l->disks = true;
        complained = check_disks(vm, &c) < 0;
    } else if (type == SAVED_SERIAL && !l->serial) {
        l->serial = true;
        ok = ok && serial_load(vm, &c);
    } else if (type == SAVED_DEVICE && l->devices < vm->device_count) {
        ok = ok && virtio_load(vm->devices[l->devices++], &c);
    } else if (type == SAVED_VCPU && !l->vcpu) {
        l->vcpu = data;
        l->vcpu_size = size;
        data = NULL;
    } else if (type == SAVED_PLATFORM && !l->platform) {
        l->platform = data;
        l->platform_size = size;
        data = NULL;
    } else {
        ok = false;
    }
    free(data);
    if (!ok && !complained)
        refuse(NULL);
    return ok && !complained;
}

/* Is it complete? Then give it to KVM. The guest does not run yet. */
int state_load_end(struct vm *vm, struct state_loader *l)
{
    if (!l->vcpu || !l->platform || !l->config || !l->disks || !l->serial ||
        l->devices != vm->device_count)
        return refuse("parts are missing");

    struct state_cursor c = { l->platform, l->platform_size };
    uint64_t clock = 0;
    if (!load_platform(vm, &c, &clock) || c.left != 0)
        return refuse("the state of the interrupt chips is not valid");
    c = (struct state_cursor){ l->vcpu, l->vcpu_size };
    if (!load_vcpu(vm, &c, l->away_ns) || c.left != 0)
        return refuse("the state of the CPU is not valid");
    struct kvm_clock_data data;
    memset(&data, 0, sizeof data);
    data.clock = clock + l->away_ns;
    return KVM(vm->vm_fd, KVM_SET_CLOCK, &data) ? 0 : -1;
}

void state_load_free(struct state_loader *l)
{
    free(l->vcpu);
    free(l->platform);
    memset(l, 0, sizeof *l);
}

/* The guest runs in a moment. Only now may the devices do anything. */
void state_continue(struct vm *vm)
{
    /* So Linux does not think that its CPU was stuck. */
    ioctl(vm->vcpu_fd, KVM_KVMCLOCK_CTRL, 0);
    serial_continue(vm);
    for (unsigned i = 0; i < vm->device_count; i++)
        virtio_continue(vm->devices[i]);
}

static int load_file(struct vm *vm, struct saved_reader *r,
                     struct state_loader *l)
{
    uint64_t next_page = 0;
    for (;;) {
        if (saved_next(r) < 0)
            return refuse(r->error);
        uint32_t type = r->section.type;
        if (type == SAVED_END)
            break;
        if (type == SAVED_MEMORY) {
            if (!l->config || load_memory(vm, r, &next_page) < 0)
                return -1;
            continue;
        }
        if (type < SAVED_CONFIG || type > SAVED_DEVICE) {
            if (r->section.flags & SAVED_REQUIRED)
                return refuse("the file is from a newer version of vmm");
            if (saved_skip(r) < 0)
                return refuse(r->error);
            continue;
        }
        uint8_t *data = read_section(r);
        if (!data)
            return refuse(r->error);
        if (!state_load_part(vm, l, type, data, (size_t)r->section.length))
            return -1;
    }
    if (saved_check_end(r) < 0)
        return refuse(r->error);
    /* Everything in the file is correct. */
    return state_load_end(vm, l);
}

int state_load(struct vm *vm, struct saved_reader *r)
{
    struct state_loader loader;
    memset(&loader, 0, sizeof loader);
    int result = load_file(vm, r, &loader);
    state_load_free(&loader);
    if (result == 0)
        state_continue(vm);
    return result;
}
