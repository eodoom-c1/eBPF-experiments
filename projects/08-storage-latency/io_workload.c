// SPDX-License-Identifier: MIT
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define BLOCK_BYTES 4096
#define FILE_BYTES (8 * 1024 * 1024)

static volatile sig_atomic_t stop_requested;

/// <summary>Requests a normal exit without performing I/O inside a signal handler.</summary>
/// <param name="signal_number">SIGINT or SIGTERM received by the workload.</param>
static void request_stop(int signal_number)
{
    (void)signal_number;
    stop_requested = 1;
}

/// <summary>Performs exactly one aligned read/write, treating short transfers as errors.</summary>
/// <param name="fd">Private lab file descriptor.</param>
/// <param name="buffer">4096-byte aligned transfer buffer.</param>
/// <param name="offset">4096-byte aligned file offset.</param>
/// <param name="writing">Nonzero for pwrite; zero for pread.</param>
/// <returns>Zero on success, one on an interrupted stop request, or -1 after an error.</returns>
static int transfer_block(int fd, void *buffer, off_t offset, int writing)
{
    ssize_t transferred;
    do
    {
        transferred = writing ? pwrite(fd, buffer, BLOCK_BYTES, offset)
                              : pread(fd, buffer, BLOCK_BYTES, offset);
    } while (transferred < 0 && errno == EINTR && !stop_requested);
    if (transferred < 0 && errno == EINTR && stop_requested)
    {
        return 1;
    }
    if (transferred < 0)
    {
        perror(writing ? "Lab pwrite failed" : "Lab pread failed");
        return -1;
    }
    if (transferred != BLOCK_BYTES)
    {
        fprintf(stderr, "Unexpected short lab %s: %zd/%d bytes.\n",
                writing ? "write" : "read", transferred, BLOCK_BYTES);
        return -1;
    }
    return 0;
}

/// <summary>Exercises buffered/direct I/O on a newly created, bounded private regular file.</summary>
/// <param name="argc">Argument count.</param>
/// <param name="argv">Program name, new file path, and buffered/direct mode.</param>
/// <returns>EXIT_SUCCESS on a requested stop or EXIT_FAILURE on a reported error.</returns>
int main(int argc, char **argv)
{
    if (argc != 3 || (strcmp(argv[2], "buffered") != 0 && strcmp(argv[2], "direct") != 0))
    {
        fprintf(stderr, "Usage: %s NEW_FILE buffered|direct\n", argv[0]);
        return EXIT_FAILURE;
    }
    struct sigaction action = {.sa_handler = request_stop};
    if (sigemptyset(&action.sa_mask) != 0 ||
        sigaction(SIGINT, &action, NULL) != 0 || sigaction(SIGTERM, &action, NULL) != 0)
    {
        perror("Failed to set workload signal handlers");
        return EXIT_FAILURE;
    }
    int direct = strcmp(argv[2], "direct") == 0;
    int fd = open(argv[1], O_RDWR | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC |
                   (direct ? O_DIRECT : 0), 0600);
    if (fd < 0)
    {
        perror("Cannot create new lab file (existing files are never overwritten)");
        return EXIT_FAILURE;
    }
    int status = EXIT_FAILURE;
    void *allocation = NULL;
    int error = posix_fallocate(fd, 0, FILE_BYTES);
    if (error != 0)
    {
        fprintf(stderr, "Cannot preallocate private lab file: %s.\n", strerror(error));
        goto cleanup;
    }
    error = posix_memalign(&allocation, BLOCK_BYTES, 2 * BLOCK_BYTES);
    if (error != 0)
    {
        fprintf(stderr, "Cannot allocate aligned lab buffers: %s.\n", strerror(error));
        goto cleanup;
    }
    unsigned char *write_buffer = allocation;
    unsigned char *read_buffer = write_buffer + BLOCK_BYTES;
    memset(write_buffer, 0xa5, BLOCK_BYTES);
    // Complete setup before attachment, so allocation work does not dominate
    // the initial comparison. This sync is on THIS file, not a system sync.
    if (fsync(fd) != 0)
    {
        perror("Cannot sync lab setup");
        goto cleanup;
    }
    printf("PID %ld; %s; 8 MiB private file: %s\n"
           "Attach the collector now, then press Enter here. Ctrl+C stops.\n",
           (long)getpid(), direct ? "O_DIRECT" : "buffered", argv[1]);
    fflush(stdout);
    int input = getchar();
    if (input == EOF)
    {
        if (stop_requested)
        {
            status = EXIT_SUCCESS;
        }
        else
        {
            fprintf(stderr, "Expected Enter on workload terminal, not EOF.\n");
        }
        goto cleanup;
    }
    uint64_t pairs = 0;
    status = EXIT_SUCCESS;
    while (!stop_requested)
    {
        off_t offset = (off_t)(pairs % (FILE_BYTES / BLOCK_BYTES)) * BLOCK_BYTES;
        int transferred = transfer_block(fd, write_buffer, offset, 1);
        if (transferred == 0)
        {
            transferred = transfer_block(fd, read_buffer, offset, 0);
        }
        if (transferred != 0)
        {
            if (transferred < 0) status = EXIT_FAILURE;
            break;
        }
        if (memcmp(write_buffer, read_buffer, BLOCK_BYTES) != 0)
        {
            fprintf(stderr, "Lab readback verification failed at offset %jd.\n", (intmax_t)offset);
            status = EXIT_FAILURE;
            break;
        }
        pairs++;
        if (pairs % 64 == 0)
        {
            // Exercise both syscall views. O_DIRECT alone is not a durability guarantee.
            int synced = pairs % 128 == 0 ? fsync(fd) : fdatasync(fd);
            if (synced != 0)
            {
                perror("Lab file sync failed");
                status = EXIT_FAILURE;
                break;
            }
        }
        if (pairs % 256 == 0)
        {
            printf("Verified read/write pairs: %" PRIu64 "\n", pairs);
            fflush(stdout);
        }
        struct timespec remaining = {.tv_nsec = 2000000};
        while (nanosleep(&remaining, &remaining) != 0)
        {
            if (errno != EINTR)
            {
                perror("Lab pacing sleep failed");
                status = EXIT_FAILURE;
                stop_requested = 1;
                break;
            }
            if (stop_requested)
            {
                break;
            }
        }
    }
    if (status == EXIT_SUCCESS && fsync(fd) != 0)
    {
        perror("Final lab file sync failed");
        status = EXIT_FAILURE;
    }
    printf("Completed %" PRIu64 " verified pairs; file retained for explicit cleanup.\n", pairs);

cleanup:
    free(allocation);
    if (close(fd) != 0)
    {
        perror("Failed to close private lab file");
        status = EXIT_FAILURE;
    }
    return status;
}
