// SPDX-License-Identifier: MIT
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include "syscall_latency.h"
#include "syscall_latency.skel.h"

static volatile sig_atomic_t stop_requested;

/// <summary>Requests normal cleanup without unsafe work in a signal handler.</summary>
/// <param name="signal_number">SIGINT or SIGTERM delivered by the operating system.</param>
static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

/// <summary>Aggregates per-CPU buckets and prints cumulative latency and diagnostics.</summary>
/// <param name="histogram_fd">Descriptor for the per-CPU histogram array.</param>
/// <param name="diagnostics_fd">Descriptor for the single-entry diagnostic array.</param>
/// <param name="cpu_count">Number of possible CPUs, including offline CPUs.</param>
/// <param name="cpu_values">Buffer receiving one histogram value per possible CPU.</param>
/// <param name="diagnostic_values">Buffer receiving diagnostics per possible CPU.</param>
/// <returns>Zero on success, or -1 after reporting a failed map read.</returns>
/// <remarks>
/// Buckets and CPUs are read separately while tracing continues. This is an
/// approximate snapshot, not an atomic view of all completions at one instant.
/// </remarks>
static int print_snapshot(int histogram_fd, int diagnostics_fd, int cpu_count,
                          struct latency_counts *cpu_values,
                          struct latency_diagnostics *diagnostic_values)
{
    struct latency_counts buckets[LATENCY_BUCKETS] = {0};
    struct latency_diagnostics diagnostics = {0};
    uint64_t succeeded = 0;
    uint64_t failed = 0;
    __u32 diagnostic_key = 0;

    for (__u32 bucket = 0; bucket < LATENCY_BUCKETS; bucket++)
    {
        // Unlike the BPF helper, this API returns a STATUS and copies values
        // into userspace. For a per-CPU map it copies every possible CPU slot.
        // &bucket supplies the array index; cpu_values is the output buffer.
        if (bpf_map_lookup_elem(histogram_fd, &bucket, cpu_values) != 0)
        {
            perror("Failed to read a latency bucket");
            return -1;
        }

        for (int cpu = 0; cpu < cpu_count; cpu++)
        {
            buckets[bucket].succeeded += cpu_values[cpu].succeeded;
            buckets[bucket].failed += cpu_values[cpu].failed;
        }

        succeeded += buckets[bucket].succeeded;
        failed += buckets[bucket].failed;
    }

    // The diagnostics map has one logical key, zero, but still one VALUE per
    // possible CPU. Its value layout differs from the histogram's layout.
    if (bpf_map_lookup_elem(diagnostics_fd, &diagnostic_key, diagnostic_values) != 0)
    {
        perror("Failed to read tracking diagnostics");
        return -1;
    }

    for (int cpu = 0; cpu < cpu_count; cpu++)
    {
        diagnostics.entry_failures += diagnostic_values[cpu].entry_failures;
        diagnostics.unmatched_exits += diagnostic_values[cpu].unmatched_exits;
        diagnostics.abandoned_entries += diagnostic_values[cpu].abandoned_entries;
        diagnostics.cleanup_failures += diagnostic_values[cpu].cleanup_failures;
    }

    printf("\nCumulative openat completions: %" PRIu64
           " (%" PRIu64 " succeeded, %" PRIu64 " negative returns)\n",
           succeeded + failed, succeeded, failed);
    printf("%-30s %14s %14s %14s\n",
           "LATENCY (microseconds)", "SUCCEEDED", "NEGATIVE", "TOTAL");

    for (__u32 bucket = 0; bucket < LATENCY_BUCKETS; bucket++)
    {
        uint64_t total = buckets[bucket].succeeded + buckets[bucket].failed;
        if (total == 0)
        {
            continue;
        }

        // Bucket zero includes sub-microsecond calls; subsequent buckets have
        // power-of-two boundaries. The last bucket absorbs all larger values.
        uint64_t lower = bucket == 0 ? 0 : UINT64_C(1) << bucket;
        char range[64];
        if (bucket == LATENCY_BUCKETS - 1)
        {
            snprintf(range, sizeof(range), "[%" PRIu64 ", infinity)", lower);
        }
        else
        {
            uint64_t upper = UINT64_C(1) << (bucket + 1);
            snprintf(range, sizeof(range), "[%" PRIu64 ", %" PRIu64 ")", lower, upper);
        }

        printf("%-30s %14" PRIu64 " %14" PRIu64 " %14" PRIu64 "\n",
               range, (uint64_t)buckets[bucket].succeeded,
               (uint64_t)buckets[bucket].failed, total);
    }

