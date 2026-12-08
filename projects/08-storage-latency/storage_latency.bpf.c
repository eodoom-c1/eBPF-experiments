// SPDX-License-Identifier: (MIT OR GPL-2.0-only)
#include "vmlinux.h"
#include <linux/errno.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>
#include <bpf/bpf_tracing.h>

#include "storage_latency.h"

// Set through skeleton->rodata before load; BPF cannot change these filters.
const volatile __u32 target_tgid;
const volatile __u32 selected_major;
const volatile __u32 selected_minor;

struct active_call
{
    __u64 started_ns;
    __u64 cgroup_id;
    __u32 operation;
    __u32 reserved;
};

struct request_state
{
    __u64 inserted_ns;
    __u64 issued_ns;
    __u64 cgroup_id;
    __u32 operation;
    __u32 bytes;
    __u32 failed;
    __u32 reserved;
};

// Both correlations are shared: threads and requests can change CPUs.
struct
{
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, STORAGE_MAX_CALLS);
    __type(key, __u64);
    __type(value, struct active_call);
} active_calls SEC(".maps");

struct
{
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, STORAGE_MAX_REQUESTS);
    __type(key, __u64);
    __type(value, struct request_state);
} requests SEC(".maps");

struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, (OP_COUNT - 1) * STORAGE_BUCKETS);
    __type(key, __u32);
    __type(value, struct storage_totals);
} syscall_histogram SEC(".maps");

struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, PHASE_COUNT * OP_COUNT * STORAGE_BUCKETS);
    __type(key, __u32);
    __type(value, struct storage_totals);
} block_histogram SEC(".maps");

struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_HASH);
    __uint(max_entries, STORAGE_MAX_CGROUPS);
    __type(key, struct storage_cgroup_key);
    __type(value, struct storage_totals);
} cgroup_totals SEC(".maps");

struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, DIAG_COUNT);
    __type(key, __u32);
    __type(value, __u64);
} diagnostics SEC(".maps");

/// <summary>Atomically increments one current-CPU diagnostic counter.</summary>
/// <param name="key">The diagnostic array index.</param>
static __always_inline void count_diagnostic(__u32 key)
{
    __u64 *count = bpf_map_lookup_elem(&diagnostics, &key);
    if (count != NULL)
    {
        __sync_fetch_and_add(count, 1);
    }
    else
    {
        bpf_printk("p8_storage diagnostic lookup failed: %u", key);
    }
}

