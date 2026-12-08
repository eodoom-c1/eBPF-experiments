// SPDX-License-Identifier: MIT
#ifndef NATIVE_PROFILE_H
#define NATIVE_PROFILE_H

#ifndef __VMLINUX_H__
#include <linux/types.h>
#endif

#define PROFILE_STACK_DEPTH 127
#define PROFILE_MAX_STACKS 8192
#define PROFILE_MAX_GROUPS 8192
#define PROFILE_MAX_THREADS 4096

enum profile_kind
{
    PROFILE_CPU = 1,
    PROFILE_OFFCPU = 2
};

enum profile_diagnostic
{
    DIAG_CPU_SAMPLES,
    DIAG_OFFCPU_INTERVALS,
    DIAG_STACK_FAILURES,
    DIAG_AGGREGATE_FAILURES,
    DIAG_PENDING_FAILURES,
    DIAG_INCOMPLETE_INTERVALS,
    DIAG_CONTEXT_FAILURES,
    DIAG_CLEANUP_FAILURES,
    DIAG_COUNT
};

struct profile_config
{
    __u32 tgid;
    __u32 reserved;
    __u64 start_ticks;
    __u64 ns_per_tick;
};

// Negative stack IDs are helper error codes, not valid stack-map indices.
// Keep them in the key so a missing stack does not silently erase the sample.
struct profile_key
{
    __u32 kind;
    __s32 user_stack;
    __s32 kernel_stack;
    __u32 reserved;
};

// Per-CPU slots must be eight-byte aligned. This value already occupies 16 bytes.
// CPU: count = samples, time_ns = 0. Off-CPU: count = intervals, time_ns = elapsed.
struct profile_value
{
    __u64 count;
    __u64 time_ns;
};

typedef __u64 instruction_stack[PROFILE_STACK_DEPTH];

#endif
