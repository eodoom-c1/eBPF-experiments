// SPDX-License-Identifier: MIT
#ifndef STORAGE_LATENCY_H
#define STORAGE_LATENCY_H

#ifndef __VMLINUX_H__
#include <linux/types.h>
#endif

#define STORAGE_BUCKETS 32
#define STORAGE_MAX_CALLS 4096
#define STORAGE_MAX_REQUESTS 16384
#define STORAGE_MAX_CGROUPS 256

enum storage_operation
{
    OP_UNATTRIBUTED,
    OP_PREAD,
    OP_PWRITE,
    OP_FSYNC,
    OP_FDATASYNC,
    OP_COUNT
};

enum storage_phase
{
    PHASE_QUEUE,
    PHASE_ISSUE_COMPLETE,
    PHASE_COUNT
};

enum storage_diagnostic
{
    DIAG_CALL_FAILURE,
    DIAG_UNMATCHED_EXIT,
    DIAG_ABANDONED_CALL,
    DIAG_REQUEST_FAILURE,
    DIAG_READ_FAILURE,
    DIAG_MISSING_INSERT,
    DIAG_UNMATCHED_COMPLETE,
    DIAG_PARTIAL_COMPLETE,
    DIAG_REQUEUE,
    DIAG_MERGE,
    DIAG_REPLACED_STATE,
    DIAG_CGROUP_FAILURE,
    DIAG_CLEANUP_FAILURE,
    DIAG_HISTOGRAM_FAILURE,
    DIAG_CLOCK_FAILURE,
    DIAG_COUNT
};

// Each per-CPU value is an eight-byte-aligned 32-byte slot.
struct storage_totals
{
    __u64 count;
    __u64 failed;
    __u64 total_ns;
    __u64 bytes;
};

// This identifies an OBSERVED submission context, not exclusive ownership of
// every bio in a request: requests may merge I/O from different submitters.
struct storage_cgroup_key
{
    __u64 cgroup_id;
    __u32 operation;
    __u32 reserved;
};

#endif
