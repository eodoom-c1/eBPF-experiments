// SPDX-License-Identifier: MIT
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/sysmacros.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include "storage_latency.h"
#include "storage_latency.skel.h"

static volatile sig_atomic_t stop_requested;
static const char *const operation_names[OP_COUNT] =
{
    "unattributed", "pread64", "pwrite64", "fsync", "fdatasync"
};
static const char *const diagnostic_names[DIAG_COUNT] =
{
    "call_map_failures", "unmatched_exits", "abandoned_calls", "request_map_failures",
    "read_failures", "missing_inserts", "unmatched_completions", "partial_completions",
    "requeues", "merged_away", "replaced_states", "cgroup_map_failures",
    "cleanup_failures", "histogram_failures", "clock_failures"
};

/// <summary>Requests normal shutdown outside the signal handler.</summary>
/// <param name="signal_number">SIGINT or SIGTERM received by the collector.</param>
static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

/// <summary>Parses one positive decimal PID without accepting signs or trailing characters.</summary>
/// <param name="text">Command-line process ID in the initial PID namespace.</param>
/// <param name="pid">Receives the validated PID.</param>
/// <returns>Zero on success, or -1 after an input diagnostic.</returns>
static int parse_pid(const char *text, __u32 *pid)
{
    char *end;
    errno = 0;
    unsigned long number = strtoul(text, &end, 10);
    if (text[0] < '0' || text[0] > '9' || *end != '\0' ||
        errno == ERANGE || number == 0 || number > INT_MAX)
    {
        fprintf(stderr, "Invalid process ID: '%s'.\n", text);
        return -1;
    }
    *pid = (__u32)number;
    return 0;
}

/// <summary>Resolves a regular file's filesystem device to its whole-disk request queue.</summary>
/// <param name="path">Existing lab file, used only to select a device; its contents are untouched.</param>
/// <param name="disk_major">Receives the queue disk's major number.</param>
/// <param name="disk_minor">Receives the queue disk's first minor number.</param>
/// <returns>Zero on success or -1 on unsupported filesystem/sysfs/error conditions.</returns>
static int find_queue_device(const char *path, __u32 *disk_major, __u32 *disk_minor)
{
    struct stat status;
    if (stat(path, &status) != 0)
    {
        perror("Cannot stat lab file");
        return -1;
    }
    if (!S_ISREG(status.st_mode))
    {
        fprintf(stderr, "Device selection requires an existing regular file, not a raw device.\n");
        return -1;
    }

    char sysfs[PATH_MAX];
    snprintf(sysfs, sizeof(sysfs), "/sys/dev/block/%u:%u",
             major(status.st_dev), minor(status.st_dev));
    char *resolved = realpath(sysfs, NULL);
    if (resolved == NULL)
    {
        fprintf(stderr, "Cannot resolve %s: %s. Use a local disk-backed filesystem, "
                "not tmpfs, overlayfs, or network storage.\n", sysfs, strerror(errno));
        return -1;
    }

    int length = snprintf(sysfs, sizeof(sysfs), "%s/partition", resolved);
    if (length < 0 || (size_t)length >= sizeof(sysfs))
    {
        fprintf(stderr, "Resolved sysfs path is too long.\n");
        free(resolved);
        return -1;
    }
    if (access(sysfs, F_OK) == 0)
    {
        // A filesystem often sits on a partition, but rq->q->disk describes the
        // parent whole disk. sysfs puts partition directories beneath that disk.
        char *separator = strrchr(resolved, '/');
        if (separator == NULL)
        {
            fprintf(stderr, "Unexpected partition sysfs path: %s.\n", resolved);
            free(resolved);
            return -1;
        }
        *separator = '\0';
    }
    else if (errno != ENOENT)
    {
        perror("Cannot inspect partition metadata");
        free(resolved);
        return -1;
    }

    length = snprintf(sysfs, sizeof(sysfs), "%s/dev", resolved);
    free(resolved);
    if (length < 0 || (size_t)length >= sizeof(sysfs))
    {
        fprintf(stderr, "Queue device sysfs path is too long.\n");
        return -1;
    }
    FILE *source = fopen(sysfs, "r");
    if (source == NULL)
    {
        perror("Cannot read queue device metadata");
        return -1;
    }
    unsigned int queue_major;
    unsigned int queue_minor;
    int fields = fscanf(source, "%u:%u", &queue_major, &queue_minor);
    int close_error = fclose(source);
    if (fields != 2 || close_error != 0)
    {
        fprintf(stderr, "Failed to read queue device numbers from %s.\n", sysfs);
        return -1;
    }
    *disk_major = queue_major;
    *disk_minor = queue_minor;
    printf("Filesystem device %u:%u -> whole-disk queue %u:%u.\n",
           major(status.st_dev), minor(status.st_dev), queue_major, queue_minor);
    return 0;
}

