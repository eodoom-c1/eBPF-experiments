// SPDX-License-Identifier: MIT
#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <inttypes.h>
#include <limits.h>
#include <linux/perf_event.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include "native_profile.h"
#include "native_profile.skel.h"

static volatile sig_atomic_t stop_requested;
static const char *const diagnostic_names[DIAG_COUNT] =
{
    "cpu_samples", "offcpu_intervals", "stack_failures", "aggregate_failures",
    "pending_failures", "incomplete_intervals", "context_failures", "cleanup_failures"
};

/// <summary>Requests normal shutdown so all event sources can be detached.</summary>
/// <param name="signal_number">SIGINT or SIGTERM delivered to the collector.</param>
static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

/// <summary>Parses a bounded unsigned decimal option without accepting signs.</summary>
/// <param name="text">Complete decimal argument.</param>
/// <param name="maximum">Largest permitted value.</param>
/// <param name="value">Receives the parsed value.</param>
/// <returns>Zero on success, or -1 after an input diagnostic.</returns>
static int parse_number(const char *text, uint64_t maximum, uint64_t *value)
{
    char *end;
    errno = 0;
    unsigned long long parsed = strtoull(text, &end, 10);
    if (text[0] < '0' || text[0] > '9' || *end != '\0' ||
        errno == ERANGE || parsed > maximum)
    {
        fprintf(stderr, "Invalid unsigned decimal argument: '%s'.\n", text);
        return -1;
    }
    *value = parsed;
    return 0;
}

/// <summary>Reads a bounded procfs/sysfs text file without relying on its file size.</summary>
/// <param name="path">File to read.</param>
/// <returns>Allocated NUL-terminated contents, or NULL after reporting an error.</returns>
static char *read_text_file(const char *path)
{
    FILE *file = fopen(path, "r");
    if (file == NULL)
    {
        perror(path);
        return NULL;
    }

    char *text = NULL;
    size_t length = 0;
    char chunk[4096];
    size_t bytes;
    while ((bytes = fread(chunk, 1, sizeof(chunk), file)) != 0)
    {
        if (length + bytes > 4U * 1024U * 1024U)
        {
            fprintf(stderr, "Metadata exceeds the 4 MiB limit: %s.\n", path);
            free(text);
            fclose(file);
            return NULL;
        }

        char *expanded = realloc(text, length + bytes + 1);
        if (expanded == NULL)
        {
            fprintf(stderr, "Failed to allocate metadata buffer for %s.\n", path);
            free(text);
            fclose(file);
            return NULL;
        }
        text = expanded;
        memcpy(text + length, chunk, bytes);
        length += bytes;
        text[length] = '\0';
    }

    if (ferror(file))
    {
        perror(path);
        free(text);
        fclose(file);
        return NULL;
    }
    if (fclose(file) != 0)
    {
        perror("Failed to close metadata file");
        free(text);
        return NULL;
    }
    if (text == NULL)
    {
        fprintf(stderr, "Metadata file is empty: %s.\n", path);
    }
    return text;
}

/// <summary>Reads the process leader's start tick count from procfs field 22.</summary>
/// <param name="pid">Target process ID in the VM's initial PID namespace.</param>
/// <param name="ticks">Receives the start identity used by the kernel filter.</param>
/// <returns>Zero on success, or -1 after a diagnostic.</returns>
static int read_start_ticks(unsigned int pid, __u64 *ticks)
{
    char path[64];
    snprintf(path, sizeof(path), "/proc/%u/stat", pid);
    char *text = read_text_file(path);
    if (text == NULL)
    {
        return -1;
    }

    // comm can contain spaces and parentheses. Numeric fields begin after the
    // final closing parenthesis, not after a fixed whitespace token count.
    char *end_name = strrchr(text, ')');
    char *save = NULL;
    char *token = end_name == NULL ? NULL : strtok_r(end_name + 1, " \n", &save);
    for (int field = 3; field < 22 && token != NULL; field++)
    {
        token = strtok_r(NULL, " \n", &save);
    }
    uint64_t parsed;
    int result = token == NULL ? -1 : parse_number(token, UINT64_MAX, &parsed);
    if (result != 0)
    {
        fprintf(stderr, "Cannot read process start identity from %s.\n", path);
    }
    else
    {
        *ticks = parsed;
    }
    free(text);
    return result;
}

