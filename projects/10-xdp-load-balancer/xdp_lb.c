// SPDX-License-Identifier: MIT
#include <arpa/inet.h>
#include <errno.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <linux/ethtool.h>
#include <linux/if_link.h>
#include <linux/sockios.h>
#include <net/if.h>
#include <sys/ioctl.h>
#include <sys/socket.h>

#include <bpf/bpf.h>
#include <bpf/libbpf.h>
#include "xdp_lb.h"
#include "xdp_lb.skel.h"

static volatile sig_atomic_t stop_requested;
static const char *const interface_names[3] = {"p10-front", "p10-a", "p10-b"};
static const __u8 interface_macs[3][6] =
{
    {0x02, 0x10, 0x00, 0x00, 0x00, 0x01},
    {0x02, 0x10, 0x00, 0x01, 0x00, 0x01},
    {0x02, 0x10, 0x00, 0x02, 0x00, 0x01}
};
static const char *const state_names[BACKEND_STATE_COUNT] = {"up", "drain", "down"};
static const char *const result_names[RESULT_COUNT] =
{
    "PASS unrelated", "REDIRECT new flow", "REDIRECT cached flow", "REDIRECT reply",
    "DROP malformed", "DROP fragment", "DROP IPv4 options", "DROP TTL",
    "DROP oversize", "DROP no UP backend", "DROP backend DOWN", "DROP no reverse flow",
    "DROP flow insertion", "DROP flow/MAC mismatch", "ABORT configuration", "ABORT redirect"
};

/// <summary>Requests normal shutdown so all three XDP attachments can be removed.</summary>
static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

/// <summary>Inspects one fixed lab port without changing its configuration.</summary>
/// <param name="slot">Frontend, backend A, or backend B index in the fixed interface arrays.</param>
/// <param name="port">Receives the validated interface index and MAC address.</param>
/// <returns>Zero on success, or -1 after refusing a missing, foreign, or misconfigured link.</returns>
static int inspect_port(unsigned int slot, struct lb_interface *port)
{
    const char *name = interface_names[slot];
    unsigned int index = if_nametoindex(name);
    if (index == 0 || index > INT_MAX)
    {
        fprintf(stderr, "Cannot resolve %s; run the lab setup first.\n", name);
        return -1;
    }
    char path[128];
    snprintf(path, sizeof(path), "/sys/class/net/%s/ifalias", name);
    FILE *source = fopen(path, "r");
    if (source == NULL)
    {
        perror("Cannot read lab ownership marker");
        return -1;
    }
    char marker[64];
    char *read = fgets(marker, sizeof(marker), source);
    int close_error = fclose(source);
    if (read == NULL || close_error != 0)
    {
        fprintf(stderr, "Cannot read ownership marker for %s.\n", name);
        return -1;
    }
    marker[strcspn(marker, "\r\n")] = '\0';
    if (strcmp(marker, LB_MARKER) != 0)
    {
        fprintf(stderr, "Refusing %s: missing %s ownership marker.\n", name, LB_MARKER);
        return -1;
    }
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
    {
        perror("Cannot open interface inspection socket");
        return -1;
    }
    struct ifreq request = {0};
    memcpy(request.ifr_name, name, strlen(name) + 1);
    struct ethtool_drvinfo driver = {.cmd = ETHTOOL_GDRVINFO};
    request.ifr_data = (void *)&driver;
    int result = -1;
    if (ioctl(fd, SIOCETHTOOL, &request) != 0)
    {
        perror("Cannot inspect lab driver");
        goto cleanup;
    }
    if (strncmp(driver.driver, "veth", sizeof(driver.driver)) != 0)
    {
        fprintf(stderr, "Refusing %s: it is not a veth device.\n", name);
        goto cleanup;
    }
    if (ioctl(fd, SIOCGIFHWADDR, &request) != 0)
    {
        perror("Cannot inspect lab MAC");
        goto cleanup;
    }
    if (memcmp(request.ifr_hwaddr.sa_data, interface_macs[slot], 6) != 0)
    {
        fprintf(stderr, "Refusing %s: unexpected MAC address.\n", name);
        goto cleanup;
    }
    if (ioctl(fd, SIOCGIFMTU, &request) != 0)
    {
        perror("Cannot inspect lab MTU");
        goto cleanup;
    }
    if (request.ifr_mtu != LB_MTU)
    {
        fprintf(stderr, "Refusing %s: expected MTU %d.\n", name, LB_MTU);
        goto cleanup;
    }
    if (ioctl(fd, SIOCGIFFLAGS, &request) != 0)
    {
        perror("Cannot inspect lab link flags");
        goto cleanup;
    }
    if ((request.ifr_flags & (IFF_UP | IFF_RUNNING)) != (IFF_UP | IFF_RUNNING))
    {
        fprintf(stderr, "Refusing %s: link and peer must be up.\n", name);
        goto cleanup;
    }
    port->ifindex = index;
    memcpy(port->mac, interface_macs[slot], 6);
    result = 0;

cleanup:
    if (close(fd) != 0)
    {
        perror("Cannot close interface inspection socket");
        result = -1;
    }
    return result;
}