/// <summary>Sums one totals value into another using integer units.</summary>
/// <param name="destination">Running userspace sum.</param>
/// <param name="source">CPU slot or bucket being added.</param>
static void add_totals(struct storage_totals *destination, const struct storage_totals *source)
{
    destination->count += source->count;
    destination->failed += source->failed;
    destination->total_ns += source->total_ns;
    destination->bytes += source->bytes;
}

/// <summary>Copies and aggregates every possible-CPU slot for a map key.</summary>
/// <param name="fd">Per-CPU map containing storage_totals values.</param>
/// <param name="key">Map's correctly typed key; either an index or cgroup key.</param>
/// <param name="possible">Number of possible CPUs, including offline ones.</param>
/// <param name="buffer">Allocated possible-CPU lookup buffer.</param>
/// <param name="total">Receives the sum.</param>
/// <returns>Zero on success, or -1 after a map-read error.</returns>
static int read_totals(int fd, const void *key, int possible,
                       struct storage_totals *buffer, struct storage_totals *total)
{
    if (bpf_map_lookup_elem(fd, key, buffer) != 0)
    {
        perror("Failed to read per-CPU storage totals");
        return -1;
    }
    *total = (struct storage_totals){0};
    for (int cpu = 0; cpu < possible; cpu++)
    {
        add_totals(total, &buffer[cpu]);
    }
    return 0;
}

/// <summary>Formats a nearest-rank percentile's exclusive histogram upper bound.</summary>
/// <param name="buckets">One complete nonempty row of histogram buckets.</param>
/// <param name="count">Sum of that row's observation counts.</param>
/// <param name="divisor">Two for p50; twenty for p95, avoiding count*95 overflow.</param>
/// <param name="output">At least 32 bytes receiving microseconds, or inf for saturation.</param>
static void percentile_bound(const struct storage_totals *buckets, uint64_t count,
                              unsigned int divisor, char output[32])
{
    uint64_t rank = count - count / divisor;
    uint64_t cumulative = 0;
    for (unsigned int bucket = 0; bucket < STORAGE_BUCKETS - 1; bucket++)
    {
        cumulative += buckets[bucket].count;
        if (cumulative >= rank)
        {
            snprintf(output, 32, "%" PRIu64, UINT64_C(1) << (bucket + 1));
            return;
        }
    }
    strcpy(output, "inf");
}

/// <summary>Prints one nonempty operation/phase row with approximate percentile bounds.</summary>
/// <param name="fd">Histogram map descriptor.</param>
/// <param name="row">Operation/phase index before the bucket dimension.</param>
/// <param name="label">Display label distinguishing syscall context and phase.</param>
/// <param name="possible">Number of possible CPUs.</param>
/// <param name="buffer">Reusable per-CPU totals buffer.</param>
/// <returns>Zero on success, or -1 on a map-read error.</returns>
static int print_histogram_row(int fd, __u32 row, const char *label, int possible,
                               struct storage_totals *buffer)
{
    struct storage_totals buckets[STORAGE_BUCKETS];
    struct storage_totals total = {0};
    for (__u32 bucket = 0; bucket < STORAGE_BUCKETS; bucket++)
    {
        __u32 key = row * STORAGE_BUCKETS + bucket;
        if (read_totals(fd, &key, possible, buffer, &buckets[bucket]) != 0)
        {
            return -1;
        }
        add_totals(&total, &buckets[bucket]);
    }
    if (total.count != 0)
    {
        char p50[32];
        char p95[32];
        percentile_bound(buckets, total.count, 2, p50);
        percentile_bound(buckets, total.count, 20, p95);
        printf("%-28s %12" PRIu64 " %8" PRIu64 " %12.3f %12s %12s %14" PRIu64 "\n",
               label, (uint64_t)total.count, (uint64_t)total.failed,
               (double)total.total_ns / (double)total.count / 1000.0,
               p50, p95, (uint64_t)total.bytes);
    }
    return 0;
}

