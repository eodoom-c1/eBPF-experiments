// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <endian.h>
#include <errno.h>
#include <inttypes.h>
#include <poll.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include "../xdp_lb.h"

#define BATCH 64
#define MAX_PAYLOAD 1200
#define MAX_FLOWS 1024
#define HISTOGRAM_US 1000000
#define SECOND UINT64_C(1000000000)
#define MAGIC UINT64_C(0x50313042454e4348)

static volatile sig_atomic_t stopped;

struct client_stats
{
    uint64_t sent;
    uint64_t received;
    uint64_t duplicates;
    uint64_t invalid;
    uint64_t tx_drops;
    uint64_t missed_schedule;
    uint64_t rtt_sum_ns;
    uint64_t rtt_overflow;
};

/// <summary>Requests a normal stop; no I/O is performed in the signal handler.</summary>
static void request_stop(int signal_number)
{
    (void)signal_number;
    stopped = 1;
}

/// <summary>Returns monotonic nanoseconds or terminates with the actual clock error.</summary>
static uint64_t now_ns(void)
{
    struct timespec value;
    if (clock_gettime(CLOCK_MONOTONIC, &value) != 0)
    {
        perror("clock_gettime");
        exit(EXIT_FAILURE);
    }
    return (uint64_t)value.tv_sec * SECOND + (uint64_t)value.tv_nsec;
}

/// <summary>Parses a positive bounded decimal argument and rejects signs/trailing data.</summary>
static uint64_t number(const char *text, uint64_t maximum)
{
    char *end;
    errno = 0;
    unsigned long long value = strtoull(text, &end, 10);
    if (text[0] < '0' || text[0] > '9' || *end != '\0' ||
        errno == ERANGE || value == 0 || value > maximum)
    {
        fprintf(stderr, "Invalid numeric argument: %s\n", text);
        exit(EXIT_FAILURE);
    }
    return value;
}

/// <summary>Stores an unaligned network-order 64-bit payload field.</summary>
static void put64(unsigned char *destination, uint64_t value)
{
    value = htobe64(value);
    memcpy(destination, &value, sizeof(value));
}

/// <summary>Reads an unaligned network-order 64-bit payload field.</summary>
static uint64_t get64(const unsigned char *source)
{
    uint64_t value;
    memcpy(&value, source, sizeof(value));
    return be64toh(value);
}

/// <summary>Allocates zeroed measurement storage or reports an allocation failure.</summary>
static void *allocate(size_t count, size_t size)
{
    void *result = calloc(count, size);
    if (result == NULL)
    {
        perror("Cannot allocate benchmark buffers");
        exit(EXIT_FAILURE);
    }
    return result;
}

/// <summary>Opens a UDP endpoint and requests identical per-socket buffers in every mode.</summary>
/// <remarks>The effective kernel buffer is reported; global buffer sysctls are not changed.</remarks>
static int open_udp(int nonblocking)
{
    int fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC | (nonblocking ? SOCK_NONBLOCK : 0), 0);
    int requested = 1024 * 1024;
    if (fd < 0 || setsockopt(fd, SOL_SOCKET, SO_RCVBUF, &requested, sizeof(requested)) != 0 ||
        setsockopt(fd, SOL_SOCKET, SO_SNDBUF, &requested, sizeof(requested)) != 0)
    {
        perror("Cannot configure UDP socket");
        exit(EXIT_FAILURE);
    }
    return fd;
}

