/*
 * A 16550A serial port, the chip behind COM1 in every PC. Linux has a
 * driver for it, so it gives the guest a text console with input.
 *
 * Output goes to stdout, or to the console of a VM in the background. Input
 * is read by a separate thread, which waits when the guest does not collect
 * its characters.
 */
#define _GNU_SOURCE
#include "vm.h"
#include "control.h"
#include "state.h"

#include <errno.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define SERIAL_IRQ      4            /* the usual interrupt line of COM1 */

/* Register numbers. Some change meaning while LCR_DLAB is set. */
#define REG_DATA        0
#define REG_IER         1            /* which interrupts are wanted      */
#define REG_IIR_FCR     2            /* read: cause. write: FIFO control */
#define REG_LCR         3
#define REG_MCR         4
#define REG_LSR         5            /* line status                      */
#define REG_MSR         6            /* modem status                     */
#define REG_SCRATCH     7

#define IER_RECEIVED    0x01
#define IER_CAN_SEND    0x02
#define IIR_NONE        0x01
#define IIR_CAN_SEND    0x02
#define IIR_RECEIVED    0x04
#define IIR_FIFO_ON     0xC0
#define FCR_ENABLE      0x01
#define FCR_CLEAR_INPUT 0x02
#define LCR_DLAB        0x80
#define MCR_LOOPBACK    0x10
#define LSR_RECEIVED    0x01
#define LSR_BREAK       0x10
#define LSR_CAN_SEND    0x60         /* always: we never have to wait    */
#define MSR_CONNECTED   0xB0

#define INPUT_SIZE      1024
#define BREAK           0x100        /* in the input: not a character    */
#define ESCAPE_KEY      0x01         /* Ctrl-A */

struct serial {
    pthread_mutex_t lock;            /* protects everything below        */
    pthread_cond_t  space;           /* the guest took some input        */
    uint8_t  ier, lcr, mcr, scratch, divisor[2];
    bool     fifo_on;
    bool     can_send_pending;       /* "you can send again" not yet read */
    bool     line_high;              /* state of the interrupt line      */
    uint16_t input[INPUT_SIZE];      /* characters, or BREAK             */
    size_t   input_start, input_count;
    bool     break_reported;         /* LSR already showed this BREAK    */
    bool     stopping;

    pthread_t thread;
    bool      thread_running;
    int       stop_fd;               /* wakes the thread up to stop it   */
};

int serial_print(const void *data, size_t size)
{
    if (control_is_active()) {
        control_console_output(data, size);
        return 0;
    }
    const uint8_t *p = data;
    while (size > 0) {
        ssize_t n = write(STDOUT_FILENO, p, size);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && errno == EAGAIN) {     /* a slow, non-blocking pipe */
            struct pollfd wait = { .fd = STDOUT_FILENO, .events = POLLOUT };
            poll(&wait, 1, 100);
            continue;
        }
        if (n < 0)
            return error_errno("cannot write the guest's output");
        p += n;
        size -= (size_t)n;
    }
    return 0;
}

/* ---- Interrupts ---------------------------------------------------------- */

static uint8_t pending_cause(const struct serial *s)
{
    if ((s->ier & IER_RECEIVED) && s->input_count > 0)
        return IIR_RECEIVED;
    if ((s->ier & IER_CAN_SEND) && s->can_send_pending)
        return IIR_CAN_SEND;
    return IIR_NONE;
}

/* Make the interrupt line match the state. Call with the lock held. */
static void update_line(struct vm *vm)
{
    struct serial *s = vm->serial;
    bool high = pending_cause(s) != IIR_NONE;
    if (high == s->line_high)
        return;
    s->line_high = high;
    struct kvm_irq_level level = { .irq = SERIAL_IRQ, .level = high };
    if (ioctl(vm->vm_fd, KVM_IRQ_LINE, &level) < 0)
        error_errno("KVM_IRQ_LINE");
}

/* ---- Registers ----------------------------------------------------------- */

int serial_write(struct vm *vm, unsigned reg, uint8_t value)
{
    struct serial *s = vm->serial;
    bool send = false;

    pthread_mutex_lock(&s->lock);
    if ((s->lcr & LCR_DLAB) && reg <= 1) {
        s->divisor[reg] = value;             /* speed: stored, not used */
    } else {
        switch (reg) {
        case REG_DATA:
            if (s->mcr & MCR_LOOPBACK) {
                if (s->input_count < INPUT_SIZE) {
                    s->input[(s->input_start + s->input_count) % INPUT_SIZE] =
                        value;
                    s->input_count++;
                }
            } else {
                send = true;
            }
            s->can_send_pending = true;      /* it was sent immediately */
            break;
        case REG_IER:
            if ((value & IER_CAN_SEND) && !(s->ier & IER_CAN_SEND))
                s->can_send_pending = true;
            s->ier = value & 0x0F;
            break;
        case REG_IIR_FCR:
            s->fifo_on = value & FCR_ENABLE;
            if (value & FCR_CLEAR_INPUT) {
                s->input_count = 0;
                s->break_reported = false;
                pthread_cond_signal(&s->space);
            }
            break;
        case REG_LCR:
            s->lcr = value;
            break;
        case REG_MCR:
            s->mcr = value & 0x1F;
            break;
        case REG_SCRATCH:
            s->scratch = value;
            break;
        default:                             /* LSR and MSR: read-only */
            break;
        }
        update_line(vm);
    }
    pthread_mutex_unlock(&s->lock);

    return send ? serial_print(&value, 1) : 0;
}