/// <summary>Prints backend controls, bounded flow occupancy, and per-CPU packet decisions.</summary>
/// <param name="skeleton">Loaded maps to inspect.</param>
/// <param name="possible">Number of possible CPUs, not just online CPUs.</param>
/// <param name="buffer">Reusable per-CPU counter lookup buffer.</param>
/// <returns>Zero on success, or -1 after a read/traversal/output error.</returns>
static int print_snapshot(struct xdp_lb_bpf *skeleton, int possible, struct lb_count *buffer)
{
    __u32 states[LB_BACKENDS];
    unsigned int counts[LB_BACKENDS] = {0};
    for (__u32 backend = 0; backend < LB_BACKENDS; backend++)
    {
        if (bpf_map_lookup_elem(bpf_map__fd(skeleton->maps.backend_states),
                                &backend, &states[backend]) != 0)
        {
            perror("Cannot read backend state");
            return -1;
        }
        if (states[backend] >= BACKEND_STATE_COUNT)
        {
            fprintf(stderr, "Invalid backend state in control map.\n");
            return -1;
        }
    }
    struct lb_flow_key key;
    struct lb_flow_key next;
    int fd = bpf_map__fd(skeleton->maps.flows);
    int result = bpf_map_get_next_key(fd, NULL, &next);
    unsigned int total = 0;
    // Flow keys/values are never deleted or replaced while attached. Concurrent
    // insertion can make a live count approximate, but cannot restart traversal.
    while (result == 0)
    {
        if (total++ == LB_MAX_FLOWS)
        {
            fprintf(stderr, "Flow traversal exceeded capacity.\n");
            return -1;
        }
        key = next;
        struct lb_flow flow;
        if (bpf_map_lookup_elem(fd, &key, &flow) != 0)
        {
            perror("Cannot read flow entry");
            return -1;
        }
        if (flow.backend >= LB_BACKENDS)
        {
            fprintf(stderr, "Invalid cached backend index.\n");
            return -1;
        }
        counts[flow.backend]++;
        result = bpf_map_get_next_key(fd, &key, &next);
    }
    if (errno != ENOENT)
    {
        perror("Cannot traverse flows");
        return -1;
    }
    printf("\nCached flows: %u/%d; A=%s (%u), B=%s (%u).\n", total, LB_MAX_FLOWS,
           state_names[states[0]], counts[0], state_names[states[1]], counts[1]);
    printf("%-28s %16s %16s\n", "CUMULATIVE DECISION", "PACKETS", "BYTES");
    for (__u32 classification = 0; classification < RESULT_COUNT; classification++)
    {
        if (bpf_map_lookup_elem(bpf_map__fd(skeleton->maps.statistics),
                                &classification, buffer) != 0)
        {
            perror("Cannot read load-balancer statistics");
            return -1;
        }
        uint64_t packets = 0;
        uint64_t bytes = 0;
        for (int cpu = 0; cpu < possible; cpu++)
        {
            packets += buffer[cpu].packets;
            bytes += buffer[cpu].bytes;
        }
        printf("%-28s %16" PRIu64 " %16" PRIu64 "\n",
               result_names[classification], packets, bytes);
    }
    if (ferror(stdout) || fflush(stdout) != 0)
    {
        perror("Cannot write load-balancer statistics");
        return -1;
    }
    return 0;
}