/// <summary>Prints cumulative syscall/device histograms, cgroup context totals, and diagnostics.</summary>
/// <param name="skeleton">Loaded maps; producers may still be active.</param>
/// <param name="possible">Number of possible CPUs.</param>
/// <param name="buffer">Reusable per-CPU storage_totals buffer.</param>
/// <param name="diagnostic_buffer">Reusable per-CPU uint64 diagnostic buffer.</param>
/// <returns>Zero on success, or -1 after a read/traversal/output error.</returns>
static int print_snapshot(struct storage_latency_bpf *skeleton, int possible,
                           struct storage_totals *buffer, __u64 *diagnostic_buffer)
{
    puts("\nCUMULATIVE TARGET SYSCALLS (all FDs, not only the lab file)");
    printf("%-28s %12s %8s %12s %12s %12s %14s\n",
           "OPERATION / PHASE", "COUNT", "ERRORS", "MEAN_US", "P50<US", "P95<US", "BYTES");
    for (__u32 operation = OP_PREAD; operation < OP_COUNT; operation++)
    {
        if (print_histogram_row(bpf_map__fd(skeleton->maps.syscall_histogram),
                                 operation - 1, operation_names[operation], possible, buffer) != 0)
        {
            return -1;
        }
    }

    puts("DEVICE DISPATCH SEGMENTS (observed context, NOT ownership; all queue traffic)");
    for (__u32 operation = OP_UNATTRIBUTED; operation < OP_COUNT; operation++)
    {
        for (__u32 phase = 0; phase < PHASE_COUNT; phase++)
        {
            char label[64];
            snprintf(label, sizeof(label), "%s / %s", operation_names[operation],
                     phase == PHASE_QUEUE ? "queue" : "issue->done");
            if (print_histogram_row(bpf_map__fd(skeleton->maps.block_histogram),
                                     phase * OP_COUNT + operation, label, possible, buffer) != 0)
            {
                return -1;
            }
        }
    }

    puts("TARGET SYSCALL-CONTEXT CGROUPS (last issue->done only)");
    printf("%-20s %-12s %12s %8s %12s %14s\n",
           "CGROUP_ID", "CONTEXT", "SEGMENTS", "ERRORS", "MEAN_US", "BYTES");
    int fd = bpf_map__fd(skeleton->maps.cgroup_totals);
    struct storage_cgroup_key key;
    struct storage_cgroup_key next;
    int result = bpf_map_get_next_key(fd, NULL, &next);
    unsigned int rows = 0;
    // These keys are never deleted during collection, so traversal cannot
    // restart because the previously returned key disappeared.
    while (result == 0)
    {
        key = next;
        if (rows++ == STORAGE_MAX_CGROUPS || key.operation >= OP_COUNT)
        {
            fprintf(stderr, "Invalid cgroup totals traversal/key.\n");
            return -1;
        }
        struct storage_totals total;
        if (read_totals(fd, &key, possible, buffer, &total) != 0)
        {
            return -1;
        }
        if (total.count != 0)
        {
            printf("%-20" PRIu64 " %-12s %12" PRIu64 " %8" PRIu64 " %12.3f %14" PRIu64 "\n",
                   (uint64_t)key.cgroup_id, operation_names[key.operation],
                   (uint64_t)total.count, (uint64_t)total.failed,
                   (double)total.total_ns / (double)total.count / 1000.0,
                   (uint64_t)total.bytes);
        }
        result = bpf_map_get_next_key(fd, &key, &next);
    }
    if (errno != ENOENT)
    {
        perror("Failed to traverse cgroup totals");
        return -1;
    }
    puts("DIAGNOSTICS (cumulative; missing inserts may be normal direct dispatch)");
    for (__u32 diagnostic = 0; diagnostic < DIAG_COUNT; diagnostic++)
    {
        if (bpf_map_lookup_elem(bpf_map__fd(skeleton->maps.diagnostics),
                                &diagnostic, diagnostic_buffer) != 0)
        {
            perror("Failed to read storage diagnostics");
            return -1;
        }
        uint64_t count = 0;
        for (int cpu = 0; cpu < possible; cpu++)
        {
            count += diagnostic_buffer[cpu];
        }
        printf("%s=%" PRIu64 "%s", diagnostic_names[diagnostic], count,
               diagnostic % 3 == 2 || diagnostic == DIAG_COUNT - 1 ? "\n" : ", ");
    }
    if (ferror(stdout) || fflush(stdout) != 0)
    {
        perror("Failed to write storage snapshot");
        return -1;
    }
    return 0;
}

