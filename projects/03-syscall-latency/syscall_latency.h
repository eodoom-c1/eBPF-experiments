// SPDX-License-Identifier: MIT
#ifndef SYSCALL_LATENCY_H
#define SYSCALL_LATENCY_H

// The BPF source includes generated vmlinux.h first, which already defines these
// types. Userspace instead obtains __u32 and __u64 from Linux's UAPI headers.
#ifndef __VMLINUX_H__
#include <linux/types.h>
#endif

#define MAX_INFLIGHT_CALLS 8192
#define LATENCY_BUCKETS 32

// Each CPU has its own counters for each latency bucket. Both fields are
// 64 bits, so sizeof also matches the map API's eight-byte-aligned CPU stride.
struct latency_counts
{
    __u64 succeeded;
    __u64 failed;
};

// These counters describe incomplete tracking, not openat return values.
// Four 64-bit fields also satisfy the per-CPU map's eight-byte slot alignment.
struct latency_diagnostics
{
    __u64 entry_failures;
    __u64 unmatched_exits;
    __u64 abandoned_entries;
    __u64 cleanup_failures;
};

#endif