/// <summary>Applies an explicit operator command; invalid commands are reported without mutation.</summary>
/// <param name="line">Complete command line without its newline.</param>
/// <param name="skeleton">Loaded control and observation maps.</param>
/// <param name="possible">Possible-CPU count for a status request.</param>
/// <param name="buffer">Reusable per-CPU statistics buffer.</param>
/// <returns>Zero after handling/rejecting input, or -1 after a map/output error.</returns>
static int handle_command(const char *line, struct xdp_lb_bpf *skeleton,
                           int possible, struct lb_count *buffer)
{
    if (line[0] == '\0') return 0;
    if (strcmp(line, "quit") == 0)
    {
        stop_requested = 1;
        return 0;
    }
    if (strcmp(line, "status") == 0)
    {
        return print_snapshot(skeleton, possible, buffer);
    }
    char backend;
    char word[16];
    char extra;
    __u32 state;
    if (sscanf(line, " %c %15s %c", &backend, word, &extra) != 2 ||
        (backend != 'a' && backend != 'A' && backend != 'b' && backend != 'B'))
    {
        fprintf(stderr, "Commands: a|b up|drain|down, status, quit.\n");
        return 0;
    }
    if (strcmp(word, "up") == 0) state = BACKEND_UP;
    else if (strcmp(word, "drain") == 0) state = BACKEND_DRAIN;
    else if (strcmp(word, "down") == 0) state = BACKEND_DOWN;
    else
    {
        fprintf(stderr, "Invalid backend state; choose up, drain, or down.\n");
        return 0;
    }
    __u32 index = backend == 'a' || backend == 'A' ? 0 : 1;
    if (bpf_map_update_elem(bpf_map__fd(skeleton->maps.backend_states),
                            &index, &state, BPF_ANY) != 0)
    {
        perror("Cannot update backend state");
        return -1;
    }
    printf("Backend %c -> %s. Cached flows remain pinned; DOWN drops them.\n",
           index == 0 ? 'A' : 'B', state_names[state]);
    if (fflush(stdout) != 0)
    {
        perror("Cannot write backend control result");
        return -1;
    }
    return 0;
}

