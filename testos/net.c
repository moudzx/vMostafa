/*
 * A driver for the virtio network card, and just enough of a network to
 * "ping" the host: ARP, which finds the hardware address of a computer, and
 * ICMP echo, whose answer must contain the same data.
 */
#include "kernel.h"

#define REG_MAC          0x100
#define FEATURE_MAC      (1u << 5)
#define RECEIVE          0u
#define SEND             1u
#define BUFFERS          64u
#define BUFFER_BYTES     2048u
#define VIRTIO_HEADER    12u               /* in front of each packet    */
#define MOST_PING        1472u

struct ethernet { uint8_t to[6], from[6]; uint16_t kind; } __attribute__((packed));
struct arp {
    uint16_t hardware, protocol;
    uint8_t  hardware_size, protocol_size;
    uint16_t action;
    uint8_t  from_mac[6], from_ip[4], to_mac[6], to_ip[4];
} __attribute__((packed));
struct ip {
    uint8_t  version, service;
    uint16_t length, id, fragment;
    uint8_t  time_to_live, protocol;
    uint16_t checksum;
    uint8_t  from[4], to[4];
} __attribute__((packed));
struct icmp {
    uint8_t  type, code;
    uint16_t checksum, id, number;
} __attribute__((packed));

/* A 16-bit number in the byte order of networks. */
#define NET16(x) ((uint16_t)((uint16_t)(x) << 8 | (uint16_t)(x) >> 8))

static struct virtio_queue receive_queue __attribute__((aligned(4096)));
static struct virtio_queue send_queue __attribute__((aligned(4096)));
static uint8_t received[BUFFERS][BUFFER_BYTES] __attribute__((aligned(4096)));
static uint8_t sending[VIRTIO_HEADER + 1514];

static uint64_t base;
static uint8_t  mac[6], host_mac[6];
static bool     host_known;
static uint8_t  own_ip[4] = { 10, 77, 0, 0 };
static const uint8_t host_ip[4] = { 10, 77, 0, 1 };
static const uint8_t everyone[6] = { 255, 255, 255, 255, 255, 255 };

static void net_interrupt(void)
{
    virtio_acknowledge(base);
}

bool net_start(void)
{
    uint32_t offered;
    if (!virtio_begin(base, FEATURE_MAC, &offered) || !(offered & FEATURE_MAC))
        return false;
    for (unsigned i = 0; i < 6; i++)
        mac[i] = *((volatile uint8_t *)(uintptr_t)(base + REG_MAC + i));
    if (!virtio_queue_start(base, RECEIVE, &receive_queue) ||
        !virtio_queue_start(base, SEND, &send_queue))
        return false;
    host_known = false;
    if (!virtio_ready(base))
        return false;
    for (uint16_t i = 0; i < BUFFERS; i++) {
        receive_queue.desc[i] = (struct virtio_desc){
            (uintptr_t)received[i], BUFFER_BYTES, VIRTIO_DESC_WRITE, 0 };
        virtio_send(base, RECEIVE, &receive_queue, i);
    }
    return true;
}

bool net_init(uint64_t devices, uint8_t host_number)
{
    own_ip[3] = host_number;
    base = virtio_find(devices, 1, net_interrupt);
    return base != 0 && net_start();
}

uint64_t net_registers(void)
{
    return base;
}

const uint8_t *net_mac(void)
{
    return mac;
}

/* ---- Packets ------------------------------------------------------------- */

/* The checksum of IP and ICMP. A correct packet has the sum 0. */
static uint16_t checksum(const void *data, size_t size)
{
    const uint8_t *p = data;
    uint32_t sum = 0;
    for (size_t i = 0; i < size; i++)
        sum += i % 2 ? p[i] : (uint32_t)p[i] << 8;
    while (sum >> 16)
        sum = (sum & 0xFFFF) + (sum >> 16);
    return NET16((uint16_t)~sum);
}

/* Send what "sending" holds, with this many bytes after our header. The
 * card copies it before it answers, so one buffer is enough. */
static bool transmit(const uint8_t to[6], uint16_t kind, uint32_t bytes)
{
    struct ethernet *e = (struct ethernet *)(sending + VIRTIO_HEADER);
    memcpy(e->to, to, 6);
    memcpy(e->from, mac, 6);
    e->kind = NET16(kind);
    memset(sending, 0, VIRTIO_HEADER);
    send_queue.desc[0] = (struct virtio_desc){
        (uintptr_t)sending, VIRTIO_HEADER, VIRTIO_DESC_NEXT, 1 };
    send_queue.desc[1] = (struct virtio_desc){
        (uintptr_t)sending + VIRTIO_HEADER,
        (uint32_t)sizeof *e + bytes, 0, 0 };
    virtio_send(base, SEND, &send_queue, 0);

    uint64_t end = timer_ticks + 5 * TIMER_HZ;
    uint32_t id, length;
    while (!virtio_finished(&send_queue, &id, &length))
        if (timer_ticks > end)
            return false;
    return id == 0;
}

