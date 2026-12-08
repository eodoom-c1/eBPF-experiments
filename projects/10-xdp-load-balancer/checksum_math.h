// SPDX-License-Identifier: MIT
#ifndef CHECKSUM_MATH_H
#define CHECKSUM_MATH_H

#include "xdp_lb.h"

// All inputs/outputs below are numeric HOST-order words. The packet boundary
// converts with ntohs/ntohl and htons. This keeps the arithmetic endian-neutral
// and lets userspace tests exercise exactly the code compiled into BPF.

/// <summary>Updates an Internet checksum after replacing one 16-bit word, per RFC 1624.</summary>
/// <param name="checksum">Original complemented checksum in host order.</param>
/// <param name="old_word">Original word in host order.</param>
/// <param name="new_word">Replacement word in host order.</param>
/// <returns>Updated complemented checksum, including a possible computed zero.</returns>
static inline __attribute__((always_inline)) __u16 checksum_replace16(
    __u16 checksum, __u16 old_word, __u16 new_word)
{
    __u32 sum = ((~checksum) & 0xffffU) + ((~old_word) & 0xffffU) + new_word;
    sum = (sum & 0xffffU) + (sum >> 16);
    sum = (sum & 0xffffU) + (sum >> 16);
    return (__u16)~sum;
}

/// <summary>Updates an Internet checksum for an IPv4 address replacement.</summary>
/// <param name="checksum">Original checksum in host order.</param>
/// <param name="old_address">Original IPv4 address as a host-order integer.</param>
/// <param name="new_address">New IPv4 address as a host-order integer.</param>
/// <returns>Updated checksum in host order.</returns>
static inline __attribute__((always_inline)) __u16 checksum_replace32(
    __u16 checksum, __u32 old_address, __u32 new_address)
{
    checksum = checksum_replace16(checksum, (__u16)(old_address >> 16),
                                   (__u16)(new_address >> 16));
    return checksum_replace16(checksum, (__u16)old_address, (__u16)new_address);
}

/// <summary>Updates an IPv4 UDP pseudoheader checksum, preserving UDP's two zero meanings.</summary>
/// <param name="checksum">Original UDP checksum; zero means checksumming is disabled.</param>
/// <param name="old_address">Original pseudoheader address in host order.</param>
/// <param name="new_address">Replacement address in host order.</param>
/// <returns>Zero if disabled, otherwise the new checksum with computed zero encoded as 0xffff.</returns>
static inline __attribute__((always_inline)) __u16 udp_checksum_replace32(
    __u16 checksum, __u32 old_address, __u32 new_address)
{
    if (checksum == 0)
    {
        return 0;
    }
    __u16 updated = checksum_replace32(checksum, old_address, new_address);
    return updated == 0 ? 0xffffU : updated;
}

#endif
