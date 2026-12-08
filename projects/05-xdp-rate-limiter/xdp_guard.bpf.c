// SPDX-License-Identifier: (MIT OR GPL-2.0-only)
#include <linux/bpf.h>
#include <linux/if_ether.h>
#include <linux/in.h>
#include <linux/ip.h>
#include <linux/udp.h>
#include <bpf/bpf_endian.h>
#include <bpf/bpf_helpers.h>

#include "xdp_guard.h"

// BTF describes this top-level spinlock to the verifier. The kernel initializes
// the array value, including the lock, to zero; userspace never writes it.
struct rate_window
{
    struct bpf_spin_lock lock;
    __u32 accepted;
    __u64 started_ns;
};

// __uint and __type describe map metadata. libbpf creates the actual maps during
// load. Unlike tracing events, these counters are updated directly per packet.
struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, PACKET_CLASS_COUNT);
    __type(key, __u32);
    __type(value, struct packet_count);
} statistics SEC(".maps");

// The loader writes packets/second before attachment. Zero means pass-only.
// BPF_F_RDONLY_PROG prevents the BPF program from modifying this configuration;
// it does not prevent the userspace loader from setting it.
struct
{
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __uint(map_flags, BPF_F_RDONLY_PROG);
    __type(key, __u32);
    __type(value, __u32);
} rate_config SEC(".maps");

// One shared budget for selected traffic on the lab interface, not one budget
// per CPU. Separate per-CPU budgets would multiply the aggregate allowed rate.
struct
{
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, struct rate_window);
} rate_state SEC(".maps");

/// <summary>Accounts for a packet on this CPU and returns its XDP action.</summary>
/// <param name="classification">Index selecting the packet's single counter pair.</param>
/// <param name="bytes">Bytes visible between XDP data and data_end.</param>
/// <param name="action">XDP_PASS, XDP_DROP, or XDP_ABORTED.</param>
/// <returns>The requested action, or XDP_ABORTED after an unexpected lookup failure.</returns>
static __always_inline int record_result(__u32 classification, __u64 bytes, int action)
{
    // Inside BPF this returns the current CPU's live map value, not a copy.
    struct packet_count *count = bpf_map_lookup_elem(&statistics, &classification);
    if (count == NULL)
    {
        bpf_printk("p5_xdp statistics lookup failed: %u", classification);
        return XDP_ABORTED;
    }

    count->packets++;
    count->bytes += bytes;
    return action;
}

/// <summary>Applies the shared fixed-window budget to one selected IPv4 UDP packet.</summary>
/// <param name="bytes">Packet length for the eventual pass/drop accounting.</param>
/// <returns>XDP_PASS within budget or with limiting disabled; XDP_DROP over budget.</returns>
/// <remarks>
/// Invalid internal map access returns XDP_ABORTED and emits a diagnostic.
/// The clock is read before locking because helpers cannot be called while locked.
/// </remarks>
static __always_inline int limit_selected_packet(__u64 bytes)
{
    __u32 key = 0;
    __u32 *configured_rate = bpf_map_lookup_elem(&rate_config, &key);

    if (configured_rate == NULL)
    {
        bpf_printk("p5_xdp configuration lookup failed");
        return record_result(PACKET_ABORTED, bytes, XDP_ABORTED);
    }

    __u32 limit = *configured_rate;
    if (limit == 0)
    {
        return record_result(PACKET_SELECTED_PASS, bytes, XDP_PASS);
    }

    struct rate_window *window = bpf_map_lookup_elem(&rate_state, &key);
    if (window == NULL)
    {
        bpf_printk("p5_xdp rate-state lookup failed");
        return record_result(PACKET_ABORTED, bytes, XDP_ABORTED);
    }

    __u64 now = bpf_ktime_get_ns();
    int drop = 0;

    // Protect the check and increment together so two CPUs cannot both spend
    // the same final slot. No other helper/BPF function calls occur inside.
    bpf_spin_lock(&window->lock);

    // A CPU can obtain its timestamp early but acquire the lock late. Test
    // now >= started_ns before subtracting so that cannot underflow/reset it.
    if (window->started_ns == 0 ||
        (now >= window->started_ns && now - window->started_ns >= RATE_WINDOW_NS))
    {
        window->started_ns = now;
        window->accepted = 0;
    }

    if (window->accepted < limit)
    {
        window->accepted++;
    }
    else
    {
        drop = 1;
    }

    bpf_spin_unlock(&window->lock);

    // Map lookup/accounting happens only after releasing the shared lock.
    return record_result(drop ? PACKET_RATE_DROP : PACKET_SELECTED_PASS,
                         bytes, drop ? XDP_DROP : XDP_PASS);
}

