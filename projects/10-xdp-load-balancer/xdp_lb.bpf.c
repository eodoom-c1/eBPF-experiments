// SPDX-License-Identifier: (MIT OR GPL-2.0-only)
#include <linux/bpf.h>
#include <linux/if_ether.h>
#include <linux/in.h>
#include <linux/ip.h>
#include <linux/udp.h>
#include <linux/errno.h>
#include <bpf/bpf_endian.h>
#include <bpf/bpf_helpers.h>

#include "xdp_lb.h"
#include "checksum_math.h"

const volatile struct lb_config configuration;

struct
{
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, LB_MAX_FLOWS);
    __type(key, struct lb_flow_key);
    __type(value, struct lb_flow);
} flows SEC(".maps");

struct
{
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, LB_BACKENDS);
    __uint(map_flags, BPF_F_RDONLY_PROG);
    __type(key, __u32);
    __type(value, __u32);
} backend_states SEC(".maps");

struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, RESULT_COUNT);
    __type(key, __u32);
    __type(value, struct lb_count);
} statistics SEC(".maps");

/// <summary>Accounts for exactly one packet decision and returns its XDP action.</summary>
/// <param name="result">Single classification for this packet.</param>
/// <param name="bytes">Ethernet bytes visible to XDP.</param>
/// <param name="action">PASS, DROP, REDIRECT, or ABORTED.</param>
/// <returns>The action, or ABORTED if statistics storage is unexpectedly unavailable.</returns>
static __always_inline int record_result(__u32 result, __u64 bytes, int action)
{
    struct lb_count *count = bpf_map_lookup_elem(&statistics, &result);
    if (count == NULL)
    {
        bpf_printk("p10_lb statistics lookup failed: %u", result);
        return XDP_ABORTED;
    }
    __sync_fetch_and_add(&count->packets, 1);
    __sync_fetch_and_add(&count->bytes, bytes);
    return action;
}

/// <summary>Compares two six-byte Ethernet addresses without an unbounded memory operation.</summary>
static __always_inline int same_mac(const __u8 *left, const __u8 *right)
{
    return left[0] == right[0] && left[1] == right[1] && left[2] == right[2] &&
           left[3] == right[3] && left[4] == right[4] && left[5] == right[5];
}

/// <summary>Selects an UP backend for a new flow; DRAIN never receives new selections.</summary>
/// <param name="key">Client identity, hashed only for initial selection.</param>
/// <returns>Backend 0/1, -1 if neither is UP, or -2 for invalid internal configuration.</returns>
static __always_inline int choose_backend(const struct lb_flow_key *key)
{
    __u32 zero = 0;
    __u32 one = 1;
    __u32 *first = bpf_map_lookup_elem(&backend_states, &zero);
    __u32 *second = bpf_map_lookup_elem(&backend_states, &one);
    if (first == NULL || second == NULL ||
        *first >= BACKEND_STATE_COUNT || *second >= BACKEND_STATE_COUNT)
    {
        return -2;
    }
    // Deliberately simple two-backend lab hash, not adversarial load protection
    // or consistent hashing for a dynamically resized backend pool.
    __u32 address = bpf_ntohl(key->client_ipv4);
    __u32 preferred = (address ^ (address >> 16) ^ bpf_ntohs(key->client_port)) & 1;
    if (preferred == 0)
    {
        if (*first == BACKEND_UP) return 0;
        if (*second == BACKEND_UP) return 1;
    }
    else
    {
        if (*second == BACKEND_UP) return 1;
        if (*first == BACKEND_UP) return 0;
    }
    return -1;
}

/// <summary>Rewrites one IPv4 address and TTL while maintaining IP/UDP checksums.</summary>
/// <param name="ip">Validated fixed-size IPv4 header with TTL greater than one.</param>
/// <param name="udp">Validated UDP header.</param>
/// <param name="replacement">New source or destination address in network order.</param>
/// <param name="source">Nonzero for reverse source NAT; zero for forward destination NAT.</param>
static __always_inline void rewrite_packet(struct iphdr *ip, struct udphdr *udp,
                                           __be32 replacement, int source)
{
    __be32 old = source ? ip->saddr : ip->daddr;
    __u16 checksum = checksum_replace32(bpf_ntohs(ip->check),
                                        bpf_ntohl(old), bpf_ntohl(replacement));
    __u16 old_ttl_protocol = ((__u16)ip->ttl << 8) | ip->protocol;
    __u16 new_ttl_protocol = ((__u16)(ip->ttl - 1) << 8) | ip->protocol;
    ip->check = bpf_htons(checksum_replace16(checksum, old_ttl_protocol, new_ttl_protocol));
    udp->check = bpf_htons(udp_checksum_replace32(bpf_ntohs(udp->check),
                                                  bpf_ntohl(old), bpf_ntohl(replacement)));
    ip->ttl--;
    if (source)
    {
        ip->saddr = replacement;
    }
    else
    {
        ip->daddr = replacement;
    }
}

