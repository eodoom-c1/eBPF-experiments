// SPDX-License-Identifier: MIT
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "checksum_math.h"

/// <summary>Fails a test even when the caller's CFLAGS define NDEBUG.</summary>
static void require(int condition, const char *description)
{
    if (!condition)
    {
        fprintf(stderr, "FAILED: %s\n", description);
        exit(EXIT_FAILURE);
    }
}

/// <summary>Writes a numeric word in network byte order into a test packet.</summary>
static void write16(unsigned char *destination, __u16 value)
{
    destination[0] = (unsigned char)(value >> 8);
    destination[1] = (unsigned char)value;
}

/// <summary>Writes a numeric IPv4 address in network byte order.</summary>
static void write32(unsigned char *destination, __u32 value)
{
    write16(destination, (__u16)(value >> 16));
    write16(destination + 2, (__u16)value);
}

/// <summary>Independently recomputes an Internet checksum, including odd-length payloads.</summary>
static __u16 full_checksum(const unsigned char *data, size_t length)
{
    __u32 sum = 0;
    size_t index = 0;
    for (; index + 1 < length; index += 2)
    {
        sum += ((__u32)data[index] << 8) | data[index + 1];
    }
    if (index < length) sum += (__u32)data[index] << 8;
    while (sum >> 16) sum = (sum & 0xffffU) + (sum >> 16);
    return (__u16)~sum;
}

/// <summary>Checks NAT and TTL deltas against full IPv4 and UDP-pseudoheader recomputation.</summary>
/// <param name="source">Nonzero tests response source NAT; zero tests request destination NAT.</param>
static void test_translation(int source)
{
    const __u32 client = 0xc6120002U;
    const __u32 vip = 0xc6120064U;
    const __u32 backend = 0xc6120102U;
    __u32 old_address = source ? backend : vip;
    __u32 new_address = source ? vip : backend;
    unsigned char ip[20] = {0x45};
    unsigned char udp[15] = {0};
    unsigned char pseudo[12 + sizeof(udp)] = {0};
    write16(ip + 2, sizeof(ip) + sizeof(udp));
    ip[8] = 64;
    ip[9] = 17;
    write32(ip + 12, source ? old_address : client);
    write32(ip + 16, source ? client : old_address);
    write16(udp, source ? 9090 : 40000);
    write16(udp + 2, source ? 40000 : 9090);
    write16(udp + 4, sizeof(udp));
    memcpy(udp + 8, "packet!", 7);
    memcpy(pseudo, ip + 12, 8);
    pseudo[9] = 17;
    write16(pseudo + 10, sizeof(udp));
    memcpy(pseudo + 12, udp, sizeof(udp));
    __u16 old_ip_checksum = full_checksum(ip, sizeof(ip));
    __u16 old_udp_checksum = full_checksum(pseudo, sizeof(pseudo));
    if (old_udp_checksum == 0) old_udp_checksum = 0xffffU;

    __u16 incremental_ip = checksum_replace32(old_ip_checksum, old_address, new_address);
    incremental_ip = checksum_replace16(incremental_ip, (64U << 8) | 17, (63U << 8) | 17);
    __u16 incremental_udp = udp_checksum_replace32(old_udp_checksum, old_address, new_address);
    write32(ip + (source ? 12 : 16), new_address);
    ip[8] = 63;
    memcpy(pseudo, ip + 12, 8);
    __u16 expected_udp = full_checksum(pseudo, sizeof(pseudo));
    if (expected_udp == 0) expected_udp = 0xffffU;
    require(incremental_ip == full_checksum(ip, sizeof(ip)),
            source ? "reverse NAT IPv4 checksum and TTL" : "forward NAT IPv4 checksum and TTL");
    require(incremental_udp == expected_udp,
            source ? "reverse NAT UDP odd-length payload" : "forward NAT UDP odd-length payload");
}

/// <summary>Runs focused checksum tests without loading BPF or changing networking.</summary>
/// <returns>EXIT_SUCCESS after all packet-math comparisons pass.</returns>
int main(void)
{
    test_translation(0);
    test_translation(1);
    require(checksum_replace16(0xdd2f, 0x5555, 0x3285) == 0,
            "RFC 1624 positive/negative-zero regression");
    require(udp_checksum_replace32(0, 0xc6120064U, 0xc6120102U) == 0,
            "IPv4 UDP disabled checksum stays disabled");
    require(udp_checksum_replace32(0xfffe, 0, 0x0000fffeU) == 0xffff,
            "computed UDP zero is transmitted as 0xffff");
    puts("Passed: forward/reverse IP+UDP checksums, TTL, odd payload, RFC 1624, UDP zero cases.");
    return EXIT_SUCCESS;
}