/// <summary>Marks the CPUs online at startup from Linux's comma/range CPU list.</summary>
/// <param name="possible">Number of possible CPUs, bounding the output buffer.</param>
/// <param name="online">Zeroed byte array receiving one for each online CPU.</param>
/// <returns>Zero on success, or -1 after rejecting malformed/out-of-range metadata.</returns>
static int read_online_cpus(int possible, unsigned char *online)
{
    char *text = read_text_file("/sys/devices/system/cpu/online");
    if (text == NULL)
    {
        return -1;
    }

    char *cursor = text;
    int result = -1;
    while (*cursor != '\0' && *cursor != '\n')
    {
        char *end;
        errno = 0;
        unsigned long first = strtoul(cursor, &end, 10);
        if (end == cursor || errno == ERANGE || first >= (unsigned long)possible)
        {
            goto invalid;
        }
        cursor = end;
        unsigned long last = first;
        if (*cursor == '-')
        {
            char *begin = ++cursor;
            errno = 0;
            last = strtoul(begin, &end, 10);
            if (end == begin || errno == ERANGE || last < first ||
                last >= (unsigned long)possible)
            {
                goto invalid;
            }
            cursor = end;
        }
        for (unsigned long cpu = first; cpu <= last; cpu++)
        {
            online[cpu] = 1;
        }
        if (*cursor == ',')
        {
            cursor++;
        }
        else if (*cursor != '\0' && *cursor != '\n')
        {
            goto invalid;
        }
    }
    result = 0;
    goto cleanup;

invalid:
    fprintf(stderr, "Unexpected online-CPU list: %s", text);
cleanup:
    free(text);
    return result;
}

/// <summary>Obtains monotonic nanoseconds with explicit clock-error reporting.</summary>
/// <param name="value">Receives the timestamp.</param>
/// <returns>Zero on success or -1 on failure.</returns>
static int monotonic_ns(uint64_t *value)
{
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    {
        perror("Failed to read monotonic clock");
        return -1;
    }
    *value = (uint64_t)now.tv_sec * UINT64_C(1000000000) + (uint64_t)now.tv_nsec;
    return 0;
}

/// <summary>Attaches and enables one software sampling event per startup-online CPU.</summary>
/// <param name="skeleton">Loaded BPF object supplying the perf-event program.</param>
/// <param name="possible">Size of the CPU arrays.</param>
/// <param name="online">Startup-online CPU flags.</param>
/// <param name="frequency">Requested samples/second per running CPU.</param>
/// <param name="links">Zeroed output array owning successful perf attachments.</param>
/// <returns>Number of attached CPUs, or -1 after a diagnostic; caller cleans partial links.</returns>
static int attach_cpu_events(struct native_profile_bpf *skeleton, int possible,
                             const unsigned char *online, unsigned int frequency,
                             struct bpf_link **links)
{
    int attached = 0;
    for (int cpu = 0; cpu < possible; cpu++)
    {
        if (!online[cpu])
        {
            continue;
        }

        struct perf_event_attr attributes =
        {
            .type = PERF_TYPE_SOFTWARE,
            .size = sizeof(attributes),
            .config = PERF_COUNT_SW_CPU_CLOCK,
            .sample_freq = frequency,
            .freq = 1,
            .disabled = 1
        };
        int fd = (int)syscall(SYS_perf_event_open, &attributes, -1, cpu, -1,
                              PERF_FLAG_FD_CLOEXEC);
        if (fd < 0)
        {
            fprintf(stderr, "perf_event_open failed on CPU %d: %s.\n", cpu, strerror(errno));
            return -1;
        }

        links[cpu] = bpf_program__attach_perf_event(skeleton->progs.sample_cpu, fd);
        long error = libbpf_get_error(links[cpu]);
        if (error != 0)
        {
            links[cpu] = NULL;
            close(fd);
            fprintf(stderr, "Failed to attach CPU %d sampler: %s.\n",
                    cpu, strerror((int)-error));
            return -1;
        }

        // libbpf enables the event on successful attachment; the returned link
        // now owns fd and closes it when bpf_link__destroy detaches the sampler.
        attached++;
    }
    if (attached == 0)
    {
        fprintf(stderr, "No online CPU sampling events were attached.\n");
        return -1;
    }
    return attached;
}

