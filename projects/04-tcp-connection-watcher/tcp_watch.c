// SPDX-License-Identifier: MIT
#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include "tcp_watch.h"
#include "tcp_watch.skel.h"

static volatile sig_atomic_t stop_requested;

/// <summary>Requests normal shutdown without unsafe operations inside the handler.</summary>
/// <param name="signal_number">SIGINT or SIGTERM delivered to the loader.</param>
static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

/// <summary>Formats a numeric address and host-order port without a DNS lookup.</summary>
/// <param name="family">Linux AF_INET or AF_INET6 from the event.</param>
/// <param name="address">Network-order address bytes, four or sixteen bytes long.</param>
/// <param name="port">Port already converted to host byte order by the tracepoint.</param>
/// <param name="output">Destination string buffer.</param>
/// <param name="output_size">Capacity of the destination buffer in bytes.</param>
/// <returns>Zero on success, or -1 after reporting a formatting error.</returns>
static int format_endpoint(__u16 family, const __u8 *address, __u16 port,
                           char *output, size_t output_size)
{
    char text[INET6_ADDRSTRLEN];
    if (family != AF_INET && family != AF_INET6)
    {
        fprintf(stderr, "Unexpected event address family: %u.\n", family);
        return -1;
    }

    // inet_ntop converts address bytes into text. It performs no networking
    // and does not resolve names, which would add unrelated connections/work.
    if (inet_ntop(family, address, text, sizeof(text)) == NULL)
    {
        perror("Failed to format an IP address");
        return -1;
    }

    int length;
    if (family == AF_INET6)
    {
        length = snprintf(output, output_size, "[%s]:%u", text, port);
    }
    else
    {
        length = snprintf(output, output_size, "%s:%u", text, port);
    }

    if (length < 0 || (size_t)length >= output_size)
    {
        fprintf(stderr, "Endpoint string did not fit its output buffer.\n");
        return -1;
    }

    return 0;
}

/// <summary>Validates and prints a structured record supplied by libbpf.</summary>
/// <param name="context">Unused callback context supplied to ring_buffer__new.</param>
/// <param name="data">Borrowed ring-buffer record; do not free or retain it.</param>
/// <param name="size">Size of this record in bytes.</param>
/// <returns>Zero to continue consuming, or a negative error to stop polling.</returns>
/// <remarks>
/// The record is valid only during the callback. Copy it into owned memory if
/// it must outlive the callback; printing here needs no additional allocation.
/// </remarks>
static int handle_event(void *context, void *data, size_t size)
{
    (void)context;
    const struct tcp_event *event = data;
    const char *kind;
    char local[INET6_ADDRSTRLEN + 8];
    char remote[INET6_ADDRSTRLEN + 8];

    if (size != sizeof(*event))
    {
        fprintf(stderr, "Unexpected TCP event size: %zu (expected %zu).\n",
                size, sizeof(*event));
        return -EINVAL;
    }

    switch (event->kind)
    {
        case TCP_EVENT_ATTEMPT:
            kind = "ATTEMPT";
            break;
        case TCP_EVENT_CONNECTED:
            kind = "CONNECTED";
            break;
        case TCP_EVENT_FAILED:
            kind = "FAILED";
            break;
        case TCP_EVENT_CLOSED:
            kind = "CLOSED";
            break;
        default:
            fprintf(stderr, "Unexpected TCP event kind: %u.\n", event->kind);
            return -EINVAL;
    }

    if (format_endpoint(event->family, event->source_address, event->source_port,
                        local, sizeof(local)) != 0 ||
        format_endpoint(event->family, event->destination_address,
                        event->destination_port, remote, sizeof(remote)) != 0)
    {
        return -EINVAL;
    }

    // Subtract integer timestamps before converting to display milliseconds.
    // AGE is always relative to SYN_SENT, not to the previous displayed event.
    double age_ms = (double)(event->observed_ns - event->origin.started_ns) / 1000000.0;
    if (printf("%-10s %-8u %-8u %-16.16s %-54s %-54s %12.3f\n",
               kind, event->origin.tgid, event->origin.tid, event->origin.comm,
               local, remote, age_ms) < 0 || fflush(stdout) != 0)
    {
        perror("Failed to write a TCP event");
        return -EIO;
    }

    return 0;
}

/// <summary>Sums possible-CPU diagnostics and reports cumulative observation loss.</summary>
/// <param name="map_fd">Descriptor for the one-entry per-CPU diagnostics map.</param>
/// <param name="cpu_count">Number of possible CPUs, not just online CPUs.</param>
/// <param name="cpu_values">Buffer for one diagnostic value per possible CPU.</param>
/// <returns>Zero on success, or -1 after reporting a map-read failure.</returns>
static int print_diagnostics(int map_fd, int cpu_count,
                             struct watch_diagnostics *cpu_values)
{
    __u32 key = 0;
    struct watch_diagnostics totals = {0};

    // Userspace lookup returns a status and copies ALL possible-CPU slots.
    // This differs from the kernel helper, which returns a live value pointer.
    if (bpf_map_lookup_elem(map_fd, &key, cpu_values) != 0)
    {
        perror("Failed to read TCP watcher diagnostics");
        return -1;
    }

    for (int cpu = 0; cpu < cpu_count; cpu++)
    {
        totals.ring_drops += cpu_values[cpu].ring_drops;
        totals.tracking_failures += cpu_values[cpu].tracking_failures;
        totals.cleanup_failures += cpu_values[cpu].cleanup_failures;
        totals.comm_failures += cpu_values[cpu].comm_failures;
    }