/// <summary>Maps elapsed nanoseconds to the same logarithmic microsecond bins as Project 3.</summary>
/// <param name="elapsed_ns">Nonnegative elapsed interval.</param>
/// <returns>Zero for [0,2) us, then power-of-two buckets, saturating at bucket 31.</returns>
static __always_inline __u32 latency_bucket(__u64 elapsed_ns)
{
    __u64 microseconds = elapsed_ns / 1000;
    __u32 bucket = 0;
    for (int step = 0; step < STORAGE_BUCKETS - 1; step++)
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

/// <summary>Adds one observation, protecting same-CPU interrupted updates.</summary>
/// <param name="value">Live per-CPU map value.</param>
/// <param name="elapsed_ns">Interval weight in nanoseconds.</param>
/// <param name="bytes">Transferred syscall bytes or last-dispatch request bytes.</param>
/// <param name="failed">Whether this observation reported an error.</param>
static __always_inline void add_totals(struct storage_totals *value, __u64 elapsed_ns,
                                       __u64 bytes, __u32 failed)
{
    __sync_fetch_and_add(&value->count, 1);
    __sync_fetch_and_add(&value->failed, failed != 0);
    __sync_fetch_and_add(&value->total_ns, elapsed_ns);
    __sync_fetch_and_add(&value->bytes, bytes);
}

/// <summary>Records a latency in one row of a per-CPU histogram array.</summary>
/// <param name="map">Statically selected syscall or block histogram map.</param>
/// <param name="row">Operation/phase row before the bucket dimension.</param>
/// <param name="elapsed_ns">Elapsed interval to classify.</param>
/// <param name="bytes">Observation's byte count.</param>
/// <param name="failed">Observation's error flag.</param>
static __always_inline void record_histogram(void *map, __u32 row, __u64 elapsed_ns,
                                            __u64 bytes, __u32 failed)
{
    __u32 key = row * STORAGE_BUCKETS + latency_bucket(elapsed_ns);
    struct storage_totals *value = bpf_map_lookup_elem(map, &key);
    if (value == NULL)
    {
        count_diagnostic(DIAG_HISTOGRAM_FAILURE);
        return;
    }
    add_totals(value, elapsed_ns, bytes, failed);
}

/// <summary>Starts a target thread's synchronous syscall observation.</summary>
/// <param name="operation">One of the four observed syscall kinds.</param>
/// <returns>Zero without changing syscall behavior.</returns>
static __always_inline int enter_call(__u32 operation)
{
    __u64 identity = bpf_get_current_pid_tgid();
    if ((__u32)(identity >> 32) != target_tgid)
    {
        return 0;
    }
    struct active_call call =
    {
        .started_ns = bpf_ktime_get_ns(),
        .cgroup_id = bpf_get_current_cgroup_id(),
        .operation = operation
    };
    if (bpf_map_lookup_elem(&active_calls, &identity) != NULL)
    {
        count_diagnostic(DIAG_REPLACED_STATE);
    }
    if (bpf_map_update_elem(&active_calls, &identity, &call, BPF_ANY) != 0)
    {
        count_diagnostic(DIAG_CALL_FAILURE);
    }
    return 0;
}

/// <summary>Finishes a target syscall and removes its context before recording latency.</summary>
/// <param name="ctx">Syscall exit data containing a signed return value.</param>
/// <returns>Zero without changing the result.</returns>
static __always_inline int exit_call(struct trace_event_raw_sys_exit *ctx)
{
    __u64 identity = bpf_get_current_pid_tgid();
    if ((__u32)(identity >> 32) != target_tgid)
    {
        return 0;
    }
    struct active_call *stored = bpf_map_lookup_elem(&active_calls, &identity);
    if (stored == NULL)
    {
        count_diagnostic(DIAG_UNMATCHED_EXIT);
        return 0;
    }
    struct active_call call = *stored;
    if (bpf_map_delete_elem(&active_calls, &identity) != 0)
    {
        count_diagnostic(DIAG_CLEANUP_FAILURE);
    }
    __u64 now = bpf_ktime_get_ns();
    if (now < call.started_ns)
    {
        count_diagnostic(DIAG_CLOCK_FAILURE);
        return 0;
    }
    __s64 result = ctx->ret;
    __u64 bytes = result > 0 && (call.operation == OP_PREAD || call.operation == OP_PWRITE)
        ? (__u64)result : 0;
    record_histogram(&syscall_histogram, call.operation - 1,
                      now - call.started_ns, bytes, result < 0);
    return 0;
}

/// <summary>Observes pread64 entry.</summary>
SEC("tracepoint/syscalls/sys_enter_pread64")
int enter_pread(void *ctx)
{
    (void)ctx;
    return enter_call(OP_PREAD);
}

/// <summary>Observes pread64 exit.</summary>
SEC("tracepoint/syscalls/sys_exit_pread64")
int exit_pread(struct trace_event_raw_sys_exit *ctx)
{
    return exit_call(ctx);
}

/// <summary>Observes pwrite64 entry.</summary>
SEC("tracepoint/syscalls/sys_enter_pwrite64")
int enter_pwrite(void *ctx)
{
    (void)ctx;
    return enter_call(OP_PWRITE);
}

/// <summary>Observes pwrite64 exit.</summary>
SEC("tracepoint/syscalls/sys_exit_pwrite64")
int exit_pwrite(struct trace_event_raw_sys_exit *ctx)
{
    return exit_call(ctx);
}

/// <summary>Observes fsync entry.</summary>
SEC("tracepoint/syscalls/sys_enter_fsync")
int enter_fsync(void *ctx)
{
    (void)ctx;
    return enter_call(OP_FSYNC);
}

/// <summary>Observes fsync exit.</summary>
SEC("tracepoint/syscalls/sys_exit_fsync")
int exit_fsync(struct trace_event_raw_sys_exit *ctx)
{
    return exit_call(ctx);
}

/// <summary>Observes fdatasync entry.</summary>
SEC("tracepoint/syscalls/sys_enter_fdatasync")
int enter_fdatasync(void *ctx)
{
    (void)ctx;
    return enter_call(OP_FDATASYNC);
}

/// <summary>Observes fdatasync exit.</summary>
SEC("tracepoint/syscalls/sys_exit_fdatasync")
int exit_fdatasync(struct trace_event_raw_sys_exit *ctx)
{
    return exit_call(ctx);
}

/// <summary>Matches the request queue's whole-disk device, without exporting kernel pointers.</summary>
/// <param name="rq">Live block request passed by a typed tracepoint.</param>
/// <returns>One for the selected queue, otherwise zero; read faults are counted.</returns>
static __always_inline int selected_request(struct request *rq)
{
    struct request_queue *queue = NULL;
    struct gendisk *disk = NULL;
    __u32 major = 0;
    __u32 minor = 0;
    if (bpf_core_read(&queue, sizeof(queue), &rq->q) != 0)
    {
        count_diagnostic(DIAG_READ_FAILURE);
        return 0;
    }
    // Not every request queue has an associated block disk.
    if (queue == NULL)
    {
        return 0;
    }
    if (bpf_core_read(&disk, sizeof(disk), &queue->disk) != 0)
    {
        count_diagnostic(DIAG_READ_FAILURE);
        return 0;
    }
    if (disk == NULL)
    {
        return 0;
    }
    if (bpf_core_read(&major, sizeof(major), &disk->major) != 0 ||
        bpf_core_read(&minor, sizeof(minor), &disk->first_minor) != 0)
    {
        count_diagnostic(DIAG_READ_FAILURE);
        return 0;
    }
    return major == selected_major && minor == selected_minor;
}

/// <summary>Saves a target syscall context only when that thread is actually submitting.</summary>
/// <param name="state">Zeroed new request state receiving operation/cgroup labels.</param>
static __always_inline void capture_origin(struct request_state *state)
{
    __u64 identity = bpf_get_current_pid_tgid();
    if ((__u32)(identity >> 32) != target_tgid)
    {
        return;
    }
    struct active_call *call = bpf_map_lookup_elem(&active_calls, &identity);
    if (call != NULL)
    {
        state->operation = call->operation;
        state->cgroup_id = call->cgroup_id;
    }
}

/// <summary>Removes request tracking without retaining a pointer to deleted map storage.</summary>
/// <param name="key">Kernel request address used only as an internal correlation key.</param>
static __always_inline void delete_request(__u64 key)
{
    long error = bpf_map_delete_elem(&requests, &key);
    if (error != 0 && error != -ENOENT)
    {
        count_diagnostic(DIAG_CLEANUP_FAILURE);
    }
}

/// <summary>Records the latest observed queue insertion and its submission context.</summary>
/// <param name="rq">Request about to enter the selected queue.</param>
SEC("tp_btf/block_rq_insert")
int BPF_PROG(on_insert, struct request *rq)
{
    (void)ctx;
    if (!selected_request(rq))
    {
        return 0;
    }
    __u64 key = (__u64)rq;
    struct request_state state = {.inserted_ns = bpf_ktime_get_ns()};
    capture_origin(&state);
    if (bpf_map_lookup_elem(&requests, &key) != NULL)
    {
        count_diagnostic(DIAG_REPLACED_STATE);
    }
    if (bpf_map_update_elem(&requests, &key, &state, BPF_ANY) != 0)
    {
        count_diagnostic(DIAG_REQUEST_FAILURE);
    }
    return 0;
}

/// <summary>Starts the current dispatch segment, including direct dispatch without insertion.</summary>
/// <param name="rq">Request passed to the device driver.</param>
SEC("tp_btf/block_rq_issue")
int BPF_PROG(on_issue, struct request *rq)
{
    (void)ctx;
    if (!selected_request(rq))
    {
        return 0;
    }
    __u64 now = bpf_ktime_get_ns();
    __u64 key = (__u64)rq;
    __u32 bytes = 0;
    if (bpf_core_read(&bytes, sizeof(bytes), &rq->__data_len) != 0)
    {
        count_diagnostic(DIAG_READ_FAILURE);
        delete_request(key);
        return 0;
    }
    struct request_state *stored = bpf_map_lookup_elem(&requests, &key);
    if (stored != NULL && stored->issued_ns == 0)
    {
        stored->issued_ns = now;
        stored->bytes = bytes;
        return 0;
    }

    // A missing insert is normal for direct dispatch. Never invent zero queue
    // latency. An unexpected second issue resets, rather than stretching, time.
    if (stored != NULL)
    {
        count_diagnostic(DIAG_REPLACED_STATE);
    }
    count_diagnostic(DIAG_MISSING_INSERT);
    struct request_state state = {.issued_ns = now, .bytes = bytes};
    capture_origin(&state);
    if (bpf_map_update_elem(&requests, &key, &state, BPF_ANY) != 0)
    {
        count_diagnostic(DIAG_REQUEST_FAILURE);
    }
    return 0;
}

/// <summary>Aggregates matched last-dispatch completions by captured cgroup context.</summary>
/// <param name="state">Completed request segment's saved origin and byte count.</param>
/// <param name="elapsed_ns">Last issue to final completion interval.</param>
static __always_inline void record_cgroup(const struct request_state *state, __u64 elapsed_ns)
{
    if (state->operation == OP_UNATTRIBUTED)
    {
        return;
    }
    struct storage_cgroup_key key =
    {
        .cgroup_id = state->cgroup_id,
        .operation = state->operation
    };
    struct storage_totals *value = bpf_map_lookup_elem(&cgroup_totals, &key);
    if (value == NULL)
    {
        struct storage_totals initial = {0};
        long error = bpf_map_update_elem(&cgroup_totals, &key, &initial, BPF_NOEXIST);
        if (error != 0 && error != -EEXIST)
        {
            count_diagnostic(DIAG_CGROUP_FAILURE);
            return;
        }
        value = bpf_map_lookup_elem(&cgroup_totals, &key);
        if (value == NULL)
        {
            count_diagnostic(DIAG_CGROUP_FAILURE);
            return;
        }
    }
    add_totals(value, elapsed_ns, state->bytes, state->failed);
}

/// <summary>Retains partial completions and records only the final completion of a dispatch.</summary>
/// <param name="rq">Request whose remaining byte count has not yet been reduced.</param>
/// <param name="error">Block-layer status, zero on success; not a userspace errno.</param>
/// <param name="nr_bytes">Bytes completed by this particular event.</param>
SEC("tp_btf/block_rq_complete")
int BPF_PROG(on_complete, struct request *rq, blk_status_t error, unsigned int nr_bytes)
{
    (void)ctx;
    __u64 key = (__u64)rq;
    struct request_state *stored = bpf_map_lookup_elem(&requests, &key);
    if (stored == NULL)
    {
        if (selected_request(rq))
        {
            count_diagnostic(DIAG_UNMATCHED_COMPLETE);
        }
        return 0;
    }
    __u32 remaining = 0;
    struct bio *bio = NULL;
    if (bpf_core_read(&remaining, sizeof(remaining), &rq->__data_len) != 0 ||
        bpf_core_read(&bio, sizeof(bio), &rq->bio) != 0)
    {
        count_diagnostic(DIAG_READ_FAILURE);
        delete_request(key);
        return 0;
    }
    if (error != 0)
    {
        stored->failed = 1;
    }
    // blk_update_request traces BEFORE changing __data_len. Comparing with the
    // current remainder distinguishes partial completion from the final event.
    // No bio means blk_update_request is already final. A zero-byte flush can
    // also legitimately finish with nr_bytes == remaining == 0.
    if (bio != NULL && nr_bytes < remaining)
    {
        count_diagnostic(DIAG_PARTIAL_COMPLETE);
        return 0;
    }
    struct request_state state = *stored;
    __u64 now = bpf_ktime_get_ns();
    delete_request(key);
    if (state.issued_ns == 0)
    {
        count_diagnostic(DIAG_UNMATCHED_COMPLETE);
        return 0;
    }
    if (now < state.issued_ns ||
        (state.inserted_ns != 0 && state.issued_ns < state.inserted_ns))
    {
        count_diagnostic(DIAG_CLOCK_FAILURE);
        return 0;
    }
    __u64 elapsed = now - state.issued_ns;
    record_histogram(&block_histogram, PHASE_ISSUE_COMPLETE * OP_COUNT + state.operation,
                      elapsed, state.bytes, state.failed);
    if (state.inserted_ns != 0)
    {
        record_histogram(&block_histogram, PHASE_QUEUE * OP_COUNT + state.operation,
                          state.issued_ns - state.inserted_ns, state.bytes, state.failed);
    }
    record_cgroup(&state, elapsed);
    return 0;
}

/// <summary>Discards an interrupted dispatch segment rather than calling it completed service.</summary>
/// <param name="rq">Request being requeued; a later insert/issue starts a fresh segment.</param>
SEC("tp_btf/block_rq_requeue")
int BPF_PROG(on_requeue, struct request *rq)
{
    (void)ctx;
    if (selected_request(rq))
    {
        count_diagnostic(DIAG_REQUEUE);
        delete_request((__u64)rq);
    }
    return 0;
}

/// <summary>Removes a merged-away request before its pointer can be freed and reused.</summary>
/// <param name="rq">Merge victim, not the surviving request.</param>
SEC("tp_btf/block_rq_merge")
int BPF_PROG(on_merge, struct request *rq)
{
    (void)ctx;
    if (selected_request(rq))
    {
        count_diagnostic(DIAG_MERGE);
        delete_request((__u64)rq);
    }
    return 0;
}

/// <summary>Cleans a thread's unfinished syscall context on task exit.</summary>
SEC("tracepoint/sched/sched_process_exit")
int on_thread_exit(void *ctx)
{
    (void)ctx;
    __u64 identity = bpf_get_current_pid_tgid();
    long error = bpf_map_delete_elem(&active_calls, &identity);
    if (error == 0)
    {
        count_diagnostic(DIAG_ABANDONED_CALL);
    }
    else if (error != -ENOENT)
    {
        count_diagnostic(DIAG_CLEANUP_FAILURE);
    }
    return 0;
}

char LICENSE[] SEC("license") = "Dual MIT/GPL";