    printf("Tracking: entry failures=%" PRIu64 ", unmatched exits=%" PRIu64
           ", abandoned entries=%" PRIu64 ", cleanup failures=%" PRIu64 "\n",
           (uint64_t)diagnostics.entry_failures,
           (uint64_t)diagnostics.unmatched_exits,
           (uint64_t)diagnostics.abandoned_entries,
           (uint64_t)diagnostics.cleanup_failures);
    fflush(stdout);
    return 0;
}

/// <summary>Loads three tracepoint observers and displays histograms until shutdown.</summary>
/// <returns>EXIT_SUCCESS on normal shutdown, or EXIT_FAILURE after a reported error.</returns>
int main(void)
{
    struct syscall_latency_bpf *skeleton = NULL;
    struct latency_counts *cpu_values = NULL;
    struct latency_diagnostics *diagnostic_values = NULL;
    struct sigaction action = {0};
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

    // Per-CPU lookup buffers must cover the possible-CPU set, not just online
    // CPUs. The kernel reserves an eight-byte-aligned value slot for each CPU.
    int cpu_count = libbpf_num_possible_cpus();
    if (cpu_count <= 0)
    {
        fprintf(stderr, "Failed to determine possible CPU count (%d).\n", cpu_count);
        return EXIT_FAILURE;
    }

    cpu_values = calloc((size_t)cpu_count, sizeof(*cpu_values));
    diagnostic_values = calloc((size_t)cpu_count, sizeof(*diagnostic_values));
    if (cpu_values == NULL || diagnostic_values == NULL)
    {
        fprintf(stderr, "Failed to allocate per-CPU map-reading buffers.\n");
        goto cleanup;
    }

    // Open parses the embedded ELF object. Load then creates maps, applies
    // CO-RE relocations using kernel BTF, and asks the verifier to accept code.
    skeleton = syscall_latency_bpf__open();
    if (skeleton == NULL)
    {
        fprintf(stderr, "Failed to open the BPF object; see libbpf diagnostics.\n");
        goto cleanup;
    }

    error = syscall_latency_bpf__load(skeleton);
    if (error != 0)
    {
        fprintf(stderr, "Failed to load latency observers: %s (%d).\n",
                strerror(-error), error);
        goto cleanup;
    }

    // Auto-attach uses the three SEC annotations. Destroy below also releases
    // any links already created if attachment only partially succeeds.
    error = syscall_latency_bpf__attach(skeleton);
    if (error != 0)
    {
        fprintf(stderr, "Failed to attach latency observers: %s (%d).\n",
                strerror(-error), error);
        goto cleanup;
    }

    puts("Measuring system-wide openat latency. Press Ctrl+C to detach.");
    puts("Cumulative elapsed time, including blocking and scheduling; not CPU time.");
    puts("Ranges are [inclusive lower, exclusive upper); empty buckets are omitted.");

    while (!stop_requested)
    {
        // bpf_map__fd extracts a map's kernel file descriptor from its libbpf
        // object. The userspace map API needs that descriptor, not the object.
        if (print_snapshot(bpf_map__fd(skeleton->maps.histogram),
                           bpf_map__fd(skeleton->maps.diagnostics),
                           cpu_count, cpu_values, diagnostic_values) != 0)
        {
            goto cleanup;
        }

        sleep(1);
    }

    status = EXIT_SUCCESS;
    puts("Detaching latency observers.");

cleanup:
    // No maps or attachments are pinned. Destroy releases all skeleton-owned
    // references; the separate userspace read buffers are freed explicitly.
    syscall_latency_bpf__destroy(skeleton);
    free(diagnostic_values);
    free(cpu_values);
    return status;
}