/// <summary>Echoes equal-sized UDP messages using recvmmsg/sendmmsg, without per-packet printing.</summary>
static int server(void)
{
    int fd = open_udp(0);
    struct sockaddr_in local = {.sin_family = AF_INET, .sin_port = htons(LB_SERVICE_PORT)};
    if (bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0)
    {
        perror("Cannot bind echo server");
        close(fd);
        return EXIT_FAILURE;
    }
    unsigned char buffers[BATCH][MAX_PAYLOAD];
    struct sockaddr_in peers[BATCH];
    struct iovec vectors[BATCH];
    struct mmsghdr messages[BATCH];
    uint64_t received = 0;
    uint64_t sent = 0;
    int status = EXIT_SUCCESS;
    puts("READY");
    fflush(stdout);
    struct pollfd input = {.fd = fd, .events = POLLIN};
    while (!stopped)
    {
        int ready = poll(&input, 1, -1);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0 || (input.revents & (POLLERR | POLLNVAL)))
        {
            fprintf(stderr, "Echo socket poll failed (errno=%d, events=%x).\n",
                    errno, (unsigned int)input.revents);
            status = EXIT_FAILURE;
            break;
        }
        memset(messages, 0, sizeof(messages));
        for (unsigned int index = 0; index < BATCH; index++)
        {
            vectors[index] = (struct iovec){.iov_base = buffers[index], .iov_len = MAX_PAYLOAD};
            messages[index].msg_hdr.msg_iov = &vectors[index];
            messages[index].msg_hdr.msg_iovlen = 1;
            messages[index].msg_hdr.msg_name = &peers[index];
            messages[index].msg_hdr.msg_namelen = sizeof(peers[index]);
        }
        int count = recvmmsg(fd, messages, BATCH, MSG_DONTWAIT, NULL);
        if (count < 0 && (errno == EAGAIN || errno == EINTR)) continue;
        if (count < 0)
        {
            perror("Echo recvmmsg failed");
            status = EXIT_FAILURE;
            break;
        }
        received += (unsigned int)count;
        for (int index = 0; index < count; index++)
        {
            if (messages[index].msg_hdr.msg_flags & MSG_TRUNC)
            {
                fprintf(stderr, "Oversized benchmark datagram; refusing truncated echo.\n");
                status = EXIT_FAILURE;
                stopped = 1;
                break;
            }
            vectors[index].iov_len = messages[index].msg_len;
        }
        if (status != EXIT_SUCCESS) break;
        int offset = 0;
        while (offset < count && !stopped)
        {
            int done = sendmmsg(fd, messages + offset, (unsigned int)(count - offset), 0);
            if (done < 0 && errno == EINTR) continue;
            if (done <= 0)
            {
                perror("Echo sendmmsg failed");
                status = EXIT_FAILURE;
                stopped = 1;
                break;
            }
            offset += done;
            sent += (unsigned int)done;
        }
    }
    printf("{\"received\":%" PRIu64 ",\"sent\":%" PRIu64 "}\n", received, sent);
    close(fd);
    return status;
}

/// <summary>Validates one reply's full payload and records unique RTT samples only.</summary>
static void record_reply(const unsigned char *data, size_t length, size_t expected_length,
                          uint64_t nonce, uint64_t started, uint64_t received_ns, unsigned char *seen,
                          uint64_t *histogram, struct client_stats *stats)
{
    if (length != expected_length || get64(data + 8) != nonce)
    {
        stats->invalid++;
        return;
    }
    for (size_t index = 32; index < length; index++)
    {
        if (data[index] != 0x5a)
        {
            stats->invalid++;
            return;
        }
    }
    uint64_t sequence = get64(data + 16);
    uint64_t sent_ns = get64(data + 24);
    // The echoed cookie checks accidental field corruption; it is not authentication.
    if (sequence == 0 || sequence > stats->sent || sent_ns < started || sent_ns > received_ns ||
        get64(data) != (MAGIC ^ sequence ^ sent_ns))
    {
        stats->invalid++;
        return;
    }
    unsigned char bit = (unsigned char)(1U << (sequence % 8));
    if (seen[sequence / 8] & bit)
    {
        stats->duplicates++;
        return;
    }
    seen[sequence / 8] |= bit;
    stats->received++;
    uint64_t elapsed = received_ns - sent_ns;
    stats->rtt_sum_ns += elapsed;
    uint64_t microseconds = elapsed / 1000;
    if (microseconds >= HISTOGRAM_US) stats->rtt_overflow++;
    else histogram[microseconds]++;
}

