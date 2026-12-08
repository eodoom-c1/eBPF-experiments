// SPDX-License-Identifier: MIT
#ifndef XDP_LB_H
#define XDP_LB_H

#include <linux/types.h>

#define LB_BACKENDS 2
#define LB_MAX_FLOWS 4096
#define LB_SERVICE_PORT 9090
#define LB_MTU 1500
#define LB_MARKER "ebpf-project10"

enum backend_state
{
    BACKEND_UP,
    BACKEND_DRAIN,
    BACKEND_DOWN,
    BACKEND_STATE_COUNT
};

enum lb_result
{
    RESULT_PASS,
    RESULT_NEW,
    RESULT_EXISTING,
    RESULT_REPLY,
    RESULT_MALFORMED,
    RESULT_FRAGMENT,
    RESULT_OPTIONS,
    RESULT_TTL,
    RESULT_OVERSIZE,
    RESULT_NO_BACKEND,
    RESULT_DOWN,
    RESULT_NO_FLOW,
    RESULT_INSERT_FAILURE,
    RESULT_MISMATCH,
    RESULT_CONFIG_ERROR,
    RESULT_REDIRECT_ERROR,
    RESULT_COUNT
};

struct lb_interface
{
    __u32 ifindex;
    __u8 mac[6];
    __u8 reserved[2];
};

struct lb_backend
{
    struct lb_interface interface;
    __be32 ipv4;
    __u8 destination_mac[6];
    __u8 reserved[2];
};

struct lb_config
{
    struct lb_interface frontend;
    __be32 vip;
    struct lb_backend backends[LB_BACKENDS];
};

// Protocol, VIP, and service port are implicit: this lab exposes ONE UDP service.
// Both directions can derive this key without a second, separately updated map.
struct lb_flow_key
{
    __be32 client_ipv4;
    __be16 client_port;
    __u16 reserved;
};

// Entries are immutable until the whole lab is restarted. No silent LRU eviction.
struct lb_flow
{
    __u32 backend;
    __u8 client_mac[6];
    __u8 reserved[2];
};

struct lb_count
{
    __u64 packets;
    __u64 bytes;
};

#endif
