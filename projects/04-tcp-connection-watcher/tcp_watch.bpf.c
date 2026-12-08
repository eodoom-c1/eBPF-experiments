// SPDX-License-Identifier: (MIT OR GPL-2.0-only)
#include "vmlinux.h"
#include <bpf/bpf_helpers.h>
#include <bpf/bpf_core_read.h>

#include "tcp_watch.h"

struct connection_state
{
    struct connection_origin origin;
    __u32 established;
};

// __uint and __type encode BTF map metadata for libbpf. At load time it creates
// a shared hash: a socket's transitions can occur on different CPUs/threads.
// The socket address is a kernel-only correlation key, not an exported pointer.
struct
{
    __uint(type, BPF_MAP_TYPE_HASH);
    __uint(max_entries, MAX_TRACKED_CONNECTIONS);
    __type(key, __u64);
    __type(value, struct connection_state);
} connections SEC(".maps");

// A ring buffer is one shared event stream, not one buffer per CPU. Its
// max_entries is capacity in bytes, unlike the hash's entry-count capacity.
struct
{
    __uint(type, BPF_MAP_TYPE_RINGBUF);
    __uint(max_entries, EVENT_BUFFER_BYTES);
} events SEC(".maps");

// Array index zero always exists, with a separate zeroed value per possible CPU.
struct
{
    __uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
    __uint(max_entries, 1);
    __type(key, __u32);
    __type(value, struct watch_diagnostics);
} diagnostics SEC(".maps");

enum diagnostic_kind
{
    RING_DROP,
    TRACKING_FAILURE,
    CLEANUP_FAILURE,
    COMM_FAILURE
};

/// <summary>Records an event-delivery or connection-tracking problem.</summary>
/// <param name="kind">Which cumulative diagnostic counter to increment.</param>
static __always_inline void record_diagnostic(enum diagnostic_kind kind)
{
    __u32 key = 0;
    struct watch_diagnostics *counts = bpf_map_lookup_elem(&diagnostics, &key);

    if (counts == NULL)
    {
        bpf_printk("p4_tcp diagnostic map lookup failed");
        return;
    }

    // Per-CPU storage avoids cross-CPU contention. Atomic increments also
    // tolerate interruption by another context updating this CPU's counters.
    switch (kind)
    {
        case RING_DROP:
            __sync_fetch_and_add(&counts->ring_drops, 1);
            break;
        case TRACKING_FAILURE:
            __sync_fetch_and_add(&counts->tracking_failures, 1);
            break;
        case CLEANUP_FAILURE:
            __sync_fetch_and_add(&counts->cleanup_failures, 1);
            break;
        case COMM_FAILURE:
            __sync_fetch_and_add(&counts->comm_failures, 1);
            break;
    }
}

/// <summary>Publishes one structured connection event to the shared ring buffer.</summary>
/// <param name="ctx">State-transition tracepoint data supplying current endpoints.</param>
/// <param name="origin">Saved initiating task and start timestamp.</param>
/// <param name="kind">Meaning of this observation.</param>
/// <param name="observed_ns">Monotonic nanoseconds at this transition.</param>
/// <remarks>
/// Reservation or address-read failure drops this record, not the TCP operation.
/// Connection tracking continues even when userspace cannot keep up.
/// </remarks>
static __always_inline void emit_event(
    struct trace_event_raw_inet_sock_set_state *ctx,
    const struct connection_origin *origin, __u16 kind, __u64 observed_ns)
{
    // Reserve writable kernel ring storage. NULL means no record was reserved,
    // for example because the consumer has not freed enough buffer space.
    struct tcp_event *event = bpf_ringbuf_reserve(&events, sizeof(*event), 0);
    if (event == NULL)
    {
        record_diagnostic(RING_DROP);
        return;
    }

    // Initialize every byte, including unused IPv4 address bytes, before making
    // the record visible. Each successful reservation must be submitted/discarded.
    __builtin_memset(event, 0, sizeof(*event));
    event->observed_ns = observed_ns;
    event->origin = *origin;
    event->family = ctx->family;
    event->source_port = ctx->sport;
    event->destination_port = ctx->dport;
    event->kind = kind;

    // A memcpy can make Clang dereference an adjusted context pointer, which
    // tracepoint verifiers reject. bpf_core_read relocates the field address
    // and uses bpf_probe_read_kernel to copy it without that direct dereference.
    long error;
    if (event->family == TCP_WATCH_IPV4)
    {
        error = bpf_core_read(event->source_address, 4, &ctx->saddr);
        if (error == 0)
        {
            error = bpf_core_read(event->destination_address, 4, &ctx->daddr);
        }
    }
    else
    {
        error = bpf_core_read(event->source_address, 16, &ctx->saddr_v6);
        if (error == 0)
        {
            error = bpf_core_read(event->destination_address, 16, &ctx->daddr_v6);
        }
    }

    if (error != 0)
    {
        // Release the reserved record without delivering incomplete endpoints.
        // Tracking still continues; this counter counts undelivered records.
        bpf_ringbuf_discard(event, 0);
        record_diagnostic(RING_DROP);
        bpf_printk("p4_tcp address read failed: %ld", error);
        return;
    }

    // Commit the record for userspace. Flags zero use adaptive notification:
    // the helper decides whether a sleeping consumer needs to be woken.
    bpf_ringbuf_submit(event, 0);
}