uint8_t serial_read(struct vm *vm, unsigned reg)
{
    struct serial *s = vm->serial;
    uint8_t value = 0;

    pthread_mutex_lock(&s->lock);
    if ((s->lcr & LCR_DLAB) && reg <= 1) {
        value = s->divisor[reg];
    } else {
        switch (reg) {
        case REG_DATA:
            if (s->input_count > 0) {
                value = (uint8_t)s->input[s->input_start];
                s->break_reported = false;
                s->input_start = (s->input_start + 1) % INPUT_SIZE;
                s->input_count--;
                pthread_cond_signal(&s->space);
            }
            break;
        case REG_IER:
            value = s->ier;
            break;
        case REG_IIR_FCR:
            value = pending_cause(s);
            if (value == IIR_CAN_SEND)
                s->can_send_pending = false; /* reading it answers it */
            if (s->fifo_on)
                value |= IIR_FIFO_ON;
            break;
        case REG_LCR:
            value = s->lcr;
            break;
        case REG_MCR:
            value = s->mcr;
            break;
        case REG_LSR:
            value = LSR_CAN_SEND | (s->input_count > 0 ? LSR_RECEIVED : 0);
            if (s->input_count > 0 && s->input[s->input_start] == BREAK &&
                !s->break_reported) {
                value |= LSR_BREAK;          /* reading it clears it */
                s->break_reported = true;
            }
            break;
        case REG_MSR:
            /* In loopback mode the chip hears its own control signals.
             * Linux uses that to check that the chip is real. */
            value = MSR_CONNECTED;
            if (s->mcr & MCR_LOOPBACK)
                value = (uint8_t)((s->mcr & 0x02) << 3 | (s->mcr & 0x01) << 5 |
                                  (s->mcr & 0x0C) << 4);
            break;
        case REG_SCRATCH:
            value = s->scratch;
            break;
        }
        update_line(vm);
    }
    pthread_mutex_unlock(&s->lock);
    return value;
}

/* ---- Input --------------------------------------------------------------- */

/* Wait for space, then hand one character to the guest. */
static bool give_to_guest(struct vm *vm, uint8_t c)
{
    struct serial *s = vm->serial;
    pthread_mutex_lock(&s->lock);
    while (s->input_count == INPUT_SIZE && !s->stopping)
        pthread_cond_wait(&s->space, &s->lock);
    bool ok = !s->stopping;
    if (ok) {
        s->input[(s->input_start + s->input_count) % INPUT_SIZE] = c;
        s->input_count++;
        update_line(vm);
    }
    pthread_mutex_unlock(&s->lock);
    return ok;
}

/* Add as many characters as there is space for. Returns their number. */
size_t serial_input(struct vm *vm, const uint8_t *data, size_t size)
{
    struct serial *s = vm->serial;
    size_t done = 0;
    pthread_mutex_lock(&s->lock);
    while (done < size && s->input_count < INPUT_SIZE) {
        s->input[(s->input_start + s->input_count) % INPUT_SIZE] = data[done];
        s->input_count++;
        done++;
    }
    update_line(vm);
    pthread_mutex_unlock(&s->lock);
    return done;
}

/*
 * On a serial console, Linux takes the key after a "break" as a command to
 * the kernel itself. That works even if no program in the guest cooperates.
 */
bool serial_send_sysrq(struct vm *vm, char key)
{
    struct serial *s = vm->serial;
    pthread_mutex_lock(&s->lock);
    bool ok = s->input_count + 2 <= INPUT_SIZE;
    if (ok) {
        size_t end = s->input_start + s->input_count;
        s->input[end % INPUT_SIZE] = BREAK;
        s->input[(end + 1) % INPUT_SIZE] = (uint8_t)key;
        s->input_count += 2;
        update_line(vm);
    }
    pthread_mutex_unlock(&s->lock);
    return ok;
}

