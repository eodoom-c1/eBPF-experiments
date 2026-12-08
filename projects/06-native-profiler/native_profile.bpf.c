// SPDX-License-Identifier: (MIT OR GPL-2.0-only)
#include "vmlinux.h"
#include <linux/errno.h>
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>

#include "native_profile.h"

struct pending_interval
{
    __u64 started_ns;
    struct profile_key key;
};

struct
{
    __uint(type, BPF_MAP_TYPE_ARRAY);
    __uint(max_entries, 1);
    __uint(map_flags, BPF_F_RDONLY_PROG);
    __type(key, __u32);
    __type(value, struct profile_config);
} configuration SEC(".maps");

// Stack IDs refer to immutable call chains for this run. Do not request
// BPF_F_REUSE_STACKID: replacing a stack would corrupt existing aggregates.
struct
{
    __uint(type, BPF_MAP_TYPE_STACK_TRACE);
    __uint(max_entries, PROFILE_MAX_STACKS);
    __type(key, __u32);
    __type(value, instruction_stack);
} stacks SEC(".maps");

struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_HASH);
    __uint(max_entries, PROFILE_MAX_GROUPS);
    __type(key, struct profile_key);
    __type(value, struct profile_value);
} aggregates SEC(".maps");

// A thread may resume on another CPU, so pending intervals cannot be per-CPU.
struct
{
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, PROFILE_MAX_THREADS);
    __type(key, __u32);
    __type(value, struct pending_interval);
} pending SEC(".maps");

struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, DIAG_COUNT);
    __type(key, __u32);
    __type(value, __u64);
} diagnostics SEC(".maps");

/// <summary>Increments one diagnostic without sharing counter storage across CPUs.</summary>
/// <param name="key">The diagnostic array index to increment.</param>
static __always_inline void count_diagnostic(__u32 key)
{
    __u64 *count = bpf_map_lookup_elem(&diagnostics, &key);
    if (count == NULL)
    {
        bpf_printk("p6_profile diagnostic lookup failed: %u", key);
        return;
    }

    // Perf interrupts and scheduler probes can touch diagnostics on the same
    // CPU; an atomic increment protects against interrupted read/modify/write.
    __sync_fetch_and_add(count, 1);
}

/// <summary>Matches the current task's process and its original start identity.</summary>
/// <returns>One for the requested process, zero otherwise or after a counted read failure.</returns>
static __always_inline int current_is_target(void)
{
    __u32 key = 0;
    struct profile_config *config = bpf_map_lookup_elem(&configuration, &key);
    if (config == NULL || config->ns_per_tick == 0)
    {
        count_diagnostic(DIAG_CONTEXT_FAILURES);
        return 0;
    }

    if ((__u32)(bpf_get_current_pid_tgid() >> 32) != config->tgid)
    {
        return 0;
    }

    struct task_struct *task = (void *)bpf_get_current_task();
    struct task_struct *leader = NULL;
    __u64 started_ns = 0;
    if (bpf_core_read(&leader, sizeof(leader), &task->group_leader) != 0 ||
        leader == NULL ||
        bpf_core_read(&started_ns, sizeof(started_ns), &leader->start_boottime) != 0)
    {
        count_diagnostic(DIAG_CONTEXT_FAILURES);
        return 0;
    }

    // /proc/PID/stat exposes the leader's start time in USER_HZ clock ticks.
    // The loader validates an exact nanoseconds-per-tick conversion.
    return started_ns / config->ns_per_tick == config->start_ticks;
}

/// <summary>Captures user/kernel call chains and retains capture errors in the key.</summary>
/// <param name="ctx">Perf-event or scheduler tracepoint context accepted by the helper.</param>
/// <param name="kind">CPU sample or off-CPU interval.</param>
/// <param name="key">Zero-initialized key receiving the stack IDs.</param>
static __always_inline void capture_stacks(void *ctx, __u32 kind, struct profile_key *key)
{
    key->kind = kind;
    // The helper deduplicates instruction-pointer arrays into the stack map
    // and returns a nonnegative ID, or a negative errno when unwinding fails.
    key->user_stack = bpf_get_stackid(ctx, &stacks, BPF_F_USER_STACK);
    key->kernel_stack = bpf_get_stackid(ctx, &stacks, 0);
    if (key->user_stack < 0)
    {
        count_diagnostic(DIAG_STACK_FAILURES);
    }
    if (key->kernel_stack < 0)
    {
        count_diagnostic(DIAG_STACK_FAILURES);
    }
}