/// <summary>Counts unfinished correlations only after all producers have detached.</summary>
/// <param name="fd">Hash map whose key type is uint64.</param>
/// <param name="capacity">Known maximum entry count.</param>
/// <param name="count">Receives the number of remaining entries.</param>
/// <returns>Zero on success or -1 on an inconsistent traversal.</returns>
static int count_pending(int fd, unsigned int capacity, unsigned int *count)
{
    __u64 key;
    __u64 next;
    *count = 0;
    int result = bpf_map_get_next_key(fd, NULL, &next);
    while (result == 0)
    {
        if (*count == capacity)
        {
            fprintf(stderr, "Pending storage map traversal exceeded capacity.\n");
            return -1;
        }
        key = next;
        (*count)++;
        result = bpf_map_get_next_key(fd, &key, &next);
    }
    if (errno != ENOENT)
    {
        perror("Failed to count pending storage observations");
        return -1;
    }
    return 0;
}

/// <summary>Profiles a process's file-I/O calls alongside one whole-disk queue.</summary>
/// <param name="argc">Argument count.</param>
/// <param name="argv">Program name, PID, and existing regular file selecting a device.</param>
/// <returns>EXIT_SUCCESS after normal detachment and a final snapshot, otherwise EXIT_FAILURE.</returns>
int main(int argc, char **argv)
{
    __u32 pid;
    __u32 disk_major;
    __u32 disk_minor;
    if (argc != 3)
    {
        fprintf(stderr, "Usage: %s PID EXISTING_LAB_FILE\n", argv[0]);
        return EXIT_FAILURE;
    }
    if (parse_pid(argv[1], &pid) != 0 ||
        find_queue_device(argv[2], &disk_major, &disk_minor) != 0)
    {
        return EXIT_FAILURE;
    }
    int status = EXIT_FAILURE;
    int recording = 0;
    int pid_fd = -1;
    struct storage_latency_bpf *skeleton = NULL;
    struct storage_totals *buffer = NULL;
    __u64 *diagnostic_buffer = NULL;
    int possible = libbpf_num_possible_cpus();
    if (possible <= 0)
    {
        fprintf(stderr, "Failed to get possible CPU count (%d).\n", possible);
        return EXIT_FAILURE;
    }
    struct sigaction action = {.sa_handler = request_stop};
    struct sigaction ignore_pipe = {.sa_handler = SIG_IGN};
    if (sigemptyset(&action.sa_mask) != 0 || sigemptyset(&ignore_pipe.sa_mask) != 0 ||
        sigaction(SIGINT, &action, NULL) != 0 || sigaction(SIGTERM, &action, NULL) != 0 ||
        sigaction(SIGPIPE, &ignore_pipe, NULL) != 0)
    {
        perror("Failed to set up storage shutdown signals");
        return EXIT_FAILURE;
    }
    buffer = calloc((size_t)possible, sizeof(*buffer));
    diagnostic_buffer = calloc((size_t)possible, sizeof(*diagnostic_buffer));
    if (buffer == NULL || diagnostic_buffer == NULL)
    {
        fprintf(stderr, "Failed to allocate per-CPU storage buffers.\n");
        goto cleanup;
    }
    pid_fd = (int)syscall(SYS_pidfd_open, (pid_t)pid, 0);
    if (pid_fd < 0)
    {
        perror("Failed to open target pidfd");
        goto cleanup;
    }
    skeleton = storage_latency_bpf__open();
    if (skeleton == NULL)
    {
        fprintf(stderr, "Failed to open storage BPF object; see libbpf diagnostics.\n");
        goto cleanup;
    }
    skeleton->rodata->target_tgid = pid;
    skeleton->rodata->selected_major = disk_major;
    skeleton->rodata->selected_minor = disk_minor;
    int error = storage_latency_bpf__load(skeleton);
    if (error != 0)
    {
        fprintf(stderr, "Failed to load storage observers: %s (%d).\n", strerror(-error), error);
        goto cleanup;
    }
    struct pollfd target = {.fd = pid_fd, .events = POLLIN};
    int ready = poll(&target, 1, 0);
    if (ready != 0)
    {
        fprintf(stderr, "Target exited or pidfd polling failed before attachment.\n");
        goto cleanup;
    }
    error = storage_latency_bpf__attach(skeleton);
    if (error != 0)
    {
        fprintf(stderr, "Failed to attach storage observers: %s (%d).\n", strerror(-error), error);
        goto cleanup;
    }
    recording = 1;
    status = EXIT_SUCCESS;
    printf("Observing PID %u and queue %u:%u. Press Ctrl+C to detach.\n",
           pid, disk_major, disk_minor);
    puts("The file selects a queue, NOT a syscall file filter. Unmatched device I/O stays unattributed.");
    puts("Snapshots approximately every 5 seconds; percentile columns are bucket bounds, not exact values.");
    fflush(stdout);
    unsigned int waits = 0;
    while (!stop_requested)
    {
        ready = poll(&target, 1, 1000);
        if (ready < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }
            perror("Failed to wait for target process");
            status = EXIT_FAILURE;
            break;
        }
        if (ready > 0)
        {
            if ((target.revents & (POLLERR | POLLNVAL)) != 0)
            {
                fprintf(stderr, "Target pidfd poll failed: revents=0x%x.\n",
                        (unsigned int)target.revents);
                status = EXIT_FAILURE;
            }
            else
            {
                puts("Target exited; detaching storage observers.");
            }
            break;
        }
        if (++waits == 5)
        {
            waits = 0;
            if (print_snapshot(skeleton, possible, buffer, diagnostic_buffer) != 0)
            {
                status = EXIT_FAILURE;
                break;
            }
        }
    }

cleanup:
    if (skeleton != NULL)
    {
        // Detach BEFORE final reads; map FDs remain valid until destroy below.
        // Cross-hook detachment is sequential, not a simultaneous boundary.
        storage_latency_bpf__detach(skeleton);
        if (recording && status == EXIT_SUCCESS)
        {
            unsigned int calls;
            unsigned int requests;
            if (print_snapshot(skeleton, possible, buffer, diagnostic_buffer) != 0 ||
                count_pending(bpf_map__fd(skeleton->maps.active_calls),
                               STORAGE_MAX_CALLS, &calls) != 0 ||
                count_pending(bpf_map__fd(skeleton->maps.requests),
                               STORAGE_MAX_REQUESTS, &requests) != 0)
            {
                status = EXIT_FAILURE;
            }
            else if (printf("Unfinished states excluded from histograms: calls=%u, requests=%u.\n",
                            calls, requests) < 0 || fflush(stdout) != 0)
            {
                perror("Failed to write final storage counts");
                status = EXIT_FAILURE;
            }
        }
    }
    storage_latency_bpf__destroy(skeleton);
    if (pid_fd >= 0) close(pid_fd);
    free(diagnostic_buffer);
    free(buffer);
    return status;
}
