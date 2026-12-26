/* A program that checks the network card. */
#include "kernel.h"

/* net_check [COUNT] [HOST_NUMBER]: ping the host with packets of all sizes. */
void net_check(uint64_t count)
{
    const uint8_t *m = net_mac();
    uint64_t lost = 0;
    print("net_check: our address is %02x:%02x:%02x:%02x:%02x:%02x\n", m[0],
          m[1], m[2], m[3], m[4], m[5]);
    for (uint64_t i = 1; i <= count; i++)
        if (!net_ping((uint32_t)(i * 37 % 1473), (uint16_t)i)) {
            lost++;
            if (lost > 10 && lost == i)
                panic("the host does not answer");
        }
    print("net_check: %lu packets sent, %lu lost\n", count, lost);
    finish(lost ? RESULT_FAIL : RESULT_PASS);
}