static bool send_arp(bool answer, const uint8_t to_mac[6],
                     const uint8_t to_ip[4])
{
    struct arp a = { .hardware = NET16(1), .protocol = NET16(0x0800),
                     .hardware_size = 6, .protocol_size = 4,
                     .action = answer ? NET16(2) : NET16(1) };
    memcpy(a.from_mac, mac, 6);
    memcpy(a.from_ip, own_ip, 4);
    if (answer)
        memcpy(a.to_mac, to_mac, 6);
    memcpy(a.to_ip, to_ip, 4);
    memcpy(sending + VIRTIO_HEADER + sizeof(struct ethernet), &a, sizeof a);
    return transmit(to_mac, 0x0806, sizeof a);
}

/* Is this the answer to our ping, and is every byte of it correct? */
static bool is_answer(const uint8_t *p, uint32_t size, uint32_t bytes,
                      uint16_t number)
{
    const struct ip *ip = (const struct ip *)p;
    const struct icmp *icmp = (const struct icmp *)(p + sizeof *ip);
    uint32_t total = (uint32_t)(sizeof *ip + sizeof *icmp) + bytes;
    if (size < total || ip->version != 0x45 || ip->protocol != 1 ||
        NET16(ip->length) != total || checksum(ip, sizeof *ip) != 0 ||
        memcmp(ip->from, host_ip, 4) != 0 || icmp->type != 0 ||
        icmp->number != NET16(number))
        return false;
    if (checksum(icmp, sizeof *icmp + bytes) != 0)
        panic("a packet arrived with wrong data");
    const uint8_t *data = p + sizeof *ip + sizeof *icmp;
    for (uint32_t i = 0; i < bytes; i++)
        if (data[i] != (uint8_t)pattern(number, bytes, i))
            panic("a packet arrived with wrong data");
    return true;
}

/* Handle one received packet, if there is one. */
static bool receive(uint32_t bytes, uint16_t number, bool *answered)
{
    uint32_t id, length;
    if (!virtio_finished(&receive_queue, &id, &length))
        return false;
    if (id >= BUFFERS || length > BUFFER_BYTES ||
        length < VIRTIO_HEADER + sizeof(struct ethernet))
        panic("the network card reported a wrong length");
    const struct ethernet *e =
        (const struct ethernet *)(received[id] + VIRTIO_HEADER);
    const uint8_t *data = (const uint8_t *)(e + 1);
    uint32_t size = length - VIRTIO_HEADER - (uint32_t)sizeof *e;

    if (e->kind == NET16(0x0806) && size >= sizeof(struct arp)) {
        const struct arp *a = (const struct arp *)data;
        if (memcmp(a->to_ip, own_ip, 4) == 0 &&
            memcmp(a->from_ip, host_ip, 4) == 0) {
            memcpy(host_mac, a->from_mac, 6);
            host_known = true;
            if (a->action == NET16(1))
                send_arp(true, host_mac, host_ip);
        }
    } else if (e->kind == NET16(0x0800) &&
               is_answer(data, size, bytes, number)) {
        *answered = true;
    }
    virtio_send(base, RECEIVE, &receive_queue, (uint16_t)id);
    return true;
}

/* Send data to the host and wait up to a second for it to come back. */
bool net_ping(uint32_t bytes, uint16_t number)
{
    bool answered = false;
    uint64_t start = timer_ticks;
    if (bytes > MOST_PING)
        bytes = MOST_PING;

    while (!host_known) {
        if (!send_arp(false, everyone, host_ip))
            return false;
        uint64_t end = timer_ticks + TIMER_HZ / 5;
        while (!host_known && timer_ticks < end)
            receive(0, 0, &answered);
        if (!host_known && timer_ticks > start + 3 * TIMER_HZ)
            return false;
    }

    uint8_t *p = sending + VIRTIO_HEADER + sizeof(struct ethernet);
    uint32_t total = (uint32_t)(sizeof(struct ip) + sizeof(struct icmp)) + bytes;
    struct ip ip = { .version = 0x45, .length = NET16(total),
                     .time_to_live = 64, .protocol = 1 };
    memcpy(ip.from, own_ip, 4);
    memcpy(ip.to, host_ip, 4);
    ip.checksum = checksum(&ip, sizeof ip);
    memcpy(p, &ip, sizeof ip);
    struct icmp icmp = { .type = 8, .id = NET16(0x766D),
                         .number = NET16(number) };
    memcpy(p + sizeof ip, &icmp, sizeof icmp);
    for (uint32_t i = 0; i < bytes; i++)
        p[sizeof ip + sizeof icmp + i] = (uint8_t)pattern(number, bytes, i);
    icmp.checksum = checksum(p + sizeof ip, sizeof icmp + bytes);
    memcpy(p + sizeof ip, &icmp, sizeof icmp);

    answered = false;
    if (!transmit(host_mac, 0x0800, total))
        return false;
    start = timer_ticks;
    while (!answered && timer_ticks < start + TIMER_HZ) {
        interrupts_off();
        if (receive(bytes, number, &answered)) {
            interrupts_on();
            continue;
        }
        __asm__ volatile("sti; hlt" : : : "memory");
    }
    return answered;
}