/// <summary>Creates and primes fixed connected UDP tuples, verifying the VIP return endpoint.</summary>
/// <remarks>Connected sockets reject replies from an untranslated backend address/port.</remarks>
static int *prepare_flows(unsigned int flows, unsigned int base_port, size_t payload,
                           uint64_t nonce, int epoll_fd)
{
    int *fds = allocate(flows, sizeof(*fds));
    struct sockaddr_in vip = {.sin_family = AF_INET, .sin_port = htons(LB_SERVICE_PORT)};
    struct sockaddr_in local = {.sin_family = AF_INET};
    if (inet_pton(AF_INET, "198.18.0.100", &vip.sin_addr) != 1 ||
        inet_pton(AF_INET, "198.18.0.2", &local.sin_addr) != 1)
    {
        fprintf(stderr, "Invalid built-in lab addresses.\n");
        exit(EXIT_FAILURE);
    }
    unsigned char packet[MAX_PAYLOAD];
    unsigned char reply[MAX_PAYLOAD];
    memset(packet, 0x5a, payload);
    put64(packet, MAGIC);
    put64(packet + 8, nonce);
    put64(packet + 16, 0);
    put64(packet + 24, 0);
    for (unsigned int flow = 0; flow < flows; flow++)
    {
        int fd = open_udp(1);
        local.sin_port = htons((uint16_t)(base_port + flow));
        if (bind(fd, (struct sockaddr *)&local, sizeof(local)) != 0 ||
            connect(fd, (struct sockaddr *)&vip, sizeof(vip)) != 0)
        {
            perror("Cannot bind/connect benchmark flow");
            exit(EXIT_FAILURE);
        }
        if (send(fd, packet, payload, 0) != (ssize_t)payload)
        {
            perror("Cannot send flow priming datagram");
            exit(EXIT_FAILURE);
        }
        struct pollfd input = {.fd = fd, .events = POLLIN};
        if (poll(&input, 1, 2000) != 1 ||
            recv(fd, reply, sizeof(reply), 0) != (ssize_t)payload ||
            memcmp(packet, reply, payload) != 0)
        {
            fprintf(stderr, "Flow priming failed on port %u; check backend/NAT/checksums.\n",
                    base_port + flow);
            exit(EXIT_FAILURE);
        }
        struct epoll_event event = {.events = EPOLLIN, .data.fd = fd};
        if (epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event) != 0)
        {
            perror("Cannot register UDP receive socket");
            exit(EXIT_FAILURE);
        }
        fds[flow] = fd;
    }
    return fds;
}