/// <summary>Detaches all producers while keeping maps alive for the final export.</summary>
/// <param name="skeleton">Object whose scheduler links will be cleared.</param>
/// <param name="links">Perf links owned by the collector.</param>
/// <param name="possible">Number of link slots.</param>
/// <returns>Zero on success or -1 after reporting any detach failure.</returns>
static int detach_sources(struct native_profile_bpf *skeleton, struct bpf_link **links,
                           int possible)
{
    int result = 0;
    for (int cpu = 0; cpu < possible; cpu++)
    {
        if (bpf_link__destroy(links[cpu]) != 0)
        {
            fprintf(stderr, "Failed to detach CPU %d sampling link.\n", cpu);
            result = -1;
        }
        links[cpu] = NULL;
    }
    int switch_error = bpf_link__destroy(skeleton->links.on_switch);
    int exit_error = bpf_link__destroy(skeleton->links.on_exit);
    if (switch_error != 0 || exit_error != 0)
    {
        fprintf(stderr, "Failed to detach a scheduler profiling link.\n");
        result = -1;
    }
    skeleton->links.on_switch = NULL;
    skeleton->links.on_exit = NULL;
    return result;
}

/// <summary>Exports cumulative aggregates, immutable stacks, and loss counters atomically.</summary>
/// <param name="skeleton">Loaded maps to read.</param>
/// <param name="possible">Number of possible CPUs.</param>
/// <param name="values">Buffer receiving one aggregate value per possible CPU.</param>
/// <param name="diagnostic_values">Buffer receiving one diagnostic counter per CPU.</param>
/// <param name="config">Target identity metadata.</param>
/// <param name="maps">Initial procfs mappings, encoded as bytes rather than JSON paths.</param>
/// <param name="boot_id">Boot UUID for safe later kernel symbolization.</param>
/// <param name="frequency">Requested sample frequency, not a measured delivery guarantee.</param>
/// <param name="elapsed">Elapsed recording nanoseconds.</param>
/// <param name="running">Whether producers are still active.</param>
/// <param name="path">Destination replaced only after a complete export.</param>
/// <returns>Zero on success or -1 after an export/read error.</returns>
static int write_snapshot(struct native_profile_bpf *skeleton, int possible,
                           struct profile_value *values, __u64 *diagnostic_values,
                           const struct profile_config *config, const char *maps,
                           const char *boot_id, unsigned int frequency,
                           uint64_t elapsed, int running, const char *path)
{
    char temporary[PATH_MAX];
    int length = snprintf(temporary, sizeof(temporary), "%s.tmp.%ld", path, (long)getpid());
    if (length < 0 || (size_t)length >= sizeof(temporary))
    {
        fprintf(stderr, "Snapshot output path is too long.\n");
        return -1;
    }
    int fd = open(temporary, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0)
    {
        perror("Failed to create snapshot temporary file");
        return -1;
    }
    FILE *file = fdopen(fd, "w");
    if (file == NULL)
    {
        perror("Failed to open snapshot stream");
        close(fd);
        unlink(temporary);
        return -1;
    }

    fprintf(file, "{\"version\":1,\"pid\":%u,\"start_ticks\":%" PRIu64
            ",\"frequency_hz\":%u,\"elapsed_ns\":%" PRIu64
            ",\"running\":%s,\"boot_id\":\"%s\",\"maps_hex\":\"",
            config->tgid, (uint64_t)config->start_ticks, frequency, elapsed,
            running ? "true" : "false", boot_id);
    // Hex preserves arbitrary pathname bytes without a handwritten JSON string
    // escaper. The report decodes this with the filesystem's surrogate handling.
    for (const unsigned char *byte = (const unsigned char *)maps; *byte; byte++)
    {
        fprintf(file, "%02x", (unsigned int)*byte);
    }
    fputs("\",\"profiles\":[", file);

    struct profile_key key;
    struct profile_key next;
    int map_fd = bpf_map__fd(skeleton->maps.aggregates);
    int result = bpf_map_get_next_key(map_fd, NULL, &next);
    unsigned int rows = 0;
    while (result == 0)
    {
        if (rows == PROFILE_MAX_GROUPS)
        {
            fprintf(stderr, "Aggregate map traversal exceeded capacity.\n");
            goto failure;
        }
        key = next;
        if (bpf_map_lookup_elem(map_fd, &key, values) != 0)
        {
            perror("Failed to read profile aggregate");
            goto failure;
        }
        uint64_t count = 0;
        uint64_t time_ns = 0;
        for (int cpu = 0; cpu < possible; cpu++)
        {
            count += values[cpu].count;
            time_ns += values[cpu].time_ns;
        }
        fprintf(file, "%s{\"kind\":%u,\"user_stack\":%d,\"kernel_stack\":%d,"
                "\"count\":%" PRIu64 ",\"time_ns\":%" PRIu64 "}",
                rows ? "," : "", key.kind, key.user_stack, key.kernel_stack, count, time_ns);
        rows++;
        result = bpf_map_get_next_key(map_fd, &key, &next);
    }
    if (errno != ENOENT)
    {
        perror("Failed to traverse profile aggregates");
        goto failure;
    }

    // Export stacks AFTER aggregates. Every referenced positive ID was inserted
    // before its aggregate; IDs are never replaced or deleted during this run.
    fputs("],\"stacks\":{", file);
    __u32 stack_id;
    __u32 next_id;
    instruction_stack addresses;
    map_fd = bpf_map__fd(skeleton->maps.stacks);
    result = bpf_map_get_next_key(map_fd, NULL, &next_id);
    rows = 0;
    while (result == 0)
    {
        if (rows == PROFILE_MAX_STACKS)
        {
            fprintf(stderr, "Stack map traversal exceeded capacity.\n");
            goto failure;
        }
        stack_id = next_id;
        if (bpf_map_lookup_elem(map_fd, &stack_id, addresses) != 0)
        {
            perror("Failed to read captured stack");
            goto failure;
        }
        fprintf(file, "%s\"%u\":[", rows ? "," : "", stack_id);
        for (int frame = 0; frame < PROFILE_STACK_DEPTH && addresses[frame] != 0; frame++)
        {
            fprintf(file, "%s\"0x%" PRIx64 "\"", frame ? "," : "",
                    (uint64_t)addresses[frame]);
        }
        fputc(']', file);
        rows++;
        result = bpf_map_get_next_key(map_fd, &stack_id, &next_id);
    }
    if (errno != ENOENT)
    {
        perror("Failed to traverse captured stacks");
        goto failure;
    }

    // Pending entries change during live collection, so enumerate them only
    // after detachment. Deleting keys mid-traversal can restart get_next_key.
    unsigned int pending_at_stop = 0;
    if (!running)
    {
        __u32 tid;
        __u32 next_tid;
        map_fd = bpf_map__fd(skeleton->maps.pending);
        result = bpf_map_get_next_key(map_fd, NULL, &next_tid);
        while (result == 0)
        {
            if (pending_at_stop == PROFILE_MAX_THREADS)
            {
                fprintf(stderr, "Pending map traversal exceeded capacity.\n");
                goto failure;
            }
            tid = next_tid;
            pending_at_stop++;
            result = bpf_map_get_next_key(map_fd, &tid, &next_tid);
        }
        if (errno != ENOENT)
        {
            perror("Failed to count unfinished intervals");
            goto failure;
        }
    }

    uint64_t diagnostic_totals[DIAG_COUNT] = {0};
    fputs("},\"pending_at_stop\":", file);
    if (running)
    {
        fputs("null", file);
    }
    else
    {
        fprintf(file, "%u", pending_at_stop);
    }
    fputs(",\"diagnostics\":{", file);
    for (__u32 diagnostic = 0; diagnostic < DIAG_COUNT; diagnostic++)
    {
        if (bpf_map_lookup_elem(bpf_map__fd(skeleton->maps.diagnostics),
                                &diagnostic, diagnostic_values) != 0)
        {
            perror("Failed to read profiler diagnostics");
            goto failure;
        }
        for (int cpu = 0; cpu < possible; cpu++)
        {
            diagnostic_totals[diagnostic] += diagnostic_values[cpu];
        }
        fprintf(file, "%s\"%s\":%" PRIu64, diagnostic ? "," : "",
                diagnostic_names[diagnostic], diagnostic_totals[diagnostic]);
    }
    fputs("}}\n", file);
    if (ferror(file))
    {
        perror("Failed to write snapshot");
        goto failure;
    }
    if (fclose(file) != 0)
    {
        perror("Failed to close snapshot");
        unlink(temporary);
        return -1;
    }
    if (rename(temporary, path) != 0)
    {
        perror("Failed to publish snapshot");
        unlink(temporary);
        return -1;
    }
    fprintf(stderr, "Saved %s: CPU samples=%" PRIu64 ", completed off-CPU intervals=%"
            PRIu64 ", unavailable stack captures=%" PRIu64 ".\n",
            path, diagnostic_totals[DIAG_CPU_SAMPLES],
            diagnostic_totals[DIAG_OFFCPU_INTERVALS], diagnostic_totals[DIAG_STACK_FAILURES]);
    return 0;

failure:
    fclose(file);
    unlink(temporary);
    return -1;
}