/// <summary>Tracks active TCP opens from SYN_SENT through establishment and closure.</summary>
/// <param name="ctx">Kernel-supplied socket state transition and endpoint data.</param>
/// <returns>Zero; the observer never permits, rejects, or modifies a connection.</returns>
/// <remarks>
/// The tracepoint can execute in task or softirq context. Attribute later
/// transitions through saved socket state, not the task currently on the CPU.
/// </remarks>
SEC("tracepoint/sock/inet_sock_set_state")
int watch_tcp_state(struct trace_event_raw_inet_sock_set_state *ctx)
{
    if (ctx->protocol != IPPROTO_TCP ||
        (ctx->family != TCP_WATCH_IPV4 && ctx->family != TCP_WATCH_IPV6))
    {
        return 0;
    }

    __u64 observed_ns = bpf_ktime_get_ns();
    __u64 socket_key = (__u64)ctx->skaddr;

    if (ctx->newstate == TCP_SYN_SENT)
    {
        __u64 identity = bpf_get_current_pid_tgid();
        struct connection_state initial = {0};
        initial.origin.started_ns = observed_ns;
        initial.origin.tgid = identity >> 32;
        initial.origin.tid = (__u32)identity;

        // Copies the initiating task's name, not argv or an executable path.
        // On helper failure, the zero-initialized name remains visibly empty
        // and diagnostics report that attribution is incomplete.
        if (bpf_get_current_comm(initial.origin.comm,
                                 sizeof(initial.origin.comm)) != 0)
        {
            record_diagnostic(COMM_FAILURE);
        }

        // Copy the initial state into the hash. BPF_ANY also replaces stale
        // state if a socket address is reused; no stack pointer is retained.
        if (bpf_map_update_elem(&connections, &socket_key, &initial, BPF_ANY) != 0)
        {
            record_diagnostic(TRACKING_FAILURE);
        }

        // An attempt is still observable when storage for its later outcome
        // could not be allocated. Diagnostics distinguish this from ring loss.
        emit_event(ctx, &initial.origin, TCP_EVENT_ATTEMPT, observed_ns);
        return 0;
    }

    if (ctx->newstate != TCP_ESTABLISHED && ctx->newstate != TCP_CLOSE)
    {
        return 0;
    }

    struct connection_state *state = bpf_map_lookup_elem(&connections, &socket_key);
    if (state == NULL)
    {
        // Accepted sockets and connections predating attachment have no observed
        // active open. Ignore them rather than assign them an unrelated PID.
        return 0;
    }

    if (ctx->newstate == TCP_ESTABLISHED)
    {
        if (!state->established)
        {
            state->established = 1;
            emit_event(ctx, &state->origin, TCP_EVENT_CONNECTED, observed_ns);
        }

        return 0;
    }

    // FAILED means TCP_CLOSE before observed establishment, not a particular
    // errno. CLOSED means the tracked full socket reached TCP_CLOSE afterward.
    __u16 kind = state->established ? TCP_EVENT_CLOSED : TCP_EVENT_FAILED;
    emit_event(ctx, &state->origin, kind, observed_ns);

    // Remove completed state so memory depends on live tracked sockets, not
    // lifetime connection count. Do not dereference state after deletion.
    if (bpf_map_delete_elem(&connections, &socket_key) != 0)
    {
        record_diagnostic(CLEANUP_FAILURE);
    }

    return 0;
}

// Diagnostic error paths use the GPL-restricted printing helper.
char LICENSE[] SEC("license") = "Dual MIT/GPL";
