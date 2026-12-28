/*
 * The messages between two hosts during a live migration. Each one has a
 * header with a length, a number that counts up, and a checksum over
 * everything. So nothing can be lost, repeated or changed unnoticed.
 */
#ifndef STREAM_H
#define STREAM_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define STREAM_MAGIC   0x474D4D56u           /* "VMMG" */
#define STREAM_VERSION 1u
#define STREAM_MOST    (4u << 20)            /* bytes in one message */

struct stream_header {
    uint32_t magic;
    uint16_t version;
    uint16_t type;
    uint32_t flags;
    uint32_t crc;                    /* header (with crc = 0) and content */
    uint64_t sequence;
    uint64_t length;
};
_Static_assert(sizeof(struct stream_header) == 32, "wire format");

enum stream_type {
    STREAM_HELLO     = 1,            /* what is coming: struct stream_hello  */
    STREAM_CONFIG    = 2,            /* CPU features. As in a saved VM       */
    STREAM_DISKS     = 3,            /* the size of each disk                */
    STREAM_PREPARED  = 4,            /* back: everything is ready for it.    */
                                     /* A number: 1 if it needs our TAP      */
    STREAM_PAGES     = 5,            /* page numbers, then their content     */
    STREAM_ZERO      = 6,            /* ranges of pages with only zeros      */
    STREAM_ROUND_END = 7,
    STREAM_ROUND_ACK = 8,            /* back: this round has arrived         */
    STREAM_STATE     = 9,            /* a part of the state. As when saved   */
    STREAM_STATE_END = 10,           /* struct stream_end. Nothing follows   */
    STREAM_READY     = 11,           /* back: loaded, but not running yet    */
    STREAM_RUNNING   = 12,           /* back: the VM runs here now           */
    STREAM_ABORT     = 13,           /* both ways: stop, with the reason     */
};

struct stream_hello {
    int64_t  migration;              /* a number from the controller */
    int64_t  vm;
    uint64_t ram_size;
};
#define STREAM_PAGES_MOST 256u       /* in one message: 1 MB */
struct stream_pages {
    uint32_t count, reserved;
    uint32_t number[STREAM_PAGES_MOST];
};
struct stream_range { uint32_t first, count; };
struct stream_state { uint32_t type, reserved; };    /* then the content */
struct stream_end {
    uint32_t parts;                  /* how many STATE messages     */
    uint32_t paused;                 /* the user had paused this VM */
    int64_t  paused_at;              /* time of day, in nanoseconds */
};

struct stream {
    int      fd;
    uint64_t sent, received;         /* messages */
    uint64_t bytes;                  /* sent */
    uint64_t speed;                  /* bytes per second, 0: no limit */
    int64_t  next_ns;                /* when we may send again */
    uint8_t *data;                   /* content of the last message */
    uint32_t type;
    size_t   size;
    char     error[256];             /* what went wrong */
};

/* For the real connection, before it is encrypted. */
void stream_tune(int fd);
int  stream_open(struct stream *s, int fd);
/* After how many silent seconds is the other side gone? While the VM runs, we
 * can wait: a sick host is slow, and it is the one that VMs want to leave.
 * While the VM stands still, every second counts. */
#define STREAM_SILENCE_LONG  30
#define STREAM_SILENCE_SHORT 10
void stream_be_patient(struct stream *s, int seconds);
void stream_close(struct stream *s);
int  stream_send(struct stream *s, enum stream_type type, const void *data,
                 size_t size);
/* The content comes in two pieces. */
int  stream_send2(struct stream *s, enum stream_type type, const void *a,
                  size_t a_size, const void *b, size_t b_size);
int  stream_receive(struct stream *s);
/* The same, but the message must have this type. */
int  stream_expect(struct stream *s, enum stream_type type, size_t size);
/* Tell the other side why we stop. Errors are ignored. */
void stream_abort(struct stream *s, const char *reason);
int64_t stream_now(void);

#endif
