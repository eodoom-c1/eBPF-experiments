// SPDX-License-Identifier: (MIT OR GPL-2.0-only)
#include "vmlinux.h"
#include <linux/errno.h>
#include <bpf/bpf_helpers.h>

#include "syscall_latency.h"

// __uint and __type describe map metadata in BTF; libbpf creates the actual
// kernel maps at load time. They are not ordinary application-side structs.
//
// This hash is deliberately NOT per-CPU: a thread can migrate between syscall
// entry and exit. The packed TGID/TID identifies the same thread on either CPU.
struct
{
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, MAX_INFLIGHT_CALLS);
    __type(key, __u64);
    __type(value, __u64);
} start_times SEC(".maps");

// An array allocates every bucket up front. Each bucket has separate counters
// per possible CPU, avoiding cross-CPU contention while recording completions.
struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, LATENCY_BUCKETS);
    __type(key, __u32);
    __type(value, struct latency_counts);
} histogram SEC(".maps");

struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, struct latency_diagnostics);
} diagnostics SEC(".maps");

enum diagnostic_kind
{
    ENTRY_FAILURE,
    UNMATCHED_EXIT,
    ABANDONED_ENTRY,
    CLEANUP_FAILURE
};

/// <summary>Increments one tracking diagnostic on the current CPU.</summary>
/// <param name="kind">The tracking condition to record.</param>
/// <remarks>Diagnostic storage remains available even when start_times is full.</remarks>
static __always_inline void record_diagnostic(enum diagnostic_kind kind)
{
    __u32 key = 0;

    // Inside BPF, lookup returns a pointer to this CPU's live map value.
    // Index zero exists in this array; NULL would indicate an unexpected fault.
    struct latency_diagnostics *counts = bpf_map_lookup_elem(&diagnostics, &key);
    if (counts == NULL)
    {
        bpf_printk("p3_latency diagnostic map lookup failed");
        return;
    }

    switch (kind)
    {
        case ENTRY_FAILURE:
            counts->entry_failures++;
            break;
        case UNMATCHED_EXIT:
            counts->unmatched_exits++;
            break;
        case ABANDONED_ENTRY:
            counts->abandoned_entries++;
            break;
        case CLEANUP_FAILURE:
            counts->cleanup_failures++;
            break;
    }
}

/// <summary>Converts elapsed nanoseconds into a bounded logarithmic bucket.</summary>
/// <param name="elapsed_ns">Time between the entry and exit observations.</param>
/// <returns>
/// Zero for durations below 2 microseconds, then floor(log2(integer microseconds)),
/// capped at LATENCY_BUCKETS - 1 for very long calls.
/// </returns>
static __always_inline __u32 latency_bucket(__u64 elapsed_ns)
{
    __u64 microseconds = elapsed_ns / 1000;
    __u32 bucket = 0;

    // Right-shifting divides by two. Repeating until at most one remains
    // computes the base-two logarithm without floating-point operations.
    // The verifier can prove the fixed upper bound of 31 iterations without
    // requiring the compiler to unroll the loop (supported since Linux 5.3).
    for (int step = 0; step < LATENCY_BUCKETS - 1; step++)
    {
        if (microseconds <= 1)
        {
            break;
        }

        microseconds >>= 1;
        bucket++;
    }

    return bucket;
}

/// <summary>Stores a monotonic timestamp when a thread enters openat.</summary>
/// <param name="ctx">Unused syscall-entry tracepoint arguments.</param>
/// <returns>Zero; the observer does not change syscall execution.</returns>
SEC("tracepoint/syscalls/sys_enter_openat")
int record_openat_entry(void *ctx)
{
    (void)ctx;

    // This helper returns monotonic nanoseconds, excluding time suspended.
    // It measures elapsed time, not just time executing on a CPU.
    __u64 started_ns = bpf_ktime_get_ns();

    // Upper 32 bits: TGID. Lower 32 bits: TID. Unlike Project 2, different
    // threads must not share a key: their openat calls can overlap in time.
    __u64 identity = bpf_get_current_pid_tgid();

    // Copies the timestamp bytes into the hash; no stack pointer is retained.
    // BPF_ANY inserts or replaces. A thread has only one active syscall, so a
    // new entry can safely replace stale state left by an unobserved exit.
    // Failure is reported as a negative errno, not through userspace errno.
    if (bpf_map_update_elem(&start_times, &identity, &started_ns, BPF_ANY) != 0)
    {
        record_diagnostic(ENTRY_FAILURE);
    }

    return 0;
}

/// <summary>Correlates an openat exit, deletes its timestamp, and records latency.</summary>
/// <param name="ctx">Kernel tracepoint data containing the signed syscall result.</param>
/// <returns>Zero; observing a failure does not alter the syscall result.</returns>
SEC("tracepoint/syscalls/sys_exit_openat")
int record_openat_exit(struct trace_event_raw_sys_exit *ctx)
{
    __u64 finished_ns = bpf_ktime_get_ns();
    __u64 identity = bpf_get_current_pid_tgid();
    __u64 *started_ns = bpf_map_lookup_elem(&start_times, &identity);

    if (started_ns == NULL)
    {
        // Possible after an entry-map failure or attachment during an active
        // syscall. Do not invent a start time and record a bogus latency.
        record_diagnostic(UNMATCHED_EXIT);
        return 0;
    }

    // The lookup pointer refers to live map storage. Copy what we need BEFORE
    // deletion; that pointer must not be dereferenced after deleting its entry.
    __u64 elapsed_ns = finished_ns - *started_ns;
    if (bpf_map_delete_elem(&start_times, &identity) != 0)
    {
        record_diagnostic(CLEANUP_FAILURE);
    }

    __u32 bucket = latency_bucket(elapsed_ns);
    struct latency_counts *counts = bpf_map_lookup_elem(&histogram, &bucket);
    if (counts == NULL)
    {
        // Every bounded array index should exist. Keep unexpected loss visible.
        bpf_printk("p3_latency histogram lookup failed: %u", bucket);
        return 0;
    }

    // vmlinux.h gives this field a CO-RE relocation: libbpf adjusts its offset
    // using the running kernel's BTF. We do not hard-code the event layout.
    // openat returns a nonnegative descriptor on success, or a negative result.
    if (ctx->ret < 0)
    {
        counts->failed++;
    }
    else
    {
        counts->succeeded++;
    }

    return 0;
}

/// <summary>Removes any unfinished observation when its thread exits.</summary>
/// <param name="ctx">Unused scheduler process-exit tracepoint arguments.</param>
/// <returns>Zero; this observer does not affect task termination.</returns>
SEC("tracepoint/sched/sched_process_exit")
int cleanup_thread(void *ctx)
{
    (void)ctx;
    __u64 identity = bpf_get_current_pid_tgid();

    // sched_process_exit runs for threads, not only process leaders. Most have
    // no pending openat: -ENOENT is expected and does not indicate data loss.
    long error = bpf_map_delete_elem(&start_times, &identity);
    if (error == 0)
    {
        record_diagnostic(ABANDONED_ENTRY);
    }
    else if (error != -ENOENT)
    {
        record_diagnostic(CLEANUP_FAILURE);
    }

    return 0;
}

// The exceptional diagnostic paths use the GPL-restricted printing helper.
char LICENSE[] SEC("license") = "Dual MIT/GPL";