static void *input_thread(void *argument)
{
    struct vm *vm = argument;
    struct serial *s = vm->serial;
    bool escape = false;             /* the last key was Ctrl-A */

    for (;;) {
        struct pollfd fds[2] = {
            { .fd = STDIN_FILENO, .events = POLLIN },
            { .fd = s->stop_fd,   .events = POLLIN },
        };
        if (poll(fds, 2, -1) < 0) {
            if (errno == EINTR)
                continue;
            return NULL;
        }
        if (fds[1].revents)
            return NULL;

        uint8_t buffer[256];
        ssize_t n = read(STDIN_FILENO, buffer, sizeof buffer);
        if (n < 0 && (errno == EINTR || errno == EAGAIN))
            continue;
        if (n <= 0)
            return NULL;             /* no more input: the guest goes on */

        for (ssize_t i = 0; i < n; i++) {
            uint8_t c = buffer[i];
            if (terminal_is_raw()) {
                if (escape && (c == 'x' || c == 'X')) {
                    vcpu_request_stop();
                    return NULL;
                }
                if (!escape && c == ESCAPE_KEY) {
                    escape = true;   /* pressed twice, it goes through */
                    continue;
                }
                escape = false;
            }
            if (!give_to_guest(vm, c))
                return NULL;
        }
    }
}

int serial_start_input(struct vm *vm)
{
    struct serial *s = vm->serial;
    s->stop_fd = eventfd(0, EFD_CLOEXEC);
    if (s->stop_fd < 0)
        return error_errno("eventfd");

    /* Signals must reach the vCPU thread, so block them in this one. */
    sigset_t all, old;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &old);
    int error = pthread_create(&s->thread, NULL, input_thread, vm);
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    if (error) {
        errno = error;
        return error_errno("pthread_create");
    }
    s->thread_running = true;
    return 0;
}

/* ---- Saving and loading --------------------------------------------------- */

struct saved_serial {
    uint8_t  ier, lcr, mcr, scratch, divisor[2];
    uint8_t  fifo_on, can_send_pending, line_high, break_reported;
    uint16_t input_count;
    uint16_t input[INPUT_SIZE];
};

void serial_save(struct vm *vm, struct state_buffer *b)
{
    struct serial *s = vm->serial;
    struct saved_serial out;
    memset(&out, 0, sizeof out);
    pthread_mutex_lock(&s->lock);
    out.ier = s->ier;
    out.lcr = s->lcr;
    out.mcr = s->mcr;
    out.scratch = s->scratch;
    memcpy(out.divisor, s->divisor, sizeof out.divisor);
    out.fifo_on = s->fifo_on;
    out.can_send_pending = s->can_send_pending;
    out.line_high = s->line_high;
    out.break_reported = s->break_reported;
    out.input_count = (uint16_t)s->input_count;
    for (size_t i = 0; i < s->input_count; i++)
        out.input[i] = s->input[(s->input_start + i) % INPUT_SIZE];
    pthread_mutex_unlock(&s->lock);
    state_put(b, &out, sizeof out);
}

bool serial_load(struct vm *vm, struct state_cursor *c)
{
    struct serial *s = vm->serial;
    struct saved_serial in;
    if (!state_take(c, &in, sizeof in) || c->left != 0 ||
        in.input_count > INPUT_SIZE)
        return false;
    pthread_mutex_lock(&s->lock);
    s->ier = in.ier & 0x0F;
    s->lcr = in.lcr;
    s->mcr = in.mcr & 0x1F;
    s->scratch = in.scratch;
    memcpy(s->divisor, in.divisor, sizeof s->divisor);
    s->fifo_on = in.fifo_on != 0;
    s->can_send_pending = in.can_send_pending != 0;
    s->line_high = in.line_high != 0;
    s->break_reported = in.break_reported != 0;
    s->input_start = 0;
    s->input_count = in.input_count;
    memcpy(s->input, in.input, sizeof s->input);
    pthread_mutex_unlock(&s->lock);
    return true;
}

/* KVM forgot who holds the interrupt line. The chips know its level, so
 * saying it again does not cause a second interrupt. */
void serial_continue(struct vm *vm)
{
    struct serial *s = vm->serial;
    pthread_mutex_lock(&s->lock);
    if (s->line_high) {
        struct kvm_irq_level level = { .irq = SERIAL_IRQ, .level = 1 };
        if (ioctl(vm->vm_fd, KVM_IRQ_LINE, &level) < 0)
            error_errno("KVM_IRQ_LINE");
    }
    update_line(vm);
    pthread_mutex_unlock(&s->lock);
}

/* ---- Create and destroy -------------------------------------------------- */

int serial_create(struct vm *vm)
{
    struct serial *s = calloc(1, sizeof *s);
    if (!s)
        return error_errno("calloc");
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->space, NULL);
    s->stop_fd = -1;
    vm->serial = s;
    return 0;
}

void serial_destroy(struct vm *vm)
{
    struct serial *s = vm->serial;
    if (!s)
        return;
    if (s->thread_running) {
        pthread_mutex_lock(&s->lock);
        s->stopping = true;
        pthread_cond_signal(&s->space);
        pthread_mutex_unlock(&s->lock);
        if (eventfd_write(s->stop_fd, 1) < 0)
            error_errno("eventfd_write");
        pthread_join(s->thread, NULL);
    }
    if (s->stop_fd >= 0)
        close(s->stop_fd);
    pthread_cond_destroy(&s->space);
    pthread_mutex_destroy(&s->lock);
    free(s);
    vm->serial = NULL;
}