/// <summary>Collects one process's cumulative CPU/off-CPU profiles until stopped.</summary>
/// <param name="argc">Number of command-line arguments.</param>
/// <param name="argv">PID, duration, frequency, and snapshot-path options.</param>
/// <returns>EXIT_SUCCESS after detachment/export, or EXIT_FAILURE on a reported error.</returns>
int main(int argc, char **argv)
{
    static const struct option options[] =
    {
        {"pid", required_argument, NULL, 'p'},
        {"duration", required_argument, NULL, 'd'},
        {"frequency", required_argument, NULL, 'f'},
        {"output", required_argument, NULL, 'o'},
        {"help", no_argument, NULL, 'h'},
        {NULL, 0, NULL, 0}
    };
    uint64_t pid = 0;
    uint64_t duration = 0;
    uint64_t frequency = 49;
    const char *output = "profile.json";
    int option;
    while ((option = getopt_long(argc, argv, "p:d:f:o:h", options, NULL)) != -1)
    {
        switch (option)
        {
            case 'p':
                if (parse_number(optarg, INT_MAX, &pid) != 0) return EXIT_FAILURE;
                break;
            case 'd':
                if (parse_number(optarg, UINT32_MAX, &duration) != 0) return EXIT_FAILURE;
                break;
            case 'f':
                if (parse_number(optarg, 1000, &frequency) != 0) return EXIT_FAILURE;
                break;
            case 'o':
                output = optarg;
                break;
            case 'h':
                printf("Usage: %s --pid PID [--duration SECONDS] [--frequency HZ]"
                       " [--output FILE]\n"
                       "Duration 0: until Ctrl+C. Frequency: 1..1000 (default 49).\n",
                       argv[0]);
                return EXIT_SUCCESS;
            default:
                return EXIT_FAILURE;
        }
    }
    if (pid == 0 || frequency == 0 || optind != argc || output[0] == '\0')
    {
        fprintf(stderr, "A positive --pid and frequency are required; see --help.\n");
        return EXIT_FAILURE;
    }

    int status = EXIT_FAILURE;
    int possible = libbpf_num_possible_cpus();
    int pid_fd = -1;
    int started = 0;
    struct native_profile_bpf *skeleton = NULL;
    struct bpf_link **links = NULL;
    unsigned char *online = NULL;
    struct profile_value *values = NULL;
    __u64 *diagnostic_values = NULL;
    char *maps = NULL;
    char *boot_id = NULL;
    uint64_t began = 0;
    struct profile_config config = {.tgid = (__u32)pid};
    struct sigaction action = {.sa_handler = request_stop};
    struct sigaction ignore_pipe = {.sa_handler = SIG_IGN};
    if (possible <= 0 ||
        sigemptyset(&action.sa_mask) != 0 || sigemptyset(&ignore_pipe.sa_mask) != 0 ||
        sigaction(SIGINT, &action, NULL) != 0 || sigaction(SIGTERM, &action, NULL) != 0 ||
        sigaction(SIGPIPE, &ignore_pipe, NULL) != 0)
    {
        fprintf(stderr, "Cannot initialize CPU count/signals (CPU count %d): %s.\n",
                possible, strerror(errno));
        return EXIT_FAILURE;
    }

    links = calloc((size_t)possible, sizeof(*links));
    online = calloc((size_t)possible, sizeof(*online));
    values = calloc((size_t)possible, sizeof(*values));
    diagnostic_values = calloc((size_t)possible, sizeof(*diagnostic_values));
    if (links == NULL || online == NULL || values == NULL || diagnostic_values == NULL)
    {
        fprintf(stderr, "Failed to allocate profiler CPU buffers.\n");
        goto cleanup;
    }

    // pidfd becomes readable when the process exits, avoiding a busy-wait loop.
    // The BPF start-tick check separately prevents attribution to a reused PID.
    pid_fd = (int)syscall(SYS_pidfd_open, (pid_t)pid, 0);
    if (pid_fd < 0)
    {
        perror("Failed to open target pidfd");
        goto cleanup;
    }
    long ticks = sysconf(_SC_CLK_TCK);
    if (ticks <= 0 || ticks > 1000000000L || 1000000000L % ticks != 0)
    {
        fprintf(stderr, "Unsupported USER_HZ conversion: %ld ticks/second.\n", ticks);
        goto cleanup;
    }
    config.ns_per_tick = UINT64_C(1000000000) / (uint64_t)ticks;
    if (read_start_ticks((unsigned int)pid, &config.start_ticks) != 0 ||
        read_online_cpus(possible, online) != 0)
    {
        goto cleanup;
    }
    char maps_path[64];
    snprintf(maps_path, sizeof(maps_path), "/proc/%u/maps", config.tgid);
    maps = read_text_file(maps_path);
    boot_id = read_text_file("/proc/sys/kernel/random/boot_id");
    if (maps == NULL || boot_id == NULL)
    {
        goto cleanup;
    }
    boot_id[strcspn(boot_id, "\r\n")] = '\0';
    struct pollfd target = {.fd = pid_fd, .events = POLLIN};
    int target_ready = poll(&target, 1, 0);
    if (target_ready != 0)
    {
        if (target_ready < 0)
        {
            perror("Failed to check target pidfd");
        }
        else
        {
            fprintf(stderr, "Target exited while reading startup metadata.\n");
        }
        goto cleanup;
    }

    skeleton = native_profile_bpf__open();
    if (skeleton == NULL)
    {
        fprintf(stderr, "Failed to open BPF object; see libbpf diagnostics.\n");
        goto cleanup;
    }
    int error = native_profile_bpf__load(skeleton);
    if (error != 0)
    {
        fprintf(stderr, "Failed to load profiler: %s (%d).\n", strerror(-error), error);
        goto cleanup;
    }
    __u32 key = 0;
    if (bpf_map_update_elem(bpf_map__fd(skeleton->maps.configuration),
                            &key, &config, BPF_ANY) != 0 ||
        monotonic_ns(&began) != 0)
    {
        perror("Failed to configure profiler");
        goto cleanup;
    }

    skeleton->links.on_switch = bpf_program__attach_tracepoint(
        skeleton->progs.on_switch, "sched", "sched_switch");
    long link_error = libbpf_get_error(skeleton->links.on_switch);
    if (link_error != 0)
    {
        skeleton->links.on_switch = NULL;
        fprintf(stderr, "Failed to attach sched_switch: %s.\n", strerror((int)-link_error));
        goto cleanup;
    }
    skeleton->links.on_exit = bpf_program__attach_tracepoint(
        skeleton->progs.on_exit, "sched", "sched_process_exit");
    link_error = libbpf_get_error(skeleton->links.on_exit);
    if (link_error != 0)
    {
        skeleton->links.on_exit = NULL;
        fprintf(stderr, "Failed to attach process exit: %s.\n", strerror((int)-link_error));
        goto cleanup;
    }
    int attached_cpus = attach_cpu_events(skeleton, possible, online,
                                          (unsigned int)frequency, links);
    if (attached_cpus < 0)
    {
        goto cleanup;
    }
    started = 1;
    status = EXIT_SUCCESS;
    fprintf(stderr, "Profiling PID %u on %d CPUs at requested %" PRIu64
            " Hz. Snapshots every 5 seconds; Ctrl+C stops.\n",
            config.tgid, attached_cpus, frequency);

    uint64_t last_snapshot = began;
    while (!stop_requested)
    {
        int ready = poll(&target, 1, 1000);
        if (ready < 0 && errno != EINTR)
        {
            perror("Failed to wait for target exit");
            status = EXIT_FAILURE;
            break;
        }
        uint64_t now;
        if (monotonic_ns(&now) != 0)
        {
            status = EXIT_FAILURE;
            break;
        }
        if (ready > 0 && (target.revents & (POLLERR | POLLNVAL)) != 0)
        {
            fprintf(stderr, "Target pidfd poll failed with revents=0x%x.\n",
                    (unsigned int)target.revents);
            status = EXIT_FAILURE;
            break;
        }
        if (ready > 0)
        {
            fprintf(stderr, "Target process exited; stopping capture.\n");
            break;
        }
        if (duration != 0 && now - began >= duration * UINT64_C(1000000000))
        {
            break;
        }
        if (now - last_snapshot >= UINT64_C(5000000000))
        {
            if (write_snapshot(skeleton, possible, values, diagnostic_values, &config,
                                maps, boot_id, (unsigned int)frequency,
                                now - began, 1, output) != 0)
            {
                status = EXIT_FAILURE;
                break;
            }
            last_snapshot = now;
        }
    }

cleanup:
    if (skeleton != NULL && links != NULL)
    {
        if (detach_sources(skeleton, links, possible) != 0)
        {
            status = EXIT_FAILURE;
        }
        if (started && status == EXIT_SUCCESS)
        {
            uint64_t ended;
            if (monotonic_ns(&ended) != 0 ||
                write_snapshot(skeleton, possible, values, diagnostic_values, &config,
                                maps, boot_id, (unsigned int)frequency,
                                ended - began, 0, output) != 0)
            {
                status = EXIT_FAILURE;
            }
        }
    }
    native_profile_bpf__destroy(skeleton);
    if (pid_fd >= 0) close(pid_fd);
    free(boot_id);
    free(maps);
    free(diagnostic_values);
    free(values);
    free(online);
    free(links);
    return status;
}