/// <summary>Runs a lab-only three-port generic-XDP load balancer with manual health controls.</summary>
/// <param name="argc">Argument count; --help or --benchmark is optional.</param>
/// <param name="argv">Benchmark mode suppresses periodic map scans but retains operator shutdown.</param>
/// <returns>EXIT_SUCCESS after owned detachment, or EXIT_FAILURE on a reported error.</returns>
int main(int argc, char **argv)
{
    if (argc == 2 && strcmp(argv[1], "--help") == 0)
    {
        printf("Usage: %s [--benchmark]\n"
               "Fixed Project 10 veth lab only. Commands: a|b up|drain|down, status, quit.\n"
               "--benchmark: READY after attachment; no periodic snapshots during measurement.\n",
               argv[0]);
        return EXIT_SUCCESS;
    }
    int benchmark = argc == 2 && strcmp(argv[1], "--benchmark") == 0;
    if (argc != 1 && !benchmark)
    {
        fprintf(stderr, "Usage: %s [--help|--benchmark]\n", argv[0]);
        return EXIT_FAILURE;
    }
    struct xdp_lb_bpf *skeleton = NULL;
    struct lb_count *buffer = NULL;
    struct lb_interface ports[3] = {0};
    struct lb_config config = {0};
    int attached[3] = {0};
    int status = EXIT_FAILURE;
    int program_fd = -1;
    int possible = libbpf_num_possible_cpus();
    if (possible <= 0)
    {
        fprintf(stderr, "Cannot determine possible CPU count (%d).\n", possible);
        return EXIT_FAILURE;
    }
    for (unsigned int port = 0; port < 3; port++)
    {
        if (inspect_port(port, &ports[port]) != 0) return EXIT_FAILURE;
    }
    config.frontend = ports[0];
    const char *const backend_addresses[LB_BACKENDS] = {"198.18.1.2", "198.18.2.2"};
    if (inet_pton(AF_INET, "198.18.0.100", &config.vip) != 1)
    {
        fprintf(stderr, "Invalid built-in VIP.\n");
        return EXIT_FAILURE;
    }
    for (unsigned int backend = 0; backend < LB_BACKENDS; backend++)
    {
        config.backends[backend].interface = ports[backend + 1];
        memcpy(config.backends[backend].destination_mac, interface_macs[backend + 1], 6);
        config.backends[backend].destination_mac[5] = 2;
        if (inet_pton(AF_INET, backend_addresses[backend], &config.backends[backend].ipv4) != 1)
        {
            fprintf(stderr, "Invalid built-in backend address.\n");
            return EXIT_FAILURE;
        }
    }
    struct sigaction action = {.sa_handler = request_stop};
    struct sigaction ignore_pipe = {.sa_handler = SIG_IGN};
    if (sigemptyset(&action.sa_mask) != 0 || sigemptyset(&ignore_pipe.sa_mask) != 0 ||
        sigaction(SIGINT, &action, NULL) != 0 || sigaction(SIGTERM, &action, NULL) != 0 ||
        sigaction(SIGPIPE, &ignore_pipe, NULL) != 0)
    {
        perror("Cannot install shutdown signals");
        return EXIT_FAILURE;
    }
    buffer = calloc((size_t)possible, sizeof(*buffer));
    if (buffer == NULL)
    {
        fprintf(stderr, "Cannot allocate per-CPU statistics buffer.\n");
        goto cleanup;
    }
    skeleton = xdp_lb_bpf__open();
    if (skeleton == NULL)
    {
        fprintf(stderr, "Cannot open BPF object; see libbpf diagnostics.\n");
        goto cleanup;
    }
    skeleton->rodata->configuration = config;
    int error = xdp_lb_bpf__load(skeleton);
    if (error != 0)
    {
        fprintf(stderr, "Cannot load XDP balancer: %s (%d).\n", strerror(-error), error);
        goto cleanup;
    }
    for (__u32 backend = 0; backend < LB_BACKENDS; backend++)
    {
        __u32 state = BACKEND_UP;
        if (bpf_map_update_elem(bpf_map__fd(skeleton->maps.backend_states),
                                &backend, &state, BPF_ANY) != 0)
        {
            perror("Cannot initialize backend state");
            goto cleanup;
        }
    }
    program_fd = bpf_program__fd(skeleton->progs.balance_udp);
    for (unsigned int port = 0; port < 3; port++)
    {
        error = bpf_xdp_attach((int)ports[port].ifindex, program_fd,
                               XDP_FLAGS_SKB_MODE | XDP_FLAGS_UPDATE_IF_NOEXIST, NULL);
        if (error != 0)
        {
            fprintf(stderr, "Cannot attach to %s without replacement: %s (%d).\n",
                    interface_names[port], strerror(-error), error);
            goto cleanup;
        }
        attached[port] = 1;
    }
    puts("UDP VIP 198.18.0.100:9090 -> A 198.18.1.2:9090 / B 198.18.2.2:9090.");
    puts("Commands: a|b up|drain|down, status, quit. Ctrl+C also detaches.");
    puts("Manual health only. Flow entries persist until restart; no live-flow remapping.");
    if (print_snapshot(skeleton, possible, buffer) != 0) goto cleanup;
    if (benchmark)
    {
        puts("READY");
        if (fflush(stdout) != 0)
        {
            perror("Cannot announce benchmark readiness");
            goto cleanup;
        }
    }
    struct timespec last;
    if (clock_gettime(CLOCK_MONOTONIC, &last) != 0)
    {
        perror("Cannot read snapshot clock");
        goto cleanup;
    }
    status = EXIT_SUCCESS;
    struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
    char command[64];
    size_t used = 0;
    int discard = 0;
    while (!stop_requested)
    {
        int ready = poll(&input, 1, 1000);
        if (ready < 0 && errno != EINTR)
        {
            perror("Cannot poll operator input");
            status = EXIT_FAILURE;
            break;
        }
        if (ready > 0)
        {
            if (input.revents & (POLLERR | POLLNVAL))
            {
                fprintf(stderr, "Operator input poll failed: 0x%x.\n",
                        (unsigned int)input.revents);
                status = EXIT_FAILURE;
                break;
            }
            char chunk[256];
            ssize_t bytes = read(input.fd, chunk, sizeof(chunk));
            if (bytes < 0 && errno != EINTR)
            {
                perror("Cannot read operator command");
                status = EXIT_FAILURE;
                break;
            }
            if (bytes == 0)
            {
                input.fd = -1;
                fprintf(stderr, "Operator input closed; commands disabled, signals still stop capture.\n");
                if (used != 0 || discard) fprintf(stderr, "Discarded incomplete command.\n");
                used = 0;
                discard = 0;
            }
            for (ssize_t index = 0; index < bytes; index++)
            {
                if (chunk[index] == '\n')
                {
                    if (discard)
                    {
                        fprintf(stderr, "Command too long; discarded without changing state.\n");
                    }
                    else
                    {
                        command[used] = '\0';
                        if (handle_command(command, skeleton, possible, buffer) != 0)
                        {
                            status = EXIT_FAILURE;
                            stop_requested = 1;
                        }
                    }
                    used = 0;
                    discard = 0;
                    if (stop_requested) break;
                }
                else if (chunk[index] != '\r')
                {
                    if (!discard && used < sizeof(command) - 1) command[used++] = chunk[index];
                    else discard = 1;
                }
            }
        }
        struct timespec now;
        if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        {
            perror("Cannot read snapshot clock");
            status = EXIT_FAILURE;
            break;
        }
        if (!benchmark && now.tv_sec - last.tv_sec >= 5)
        {
            if (print_snapshot(skeleton, possible, buffer) != 0)
            {
                status = EXIT_FAILURE;
                break;
            }
            last = now;
        }
    }

cleanup:
    for (unsigned int port = 0; port < 3; port++)
    {
        if (!attached[port]) continue;
        // Closing a skeleton does not undo a rtnetlink XDP attachment.
        // Expected-FD matching refuses to detach an unknown replacement.
        LIBBPF_OPTS(bpf_xdp_attach_opts, options, .old_prog_fd = program_fd);
        int error = bpf_xdp_detach((int)ports[port].ifindex, XDP_FLAGS_SKB_MODE, &options);
        if (error != 0)
        {
            fprintf(stderr, "Cannot detach our program from %s: %s (%d).\n"
                    "Inspect the lab; cleanup can remove its marked links.\n",
                    interface_names[port], strerror(-error), error);
            status = EXIT_FAILURE;
        }
    }
    if (status == EXIT_SUCCESS && print_snapshot(skeleton, possible, buffer) != 0)
    {
        status = EXIT_FAILURE;
    }
    xdp_lb_bpf__destroy(skeleton);
    free(buffer);
    return status;
}
