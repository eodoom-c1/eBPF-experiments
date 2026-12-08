// SPDX-License-Identifier: MIT
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <linux/ethtool.h>
#include <linux/if_link.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include "xdp_guard.h"
#include "xdp_guard.skel.h"

static volatile sig_atomic_t stop_requested;

static const char *const class_names[PACKET_CLASS_COUNT] =
{
    [PACKET_ARP] = "PASS ARP",
    [PACKET_IPV4_TCP] = "PASS IPv4 TCP",
    [PACKET_IPV4_UDP_OTHER] = "PASS other IPv4 UDP",
    [PACKET_IPV6] = "PASS IPv6",
    [PACKET_OTHER] = "PASS other",
    [PACKET_UNSUPPORTED] = "PASS unsupported",
    [PACKET_MALFORMED] = "PASS malformed",
    [PACKET_SELECTED_PASS] = "PASS selected UDP",
    [PACKET_RATE_DROP] = "DROP rate limit",
    [PACKET_ABORTED] = "ABORT internal error"
};

/// <summary>Requests normal shutdown so main can detach its XDP program.</summary>
/// <param name="signal_number">SIGINT or SIGTERM delivered to the loader.</param>
static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

/// <summary>Parses the optional aggregate packets-per-second setting.</summary>
/// <param name="text">Unsigned decimal text; zero disables limiting.</param>
/// <param name="rate">Receives the validated 32-bit value.</param>
/// <returns>Zero on success, or -1 after reporting invalid input.</returns>
static int parse_rate(const char *text, __u32 *rate)
{
    char *end;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 10);

    // Reject signs, leading whitespace, trailing characters, and overflow.
    if (text[0] < '0' || text[0] > '9' || *end != '\0' ||
        errno == ERANGE || value > UINT32_MAX)
    {
        fprintf(stderr, "Rate must be a decimal integer from 0 to %" PRIu32 ".\n",
                (uint32_t)UINT32_MAX);
        return -1;
    }

    *rate = (__u32)value;
    return 0;
}

/// <summary>Resolves the fixed lab interface and refuses non-veth devices.</summary>
/// <returns>The positive interface index, or -1 after reporting a failure.</returns>
/// <remarks>This only inspects the interface; it does not create or configure links.</remarks>
static int find_lab_interface(void)
{
    unsigned int index = if_nametoindex(LAB_INTERFACE);
    if (index == 0 || index > INT_MAX)
    {
        fprintf(stderr, "Cannot resolve lab interface %s; create the README lab first.\n",
                LAB_INTERFACE);
        return -1;
    }

    // ETHTOOL_GDRVINFO asks the device driver for its name. Checking "veth"
    // prevents attaching to a physical NIC merely renamed to match the lab.
    int socket_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (socket_fd < 0)
    {
        perror("Failed to open interface-inspection socket");
        return -1;
    }

    struct ethtool_drvinfo driver = {.cmd = ETHTOOL_GDRVINFO};
    struct ifreq request = {0};
    memcpy(request.ifr_name, LAB_INTERFACE, sizeof(LAB_INTERFACE));
    request.ifr_data = (void *)&driver;

    if (ioctl(socket_fd, SIOCETHTOOL, &request) != 0)
    {
        perror("Failed to inspect lab interface driver");
        close(socket_fd);
        return -1;
    }

    if (close(socket_fd) != 0)
    {
        perror("Failed to close interface-inspection socket");
        return -1;
    }

    if (strncmp(driver.driver, "veth", sizeof(driver.driver)) != 0)
    {
        fprintf(stderr, "Refusing %s: expected a veth device, got driver '%.*s'.\n",
                LAB_INTERFACE, (int)sizeof(driver.driver), driver.driver);
        return -1;
    }

    return (int)index;
}

/// <summary>Aggregates possible-CPU counters and prints cumulative classifications.</summary>
/// <param name="map_fd">Descriptor for the per-CPU statistics array.</param>
/// <param name="cpu_count">Number of possible CPUs, including offline CPUs.</param>
/// <param name="cpu_values">Buffer receiving one packet_count per possible CPU.</param>
/// <returns>Zero on success, or -1 after reporting a map-read/output error.</returns>
static int print_snapshot(int map_fd, int cpu_count, struct packet_count *cpu_values)
{
    uint64_t total_packets = 0;
    uint64_t total_bytes = 0;

    printf("\n%-26s %16s %16s\n", "CUMULATIVE CLASSIFICATION", "PACKETS", "BYTES");
    for (__u32 classification = 0; classification < PACKET_CLASS_COUNT; classification++)
    {
        // The userspace API copies values, rather than returning a live pointer.
        // A per-CPU lookup copies every possible CPU slot for this one key.
        if (bpf_map_lookup_elem(map_fd, &classification, cpu_values) != 0)
        {
            perror("Failed to read XDP packet counters");
            return -1;
        }

        uint64_t packets = 0;
        uint64_t bytes = 0;
        for (int cpu = 0; cpu < cpu_count; cpu++)
        {
            packets += cpu_values[cpu].packets;
            bytes += cpu_values[cpu].bytes;
        }

        total_packets += packets;
        total_bytes += bytes;
        printf("%-26s %16" PRIu64 " %16" PRIu64 "\n",
               class_names[classification], packets, bytes);
    }

    printf("%-26s %16" PRIu64 " %16" PRIu64 "\n", "TOTAL", total_packets, total_bytes);
    if (fflush(stdout) != 0 || ferror(stdout))
    {
        perror("Failed to write XDP statistics");
        return -1;
    }

    return 0;
}