/// <summary>Runs a paced batched client, exporting mergeable microsecond RTT histograms.</summary>
/// <param name="prime_only">Prime all tuples in a deterministic order, then exit without load.</param>
static int client(unsigned int flows, unsigned int base_port, uint64_t rate,
                   unsigned int seconds, size_t payload, int prime_only)
{
    uint64_t nonce;
    if (getrandom(&nonce, sizeof(nonce), 0) != (ssize_t)sizeof(nonce))
    {
        perror("Cannot obtain measurement nonce");
        return EXIT_FAILURE;
    }
    int epoll_fd = epoll_create1(EPOLL_CLOEXEC);
    if (epoll_fd < 0)
    {
        perror("Cannot open receive epoll");
        return EXIT_FAILURE;
    }
    int *fds = prepare_flows(flows, base_port, payload, nonce, epoll_fd);
    if (prime_only)
    {
        printf("{\"primed\":%u}\n", flows);
        for (unsigned int flow = 0; flow < flows; flow++) close(fds[flow]);
        free(fds);
        close(epoll_fd);
        return EXIT_SUCCESS;
    }
    unsigned char *seen = allocate((size_t)(rate * seconds / 8 + 1), 1);
    uint64_t *histogram = allocate(HISTOGRAM_US, sizeof(*histogram));
    unsigned char *tx = allocate(BATCH, payload);
    unsigned char *rx = allocate(BATCH, payload);
    memset(tx, 0x5a, BATCH * payload);
    struct iovec tx_vectors[BATCH];
    struct iovec rx_vectors[BATCH];
    struct mmsghdr tx_messages[BATCH] = {0};
    struct mmsghdr rx_messages[BATCH] = {0};
    for (unsigned int index = 0; index < BATCH; index++)
    {
        tx_vectors[index] = (struct iovec){.iov_base = tx + index * payload, .iov_len = payload};
        rx_vectors[index] = (struct iovec){.iov_base = rx + index * payload, .iov_len = payload};
        tx_messages[index].msg_hdr.msg_iov = &tx_vectors[index];
        tx_messages[index].msg_hdr.msg_iovlen = 1;
        rx_messages[index].msg_hdr.msg_iov = &rx_vectors[index];
        rx_messages[index].msg_hdr.msg_iovlen = 1;
    }
    puts("READY");
    fflush(stdout);
    char line[64];
    if (fgets(line, sizeof(line), stdin) == NULL)
    {
        fprintf(stderr, "Expected absolute monotonic start timestamp on stdin.\n");
        exit(EXIT_FAILURE);
    }
    line[strcspn(line, "\r\n")] = '\0';
    uint64_t started = number(line, UINT64_MAX);
    uint64_t current = now_ns();
    if (started <= current || started - current > 5 * SECOND)
    {
        fprintf(stderr, "Invalid/late synchronized start; discard this trial.\n");
        exit(EXIT_FAILURE);
    }
    struct timespec start_time =
    {
        .tv_sec = (time_t)(started / SECOND),
        .tv_nsec = (long)(started % SECOND)
    };
    int sleep_error;
    while ((sleep_error = clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &start_time, NULL)) == EINTR &&
           !stopped)
    {
    }
    if (sleep_error != 0)
    {
        fprintf(stderr, "Cannot synchronize generator: %s.\n", strerror(sleep_error));
        exit(EXIT_FAILURE);
    }
    uint64_t duration = (uint64_t)seconds * SECOND;
    uint64_t end = started + duration;
    uint64_t pacing_slots = 0;
    unsigned int next_flow = 0;
    struct client_stats stats = {0};
    int status = EXIT_SUCCESS;
    struct epoll_event events[16];
    while (!stopped)
    {
        current = now_ns();
        if (current >= end && (stats.received == stats.sent || current >= end + SECOND / 5))
        {
            break;
        }
        if (current < end)
        {
            uint64_t elapsed = current - started;
            uint64_t allowed = (elapsed / SECOND) * rate + (elapsed % SECOND) * rate / SECOND;
            // Bound catch-up bursts after descheduling instead of pretending an
            // overloaded sender maintained its requested smooth offered rate.
            if (allowed > pacing_slots + 4 * BATCH)
            {
                stats.missed_schedule += allowed - pacing_slots - 4 * BATCH;
                pacing_slots = allowed - 4 * BATCH;
            }
            if (allowed >= pacing_slots + BATCH)
            {
                for (unsigned int index = 0; index < BATCH; index++)
                {
                    unsigned char *packet = tx + index * payload;
                    put64(packet, MAGIC ^ (stats.sent + index + 1) ^ current);
                    put64(packet + 8, nonce);
                    put64(packet + 16, stats.sent + index + 1);
                    put64(packet + 24, current);
                }
                int sent = sendmmsg(fds[next_flow], tx_messages, BATCH, MSG_DONTWAIT);
                pacing_slots += BATCH;
                next_flow = (next_flow + 1) % flows;
                if (sent < 0 && (errno == EAGAIN || errno == ENOBUFS))
                {
                    sent = 0;
                }
                else if (sent < 0)
                {
                    perror("Generator sendmmsg failed");
                    status = EXIT_FAILURE;
                    break;
                }
                stats.tx_drops += BATCH - (unsigned int)sent;
                stats.sent += (unsigned int)sent;
            }
        }
        current = now_ns();
        uint64_t wake = end + SECOND / 5;
        if (current < end)
        {
            uint64_t next_batch = pacing_slots + BATCH;
            uint64_t offset = next_batch / rate * SECOND + (next_batch % rate) * SECOND / rate;
            wake = started + offset;
            if (wake > end) wake = end;
        }
        uint64_t wait_ns = wake > current ? wake - current : 0;
        struct timespec timeout = {.tv_sec = (time_t)(wait_ns / SECOND),
                                   .tv_nsec = (long)(wait_ns % SECOND)};
        int ready = epoll_pwait2(epoll_fd, events, 16, &timeout, NULL);
        if (ready < 0 && errno == EINTR) continue;
        if (ready < 0)
        {
            perror("Generator epoll_pwait2 failed");
            status = EXIT_FAILURE;
            break;
        }
        for (int event = 0; event < ready; event++)
        {
            for (unsigned int index = 0; index < BATCH; index++)
            {
                rx_messages[index].msg_len = 0;
                rx_messages[index].msg_hdr.msg_flags = 0;
            }
            int count = recvmmsg(events[event].data.fd, rx_messages, BATCH, MSG_DONTWAIT, NULL);
            if (count < 0 && (errno == EAGAIN || errno == EINTR)) continue;
            if (count < 0)
            {
                perror("Generator recvmmsg failed");
                status = EXIT_FAILURE;
                stopped = 1;
                break;
            }
            uint64_t received_ns = now_ns();
            for (int index = 0; index < count; index++)
            {
                if (rx_messages[index].msg_hdr.msg_flags & MSG_TRUNC) stats.invalid++;
                else record_reply(rx + (size_t)index * payload, rx_messages[index].msg_len,
                                    payload, nonce, started, received_ns, seen, histogram, &stats);
            }
        }
    }
    if (stopped) status = EXIT_FAILURE;
    int receive_buffer = 0;
    socklen_t buffer_size = sizeof(receive_buffer);
    if (getsockopt(fds[0], SOL_SOCKET, SO_RCVBUF, &receive_buffer, &buffer_size) != 0)
    {
        perror("Cannot read effective UDP buffer");
        status = EXIT_FAILURE;
    }
    printf("{\"sent\":%" PRIu64 ",\"received\":%" PRIu64
           ",\"duplicates\":%" PRIu64 ",\"invalid\":%" PRIu64
           ",\"tx_drops\":%" PRIu64 ",\"missed_schedule\":%" PRIu64
           ",\"rtt_sum_ns\":%" PRIu64 ",\"rtt_overflow\":%" PRIu64
           ",\"send_duration_ns\":%" PRIu64 ",\"elapsed_ns\":%" PRIu64
           ",\"rcvbuf_bytes\":%d,\"histogram_us\":{",
           stats.sent, stats.received, stats.duplicates, stats.invalid,
           stats.tx_drops, stats.missed_schedule, stats.rtt_sum_ns,
           stats.rtt_overflow, duration, now_ns() - started, receive_buffer);
    int comma = 0;
    for (unsigned int bucket = 0; bucket < HISTOGRAM_US; bucket++)
    {
        if (histogram[bucket] != 0)
        {
            printf("%s\"%u\":%" PRIu64, comma ? "," : "", bucket, histogram[bucket]);
            comma = 1;
        }
    }
    puts("}}");
    if (ferror(stdout) || fflush(stdout) != 0) status = EXIT_FAILURE;
    for (unsigned int flow = 0; flow < flows; flow++) close(fds[flow]);
    close(epoll_fd);
    free(rx);
    free(tx);
    free(histogram);
    free(seen);
    free(fds);
    return status;
}