/// <summary>Requests software redirect and counts a decision, not confirmed wire delivery.</summary>
/// <param name="ifindex">Lab egress interface.</param>
/// <param name="result">Successful forwarding decision classification.</param>
/// <param name="bytes">Packet size.</param>
/// <returns>REDIRECT on helper acceptance, otherwise a counted ABORTED action.</returns>
static __always_inline int redirect_packet(__u32 ifindex, __u32 result, __u64 bytes)
{
    int action = bpf_redirect(ifindex, 0);
    return record_result(action == XDP_REDIRECT ? result : RESULT_REDIRECT_ERROR,
                         bytes, action == XDP_REDIRECT ? XDP_REDIRECT : XDP_ABORTED);
}

/// <summary>Forwards one UDP service packet using a pinned, immutable flow entry.</summary>
static __always_inline int forward_packet(struct ethhdr *ethernet, struct iphdr *ip,
                                          struct udphdr *udp, __u64 bytes)
{
    __u32 address = bpf_ntohl(ip->saddr);
    __u32 subnet = bpf_ntohl(configuration.vip) & 0xffffff00U;
    if ((address & 0xffffff00U) != subnet || (address & 0xffU) == 0 ||
        (address & 0xffU) == 255 || ip->saddr == configuration.vip ||
        (ethernet->h_source[0] & 1) != 0)
    {
        return record_result(RESULT_MISMATCH, bytes, XDP_DROP);
    }
    struct lb_flow_key key = {.client_ipv4 = ip->saddr, .client_port = udp->source};
    struct lb_flow *stored = bpf_map_lookup_elem(&flows, &key);
    __u32 result = RESULT_EXISTING;
    if (stored == NULL)
    {
        int selected = choose_backend(&key);
        if (selected < 0)
        {
            return record_result(selected == -1 ? RESULT_NO_BACKEND : RESULT_CONFIG_ERROR,
                                 bytes, selected == -1 ? XDP_DROP : XDP_ABORTED);
        }
        struct lb_flow initial = {.backend = (__u32)selected};
        __builtin_memcpy(initial.client_mac, ethernet->h_source, ETH_ALEN);
        long error = bpf_map_update_elem(&flows, &key, &initial, BPF_NOEXIST);
        if (error != 0 && error != -EEXIST)
        {
            return record_result(RESULT_INSERT_FAILURE, bytes, XDP_DROP);
        }
        // Two CPUs can observe the first packet of the same flow. Never replace
        // the winner's choice; both must use the entry that was actually stored.
        stored = bpf_map_lookup_elem(&flows, &key);
        if (stored == NULL)
        {
            return record_result(RESULT_CONFIG_ERROR, bytes, XDP_ABORTED);
        }
        result = error == 0 ? RESULT_NEW : RESULT_EXISTING;
    }
    struct lb_flow flow = *stored;
    if (flow.backend >= LB_BACKENDS)
    {
        return record_result(RESULT_CONFIG_ERROR, bytes, XDP_ABORTED);
    }
    // Read immutable configuration before a helper forces an index stack reload.
    struct lb_backend backend = configuration.backends[flow.backend];
    if (!same_mac(flow.client_mac, ethernet->h_source))
    {
        return record_result(RESULT_MISMATCH, bytes, XDP_DROP);
    }
    __u32 *state = bpf_map_lookup_elem(&backend_states, &flow.backend);
    if (state == NULL || *state >= BACKEND_STATE_COUNT)
    {
        return record_result(RESULT_CONFIG_ERROR, bytes, XDP_ABORTED);
    }
    if (*state == BACKEND_DOWN)
    {
        return record_result(RESULT_DOWN, bytes, XDP_DROP);
    }
    rewrite_packet(ip, udp, backend.ipv4, 0);
    __builtin_memcpy(ethernet->h_source, backend.interface.mac, ETH_ALEN);
    __builtin_memcpy(ethernet->h_dest, backend.destination_mac, ETH_ALEN);
    return redirect_packet(backend.interface.ifindex, result, bytes);
}

/// <summary>Reverse-translates only replies from the flow's selected backend.</summary>
static __always_inline int return_packet(struct ethhdr *ethernet, struct iphdr *ip,
                                         struct udphdr *udp, __u32 backend_id, __u64 bytes)
{
    if (backend_id >= LB_BACKENDS)
    {
        return record_result(RESULT_CONFIG_ERROR, bytes, XDP_ABORTED);
    }
    // Keep this checked array access ahead of the flow/state lookup helpers.
    struct lb_backend backend = configuration.backends[backend_id];
    struct lb_flow_key key = {.client_ipv4 = ip->daddr, .client_port = udp->dest};
    struct lb_flow *stored = bpf_map_lookup_elem(&flows, &key);
    if (stored == NULL)
    {
        return record_result(RESULT_NO_FLOW, bytes, XDP_DROP);
    }
    struct lb_flow flow = *stored;
    if (flow.backend != backend_id || !same_mac(ethernet->h_source, backend.destination_mac))
    {
        return record_result(RESULT_MISMATCH, bytes, XDP_DROP);
    }
    __u32 *state = bpf_map_lookup_elem(&backend_states, &backend_id);
    if (state == NULL || *state >= BACKEND_STATE_COUNT)
    {
        return record_result(RESULT_CONFIG_ERROR, bytes, XDP_ABORTED);
    }
    if (*state == BACKEND_DOWN)
    {
        return record_result(RESULT_DOWN, bytes, XDP_DROP);
    }
    struct lb_interface frontend = configuration.frontend;
    rewrite_packet(ip, udp, configuration.vip, 1);
    __builtin_memcpy(ethernet->h_source, frontend.mac, ETH_ALEN);
    __builtin_memcpy(ethernet->h_dest, flow.client_mac, ETH_ALEN);
    return redirect_packet(frontend.ifindex, RESULT_REPLY, bytes);
}