/// <summary>Configures and attaches a lab-only generic XDP program until shutdown.</summary>
/// <param name="argc">Argument count; at most one optional rate is accepted.</param>
/// <param name="argv">Program name followed by optional packets/second or --help.</param>
/// <returns>EXIT_SUCCESS after normal detachment, or EXIT_FAILURE after a reported error.</returns>
int main(int argc, char **argv)
{
    struct xdp_guard_bpf *skeleton = NULL;
    struct packet_count *cpu_values = NULL;
    struct sigaction action = {0};
    __u32 packets_per_second = 0;
    int attached = 0;
    int status = EXIT_FAILURE;
    int error;

    if (argc == 2 && strcmp(argv[1], "--help") == 0)
    {
        printf("Usage: %s [packets-per-second]\n"
               "0 (default): pass-only; positive: limit IPv4 UDP destination %u.\n"
               "Only the lab veth %s is accepted, in generic XDP mode.\n",
               argv[0], LIMITED_UDP_PORT, LAB_INTERFACE);
        return EXIT_SUCCESS;
    }

    if (argc > 2)
    {
        fprintf(stderr, "Usage: %s [packets-per-second]\n", argv[0]);
        return EXIT_FAILURE;
    }

    if (argc == 2 && parse_rate(argv[1], &packets_per_second) != 0)
    {
        return EXIT_FAILURE;
    }

    int ifindex = find_lab_interface();
    if (ifindex < 0)
    {
        return EXIT_FAILURE;
    }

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
        fprintf(stderr, "Failed to allocate per-CPU statistics buffer.\n");
        goto cleanup;
    }

    skeleton = xdp_guard_bpf__open();
    if (skeleton == NULL)
    {
        fprintf(stderr, "Failed to open the BPF object; see libbpf diagnostics.\n");
        goto cleanup;
    }

    // Loading creates the maps, including zeroed configuration/window values,
    // and asks the verifier to accept all packet accesses and lock paths.
    error = xdp_guard_bpf__load(skeleton);
    if (error != 0)
    {
        fprintf(stderr, "Failed to load XDP classifier: %s (%d).\n",
                strerror(-error), error);
        goto cleanup;
    }

    __u32 key = 0;
    if (bpf_map_update_elem(bpf_map__fd(skeleton->maps.rate_config),
                            &key, &packets_per_second, BPF_ANY) != 0)
    {
        perror("Failed to configure the XDP rate");
        goto cleanup;
    }

    // Explicit attachment lets us choose generic/SKB mode for the VM lab.
    // UPDATE_IF_NOEXIST refuses to replace an already attached program.
    error = bpf_xdp_attach(ifindex, bpf_program__fd(skeleton->progs.classify_packet),
                           XDP_FLAGS_SKB_MODE | XDP_FLAGS_UPDATE_IF_NOEXIST, NULL);
    if (error != 0)
    {
        fprintf(stderr, "Failed to attach to %s without replacement: %s (%d).\n",
                LAB_INTERFACE, strerror(-error), error);
        goto cleanup;
    }

    attached = 1;
    printf("Generic XDP on %s ingress. IPv4 UDP destination port: %u.\n",
           LAB_INTERFACE, LIMITED_UDP_PORT);
    if (packets_per_second == 0)
    {
        puts("PASS-ONLY mode: rate limiting is disabled.");
    }
    else
    {
        printf("LIMIT mode: %" PRIu32 " selected packets per one-second window,"
               " shared across CPUs.\n", (uint32_t)packets_per_second);
    }

    puts("Press Ctrl+C to detach. Use normal shutdown, not kill -9.");
    while (!stop_requested)
    {
        if (print_snapshot(bpf_map__fd(skeleton->maps.statistics),
                            cpu_count, cpu_values) != 0)
        {
            goto cleanup;
        }

        sleep(1);
    }

    status = EXIT_SUCCESS;

cleanup:
    if (attached)
    {
        // Rtnetlink XDP attachments are not automatically released by closing a
        // skeleton. EXPECTED_FD (via old_prog_fd) makes detachment conditional
        // on this exact program still being installed, avoiding a replacement.
        LIBBPF_OPTS(bpf_xdp_attach_opts, options,
            .old_prog_fd = bpf_program__fd(skeleton->progs.classify_packet));
        error = bpf_xdp_detach(ifindex, XDP_FLAGS_SKB_MODE, &options);
        if (error != 0)
        {
            fprintf(stderr, "Failed to detach our XDP program: %s (%d).\n"
                    "Inspect the lab link; do not remove an unknown replacement.\n",
                    strerror(-error), error);
            status = EXIT_FAILURE;
        }
        else
        {
            puts("Detached our XDP program.");
            if (status == EXIT_SUCCESS &&
                print_snapshot(bpf_map__fd(skeleton->maps.statistics),
                                cpu_count, cpu_values) != 0)
            {
                status = EXIT_FAILURE;
            }
        }
    }

    xdp_guard_bpf__destroy(skeleton);
    free(cpu_values);
    return status;
}
