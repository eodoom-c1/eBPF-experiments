// SPDX-License-Identifier: MIT
#ifndef XDP_GUARD_H
#define XDP_GUARD_H

#include <linux/types.h>

#define LAB_INTERFACE "p5-host"
#define LIMITED_UDP_PORT 9090
#define RATE_WINDOW_NS 1000000000ULL

// Each packet contributes to exactly one category. All categories pass except
// PACKET_RATE_DROP and PACKET_ABORTED. Unsupported/malformed means that this
// teaching classifier does not attempt further parsing, not that Linux accepts it.
enum packet_class
{
    PACKET_ARP,
    PACKET_IPV4_TCP,
    PACKET_IPV4_UDP_OTHER,
    PACKET_IPV6,
    PACKET_OTHER,
    PACKET_UNSUPPORTED,
    PACKET_MALFORMED,
    PACKET_SELECTED_PASS,
    PACKET_RATE_DROP,
    PACKET_ABORTED,
    PACKET_CLASS_COUNT
};

// A userspace lookup receives one value per possible CPU. Sixteen bytes is
// already a multiple of the kernel's eight-byte per-CPU slot alignment.
struct packet_count
{
    __u64 packets;
    __u64 bytes;
};

#endif