    fprintf(stderr, "Tracking (cumulative): ring drops=%" PRIu64
            ", tracking failures=%" PRIu64 ", cleanup failures=%" PRIu64
            ", comm failures=%" PRIu64 "\n",
            (uint64_t)totals.ring_drops, (uint64_t)totals.tracking_failures,
            (uint64_t)totals.cleanup_failures, (uint64_t)totals.comm_failures);
    return 0;
}

/// <summary>Loads the TCP observer, consumes events, and drains the ring on shutdown.</summary>
/// <returns>EXIT_SUCCESS after normal cleanup, or EXIT_FAILURE after a reported error.</returns>
int main(void)
{
    struct tcp_watch_bpf *skeleton = NULL;
    struct ring_buffer *ring = NULL;
    struct watch_diagnostics *cpu_values = NULL;
    struct sigaction action = {0};
    struct timespec last_report;
    int status = EXIT_FAILURE;
    int error;

    action.sa_handler = request_stop;
    if (sigemptyset(&action.sa_mask) != 0 ||
        sigaction(SIGINT, &action, NULL) != 0 ||
        sigaction(SIGTERM, &action, NULL) != 0)
    {
        perror("Failed to install shutdown signal handlers");
        return EXIT_FAILURE;
    }

    int cpu_count = libbpf_num_possible_cpus();
    if (cpu_count <= 0)
    {
        fprintf(stderr, "Failed to determine possible CPU count (%d).\n", cpu_count);
        return EXIT_FAILURE;
    }

    cpu_values = calloc((size_t)cpu_count, sizeof(*cpu_values));
    if (cpu_values == NULL)
    {
        fprintf(stderr, "Failed to allocate per-CPU diagnostic buffer.\n");
        goto cleanup;
    }

    // Open parses the embedded BPF ELF. Load creates the maps, applies CO-RE
    // field relocations, and submits the program to the kernel's verifier.
    skeleton = tcp_watch_bpf__open();
    if (skeleton == NULL)
    {
        fprintf(stderr, "Failed to open the BPF object; see libbpf diagnostics.\n");
        goto cleanup;
    }

    error = tcp_watch_bpf__load(skeleton);
    if (error != 0)
    {
        fprintf(stderr, "Failed to load TCP observer: %s (%d).\n",
                strerror(-error), error);
        goto cleanup;
    }

    // bpf_map__fd extracts the map's kernel FD. ring_buffer__new maps the
    // ring into userspace and registers handle_event; it does not attach BPF.
    // Set up the consumer before attachment so it is ready for initial events.
    ring = ring_buffer__new(bpf_map__fd(skeleton->maps.events),
                            handle_event, NULL, NULL);
    if (ring == NULL)
    {
        perror("Failed to create ring-buffer consumer");
        goto cleanup;
    }

    if (clock_gettime(CLOCK_MONOTONIC, &last_report) != 0)
    {
        perror("Failed to read the monotonic clock");
        goto cleanup;
    }

    error = tcp_watch_bpf__attach(skeleton);
    if (error != 0)
    {
        fprintf(stderr, "Failed to attach TCP observer: %s (%d).\n",
                strerror(-error), error);
        goto cleanup;
    }

    puts("Watching active TCP opens (IPv4/IPv6). Press Ctrl+C to detach.");
    puts("AGE is milliseconds since observed SYN_SENT; FAILED has no errno.");
    printf("%-10s %-8s %-8s %-16s %-54s %-54s %12s\n",
           "EVENT", "TGID", "TID", "COMM", "LOCAL", "REMOTE", "AGE(ms)");
    fflush(stdout);

    while (!stop_requested)
    {
        // Wait at most one second for events. libbpf invokes handle_event for
        // available records and advances the consumer position afterward.
        error = ring_buffer__poll(ring, 1000);
        if (error == -EINTR)
        {
            continue;
        }

        if (error < 0)
        {
            fprintf(stderr, "Failed to consume TCP events: %s (%d).\n",
                    strerror(-error), error);
            goto cleanup;
        }

        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        {
            perror("Failed to read the monotonic clock");
            goto cleanup;
        }

        // Poll can return immediately under load; use elapsed time rather
        // than counting poll calls to schedule the five-second diagnostic.
        if (now.tv_sec - last_report.tv_sec >= 5)
        {
            if (print_diagnostics(bpf_map__fd(skeleton->maps.diagnostics),
                                  cpu_count, cpu_values) != 0)
            {
                goto cleanup;
            }

            last_report = now;
        }
    }

    // Stop the producer before draining. Keep the loaded maps alive until the
    // queued records and final diagnostics have been read. Clear the generated
    // link field so skeleton destruction does not try to destroy it again.
    error = bpf_link__destroy(skeleton->links.watch_tcp_state);
    skeleton->links.watch_tcp_state = NULL;
    if (error != 0)
    {
        fprintf(stderr, "Failed to detach TCP observer: %s (%d).\n",
                strerror(-error), error);
        goto cleanup;
    }

    error = ring_buffer__consume(ring);
    if (error < 0)
    {
        fprintf(stderr, "Failed to drain TCP events: %s (%d).\n",
                strerror(-error), error);
        goto cleanup;
    }

    if (print_diagnostics(bpf_map__fd(skeleton->maps.diagnostics),
                          cpu_count, cpu_values) != 0)
    {
        goto cleanup;
    }

    status = EXIT_SUCCESS;
    puts("Detached TCP observer.");

cleanup:
    ring_buffer__free(ring);
    // No maps or links are pinned; destroy also handles partial startup.
    tcp_watch_bpf__destroy(skeleton);
    free(cpu_values);
    return status;
}
