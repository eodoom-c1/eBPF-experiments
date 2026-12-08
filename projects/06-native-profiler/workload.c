// SPDX-License-Identifier: MIT
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop_requested;
static volatile uint64_t result_sink;

/// <summary>Requests a normal exit from the example's work loop.</summary>
/// <param name="signal_number">SIGINT or SIGTERM delivered to the example.</param>
static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

/// <summary>Performs observable CPU work in a deliberately visible native frame.</summary>
/// <param name="value">Changing input preventing constant folding.</param>
/// <returns>The mixed value for the next iteration.</returns>
__attribute__((noinline)) static uint64_t mix_values(uint64_t value)
{
    for (unsigned int index = 0; index < 3000000; index++)
    {
        value ^= value << 13;
        value ^= value >> 7;
        value ^= value << 17;
    }
    return value;
}

/// <summary>Provides a second visible frame around the CPU-heavy leaf.</summary>
/// <param name="value">Input passed into the mixing function.</param>
/// <returns>The resulting mixed value.</returns>
__attribute__((noinline)) static uint64_t compute_batch(uint64_t value)
{
    return mix_values(value);
}

/// <summary>Alternates CPU work and sleeping until the user stops the example.</summary>
/// <returns>EXIT_SUCCESS after reporting progress, or EXIT_FAILURE on an error.</returns>
int main(void)
{
    struct sigaction action = {0};
    action.sa_handler = request_stop;
    if (sigemptyset(&action.sa_mask) != 0 ||
        sigaction(SIGINT, &action, NULL) != 0 ||
        sigaction(SIGTERM, &action, NULL) != 0)
    {
        perror("Failed to install workload signal handlers");
        return EXIT_FAILURE;
    }

    printf("Workload PID: %ld. Alternating compute and 20 ms sleeps; Ctrl+C stops.\n",
           (long)getpid());
    fflush(stdout);
    uint64_t value = 123456789;
    uint64_t batches = 0;
    while (!stop_requested)
    {
        value = compute_batch(value);
        result_sink = value;
        batches++;
        struct timespec remaining = {.tv_nsec = 20000000};
        while (nanosleep(&remaining, &remaining) != 0)
        {
            if (errno != EINTR)
            {
                perror("Workload sleep failed");
                return EXIT_FAILURE;
            }
            if (stop_requested)
            {
                break;
            }
        }
    }

    printf("Completed batches: %" PRIu64 "; result: %" PRIu64 "\n",
           batches, (uint64_t)result_sink);
    return EXIT_SUCCESS;
}