/// <summary>Runs an echo server, deterministic priming, or a synchronized measurement worker.</summary>
int main(int argc, char **argv)
{
    struct sigaction action = {.sa_handler = request_stop};
    if (sigemptyset(&action.sa_mask) != 0 || sigaction(SIGTERM, &action, NULL) != 0 ||
        sigaction(SIGINT, &action, NULL) != 0)
    {
        perror("Cannot install benchmark signal handlers");
        return EXIT_FAILURE;
    }
    if (argc == 2 && strcmp(argv[1], "server") == 0) return server();
    int prime = argc == 5 && strcmp(argv[1], "prime") == 0;
    if (!prime && !(argc == 7 && strcmp(argv[1], "client") == 0))
    {
        fprintf(stderr, "Usage: %s server | prime FLOWS BASE_PORT BYTES | "
                "client FLOWS BASE_PORT PPS SECONDS BYTES\n", argv[0]);
        return EXIT_FAILURE;
    }
    unsigned int flows = (unsigned int)number(argv[2], MAX_FLOWS);
    unsigned int base = (unsigned int)number(argv[3], 65535);
    size_t payload = (size_t)number(argv[prime ? 4 : 6], MAX_PAYLOAD);
    if (base < 1024 || base + flows > 65536 || payload < 32)
    {
        fprintf(stderr, "Invalid flow source-port range or payload size (32..1200).\n");
        return EXIT_FAILURE;
    }
    return client(flows, base, prime ? 1 : number(argv[4], 5000000),
                    prime ? 1 : (unsigned int)number(argv[5], 300), payload, prime);
}