/// <summary>Classifies ingress Ethernet frames and optionally limits selected UDP.</summary>
/// <param name="ctx">XDP context containing packet-boundary addresses.</param>
/// <returns>An XDP action that determines whether this frame continues or is dropped.</returns>
/// <remarks>
/// Only untagged, nonfragmented IPv4 UDP to LIMITED_UDP_PORT is rate-limited.
/// Other traffic, including unsupported or malformed parsed headers, is passed.
/// </remarks>
SEC("xdp")
int classify_packet(struct xdp_md *ctx)
{
    // These are packet pointers, not pointers into tracepoint event data.
    // Every header must fit within data_end before any of its fields are read.
    void *data = (void *)(long)ctx->data;
    void *data_end = (void *)(long)ctx->data_end;
    __u64 bytes = (__u64)((char *)data_end - (char *)data);
    struct ethhdr *ethernet = data;

    if ((void *)(ethernet + 1) > data_end)
    {
        return record_result(PACKET_MALFORMED, bytes, XDP_PASS);
    }

    // Ethernet fields are network byte order. Convert before comparing numeric
    // protocol constants; no DNS or packet copying is needed.
    __u16 protocol = bpf_ntohs(ethernet->h_proto);
    if (protocol == ETH_P_ARP)
    {
        return record_result(PACKET_ARP, bytes, XDP_PASS);
    }

    if (protocol == ETH_P_IPV6)
    {
        return record_result(PACKET_IPV6, bytes, XDP_PASS);
    }

    if (protocol == ETH_P_8021Q || protocol == ETH_P_8021AD)
    {
        return record_result(PACKET_UNSUPPORTED, bytes, XDP_PASS);
    }

    if (protocol != ETH_P_IP)
    {
        return record_result(PACKET_OTHER, bytes, XDP_PASS);
    }

    struct iphdr *ip = (void *)(ethernet + 1);
    if ((void *)(ip + 1) > data_end)
    {
        return record_result(PACKET_MALFORMED, bytes, XDP_PASS);
    }

    // IHL counts four-byte words; options make the IPv4 header longer than 20
    // bytes. Validate both the header and advertised IP length before parsing UDP.
    __u32 header_bytes = (__u32)ip->ihl * 4;
    __u32 ip_bytes = bpf_ntohs(ip->tot_len);
    if (ip->version != 4 || header_bytes < sizeof(*ip) ||
        ip_bytes < header_bytes || (void *)ip + header_bytes > data_end ||
        (void *)ip + ip_bytes > data_end)
    {
        return record_result(PACKET_MALFORMED, bytes, XDP_PASS);
    }

    // Mask the MF flag and fragment offset, but not DF. Later fragments need not
    // contain a UDP header; treating their payload as a header would be wrong.
    if (bpf_ntohs(ip->frag_off) & 0x3fff)
    {
        return record_result(PACKET_UNSUPPORTED, bytes, XDP_PASS);
    }

    if (ip->protocol == IPPROTO_TCP)
    {
        return record_result(PACKET_IPV4_TCP, bytes, XDP_PASS);
    }

    if (ip->protocol != IPPROTO_UDP)
    {
        return record_result(PACKET_OTHER, bytes, XDP_PASS);
    }

    struct udphdr *udp = (void *)ip + header_bytes;
    if (ip_bytes - header_bytes < sizeof(*udp) || (void *)(udp + 1) > data_end)
    {
        return record_result(PACKET_MALFORMED, bytes, XDP_PASS);
    }

    __u32 udp_bytes = bpf_ntohs(udp->len);
    if (udp_bytes < sizeof(*udp) || udp_bytes > ip_bytes - header_bytes)
    {
        return record_result(PACKET_MALFORMED, bytes, XDP_PASS);
    }

    if (udp->dest != bpf_htons(LIMITED_UDP_PORT))
    {
        return record_result(PACKET_IPV4_UDP_OTHER, bytes, XDP_PASS);
    }

    return limit_selected_packet(bytes);
}

char LICENSE[] SEC("license") = "Dual MIT/GPL";