/// <summary>Adds one observation to its per-CPU stack aggregate.</summary>
/// <param name="key">Stack pair and profile kind to aggregate.</param>
/// <param name="time_ns">Zero for CPU samples; completed elapsed time for off-CPU.</param>
static __always_inline void add_observation(const struct profile_key *key, __u64 time_ns)
{
    struct profile_value *value = bpf_map_lookup_elem(&aggregates, key);
    if (value == NULL)
    {
        struct profile_value initial = {0};
        long error = bpf_map_update_elem(&aggregates, key, &initial, BPF_NOEXIST);
        if (error != 0 && error != -EEXIST)
        {
            count_diagnostic(DIAG_AGGREGATE_FAILURES);
            return;
        }

        value = bpf_map_lookup_elem(&aggregates, key);
        if (value == NULL)
        {
            count_diagnostic(DIAG_AGGREGATE_FAILURES);
            return;
        }
    }

    __sync_fetch_and_add(&value->count, 1);
    __sync_fetch_and_add(&value->time_ns, time_ns);
}

/// <summary>Samples stacks while a thread of the target process is executing.</summary>
/// <param name="ctx">Register context supplied by a software CPU-clock perf event.</param>
/// <returns>Zero; the sample does not change application execution.</returns>
SEC("perf_event")
int sample_cpu(void *ctx)
{
    if (current_is_target())
    {
        struct profile_key key = {0};
        capture_stacks(ctx, PROFILE_CPU, &key);
        count_diagnostic(DIAG_CPU_SAMPLES);
        add_observation(&key, 0);
    }
    return 0;
}

/// <summary>Completes incoming off-CPU intervals and captures outgoing target stacks.</summary>
/// <param name="ctx">Scheduler event identifying the previous and next thread.</param>
/// <returns>Zero; scheduling is unaffected.</returns>
SEC("tracepoint/sched/sched_switch")
int on_switch(struct trace_event_raw_sched_switch *ctx)
{
    __u64 now = bpf_ktime_get_ns();
    __u32 incoming = ctx->next_pid;
    struct pending_interval *interval = bpf_map_lookup_elem(&pending, &incoming);
    if (interval != NULL)
    {
        if (now >= interval->started_ns)
        {
            add_observation(&interval->key, now - interval->started_ns);
            count_diagnostic(DIAG_OFFCPU_INTERVALS);
        }
        else
        {
            count_diagnostic(DIAG_CONTEXT_FAILURES);
        }

        if (bpf_map_delete_elem(&pending, &incoming) != 0)
        {
            count_diagnostic(DIAG_CLEANUP_FAILURES);
        }
    }

    if (!current_is_target())
    {
        return 0;
    }

    // A dying task can switch out AFTER sched_process_exit. Do not create an
    // interval that can never resume and could survive until its TID is reused.
    struct task_struct *task = (void *)bpf_get_current_task();
    int exit_state = 0;
    if (bpf_core_read(&exit_state, sizeof(exit_state), &task->exit_state) != 0)
    {
        count_diagnostic(DIAG_CONTEXT_FAILURES);
        return 0;
    }
    if (exit_state != 0)
    {
        return 0;
    }

    __u32 outgoing = ctx->prev_pid;
    struct pending_interval initial = {.started_ns = now};
    capture_stacks(ctx, PROFILE_OFFCPU, &initial.key);
    if (bpf_map_lookup_elem(&pending, &outgoing) != NULL)
    {
        count_diagnostic(DIAG_INCOMPLETE_INTERVALS);
    }
    if (bpf_map_update_elem(&pending, &outgoing, &initial, BPF_ANY) != 0)
    {
        count_diagnostic(DIAG_PENDING_FAILURES);
    }

    return 0;
}

/// <summary>Removes an unfinished interval when a target thread exits.</summary>
/// <param name="ctx">Unused process-exit tracepoint data.</param>
/// <returns>Zero; task termination is unaffected.</returns>
SEC("tracepoint/sched/sched_process_exit")
int on_exit(void *ctx)
{
    (void)ctx;
    if (!current_is_target())
    {
        return 0;
    }

    __u32 tid = (__u32)bpf_get_current_pid_tgid();
    long error = bpf_map_delete_elem(&pending, &tid);
    if (error == 0)
    {
        count_diagnostic(DIAG_INCOMPLETE_INTERVALS);
    }
    else if (error != -ENOENT)
    {
        count_diagnostic(DIAG_CLEANUP_FAILURES);
    }
    return 0;
}

char LICENSE[] SEC("license") = "Dual MIT/GPL";
