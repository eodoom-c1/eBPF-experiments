// SPDX-License-Identifier: MIT
#ifndef TCP_WATCH_H
#define TCP_WATCH_H

#ifndef __VMLINUX_H__
#include <linux/types.h>
#endif

#define MAX_TRACKED_CONNECTIONS 8192
#define EVENT_BUFFER_BYTES (1U << 20)
#define TCP_WATCH_COMM_LENGTH 16

// Address-family macros are not emitted in vmlinux.h's BTF-derived types.
// These are Linux's AF_INET and AF_INET6 values, shared with the event reader.
enum tcp_watch_family
{
    TCP_WATCH_IPV4 = 2,
    TCP_WATCH_IPV6 = 10
};

enum tcp_event_kind
{
    TCP_EVENT_ATTEMPT = 1,
    TCP_EVENT_CONNECTED,
    TCP_EVENT_FAILED,
    TCP_EVENT_CLOSED
};

// Capture the initiating context once. Later transitions can happen in softirq
// context, where the currently running task is not the initiating application.
struct connection_origin
{
    __u64 started_ns;
    __u32 tgid;
    __u32 tid;
    char comm[TCP_WATCH_COMM_LENGTH];
};

// Addresses stay in network byte order for inet_ntop. Ports are already in
// host byte order in this tracepoint. IPv4 uses the first four address bytes.
// No kernel socket pointers or application payloads are exported.
struct tcp_event
{
    __u64 observed_ns;
    struct connection_origin origin;
    __u16 family;
    __u16 source_port;
    __u16 destination_port;
    __u16 kind;
    __u8 source_address[16];
    __u8 destination_address[16];
};

// This 32-byte value is also the eight-byte-aligned per-CPU lookup stride.
struct watch_diagnostics
{
    __u64 ring_drops;
    __u64 tracking_failures;
    __u64 cleanup_failures;
    __u64 comm_failures;
};

#endif