/// <summary>Parses lab IPv4 UDP traffic and dispatches forward or reverse NAT.</summary>
/// <param name="ctx">Ingress packet boundaries and receiving lab interface index.</param>
/// <returns>PASS for unrelated traffic, REDIRECT for selected traffic, or a counted drop/abort.</returns>
SEC("xdp")
int balance_udp(struct xdp_md *ctx)
{
    void *data = (void *)(long)ctx->data;
    void *data_end = (void *)(long)ctx->data_end;
    __u64 bytes = (__u64)((char *)data_end - (char *)data);
    int frontend = ctx->ingress_ifindex == configuration.frontend.ifindex;
    __u32 backend_id = 0;
    if (!frontend)
    {
        if (ctx->ingress_ifindex == configuration.backends[0].interface.ifindex)
        {
            backend_id = 0;
        }
        else if (ctx->ingress_ifindex == configuration.backends[1].interface.ifindex)
        {
            backend_id = 1;
        }
        else
        {
            return record_result(RESULT_CONFIG_ERROR, bytes, XDP_ABORTED);
        }
    }
    struct ethhdr *ethernet = data;
    if ((void *)(ethernet + 1) > data_end)
    {
        return record_result(RESULT_MALFORMED, bytes, XDP_DROP);
    }
    // ARP must reach the normal stack for VIP/gateway neighbor resolution.
    // IPv6, VLANs, and other Ethernet protocols are outside this IPv4 lab.
    if (ethernet->h_proto != bpf_htons(ETH_P_IP))
    {
        return record_result(RESULT_PASS, bytes, XDP_PASS);
    }
    struct iphdr *ip = (void *)(ethernet + 1);
    if ((void *)(ip + 1) > data_end)
    {
        return record_result(RESULT_MALFORMED, bytes, XDP_DROP);
    }
    __u32 ip_bytes = bpf_ntohs(ip->tot_len);
    __u32 header_bytes = (__u32)ip->ihl * 4;
    if (ip->version != 4 || header_bytes < sizeof(*ip) ||
        ip_bytes < header_bytes || (void *)ip + ip_bytes > data_end)
    {
        return record_result(RESULT_MALFORMED, bytes, XDP_DROP);
    }
    if (ip->protocol != IPPROTO_UDP)
    {
        return record_result(RESULT_PASS, bytes, XDP_PASS);
    }
    if (frontend)
    {
        if (ip->daddr != configuration.vip)
        {
            return record_result(RESULT_PASS, bytes, XDP_PASS);
        }
    }
    else
    {
        if (ip->saddr != configuration.backends[backend_id].ipv4 ||
            (bpf_ntohl(ip->daddr) & 0xffffff00U) !=
            (bpf_ntohl(configuration.vip) & 0xffffff00U))
        {
            return record_result(RESULT_PASS, bytes, XDP_PASS);
        }
    }
    if (bpf_ntohs(ip->frag_off) & 0x3fff)
    {
        return record_result(RESULT_FRAGMENT, bytes, XDP_DROP);
    }
    if (header_bytes != sizeof(*ip))
    {
        return record_result(RESULT_OPTIONS, bytes, XDP_DROP);
    }
    struct udphdr *udp = (void *)(ip + 1);
    if ((void *)(udp + 1) > data_end || ip_bytes < sizeof(*ip) + sizeof(*udp) ||
        bpf_ntohs(udp->len) < sizeof(*udp) ||
        bpf_ntohs(udp->len) > ip_bytes - sizeof(*ip))
    {
        return record_result(RESULT_MALFORMED, bytes, XDP_DROP);
    }
    if ((frontend ? udp->dest : udp->source) != bpf_htons(LB_SERVICE_PORT))
    {
        return record_result(RESULT_PASS, bytes, XDP_PASS);
    }
    if (ip_bytes > LB_MTU)
    {
        return record_result(RESULT_OVERSIZE, bytes, XDP_DROP);
    }
    if (ip->ttl <= 1)
    {
        // This demonstrator drops rather than generating ICMP Time Exceeded.
        return record_result(RESULT_TTL, bytes, XDP_DROP);
    }
    return frontend ? forward_packet(ethernet, ip, udp, bytes)
                    : return_packet(ethernet, ip, udp, backend_id, bytes);
}

/// <summary>Enables native veth peer reception without changing endpoint packets.</summary>
SEC("xdp")
int pass_endpoint(struct xdp_md *context)
{
    (void)context;
    return XDP_PASS;
}

char LICENSE[] SEC("license") = "Dual MIT/GPL";
