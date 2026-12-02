# Project 3: Syscall latency histogram

## Goal

Measure elapsed time between `openat` syscall entry and exit, and display a
system-wide, cumulative latency histogram once per second. Separate successful
calls from negative syscall returns, and report incomplete tracking explicitly.

Project 2 counted attempts. This project correlates two events belonging to
the same thread and measures how long the operation took.

## Data flow

```text
syscalls:sys_enter_openat
          |
          v
  read monotonic timestamp
          |
          v
  shared start_times hash
  key: packed TGID/TID
  value: start nanoseconds
          |
          | thread can block and migrate to another CPU
          v
syscalls:sys_exit_openat
          |
          v
  look up start time, subtract, delete entry
          |
          v
  choose power-of-two microsecond bucket
          |
          v
  per-CPU histogram array
  value: {succeeded, failed}
          |
          v
  userspace sums CPUs and prints buckets

sched:sched_process_exit --> delete any abandoned thread entry
tracking failures       --> separate per-CPU diagnostics array
```

## What is new?

### Entry/exit correlation and CPU migration

`bpf_get_current_pid_tgid()` packs the process ID (TGID) into the upper 32 bits
and thread ID (TID) into the lower 32 bits. Use the complete value as the key.
Two threads in one process can be inside `openat` simultaneously, so a TGID-only
key would overwrite one thread's timestamp with another's.

`start_times` is an ordinary shared hash, not a per-CPU hash: a thread can enter
on CPU 0 and return on CPU 1. Its exit must find the same timestamp.

At entry, `bpf_map_update_elem` copies the timestamp into the map. At exit,
`bpf_map_lookup_elem` returns a live kernel pointer. Copy the timestamp before
`bpf_map_delete_elem` removes the entry; never use that pointer after deletion.
Deleting completed entries prevents memory consumption from growing with the
total number of calls.

The hash holds up to 8,192 in-flight calls. An additional scheduler tracepoint
removes any remaining entry when a thread exits. `BPF_ANY` on a new syscall
entry replaces stale state rather than permanently rejecting that thread.

### Elapsed time, not CPU time

`bpf_ktime_get_ns()` supplies monotonic nanoseconds, excluding system suspend.
The difference includes execution, waiting for I/O or locks, and time spent
descheduled. It is not a measurement of storage-device latency alone.

The measurement boundaries are the two BPF timestamp reads, so tracing itself
also adds overhead. No filenames, file contents, or arguments are collected.

### Logarithmic histogram

Nanoseconds are divided by 1,000 to obtain integer microseconds. The bucket
index is the base-two logarithm, rounded down, except that zero also uses
bucket zero:

| Bucket | Actual elapsed time in microseconds |
|---|---|
| 0 | `[0, 2)` |
| 1 | `[2, 4)` |
| 2 | `[4, 8)` |
| 3 | `[8, 16)` |
| 4 | `[16, 32)` |
| ... | ... |
| 31 | `[2147483648, infinity)` |

For example, 900 ns uses bucket 0; 7,000 ns uses bucket 2; 8,000 ns uses bucket 3.
The last bucket saturates rather than overflowing the array.

Each bucket has a successful-return count and a negative-return count.
For `openat`, nonnegative results are file descriptors, including descriptor
zero. Negative results indicate errors or kernel-internal restart conditions;
these observations are not necessarily one-to-one with user-visible errors.

### Kernel types and CO-RE

The build now generates `build/vmlinux.h` from `/sys/kernel/btf/vmlinux`.
BTF describes kernel types; the generated header supplies the syscall-exit
context type. Its preserve-access-index annotations let Clang emit CO-RE
relocations for `ctx->ret`. At load time, libbpf resolves that field's offset
using the running kernel's BTF, rather than relying on a handwritten layout.

This requires kernel BTF support and the relevant types. CO-RE does not
guarantee that a tracepoint or its semantics exist on every kernel.

### Tracking diagnostics

| Counter | Meaning |
|---|---|
| Entry failures | Could not store a start timestamp, for example because the hash was full |
| Unmatched exits | Saw an exit without a stored entry; also possible when attaching during an active syscall |
| Abandoned entries | Thread-exit cleanup removed an unfinished observation |
| Cleanup failures | Unexpected failure deleting a timestamp |

These are not mutually exclusive lost-call counts: one failed insertion can
also lead to an unmatched exit. Active calls are not histogrammed until they
return. Unexpected array-lookup failures emit diagnostic trace messages.

## Files and reading order

| File | Responsibility |
|---|---|
| `syscall_latency.h` | Shared capacities, histogram values, and diagnostic values |
| `syscall_latency.bpf.c` | Maps, entry/exit correlation, bucket calculation, thread cleanup |
| `syscall_latency.c` | Loader, per-CPU aggregation, display, shutdown |
| `Makefile` | Generates kernel types, compiles BPF, generates skeleton, links userspace |

Read the shared header, then BPF `record_openat_entry()`,
`record_openat_exit()`, `latency_bucket()`, and `cleanup_thread()`.
Finally read userspace `print_snapshot()` and `main()`. All handwritten
functions have XML-style documentation.

## Build and run

Use an isolated Linux VM, not a shared production kernel. As with Project 2,
you need GNU Make, a C compiler, Clang with a BPF backend, libbpf development
files, `pkg-config`, Linux UAPI headers, and `bpftool`. This project additionally
requires readable kernel BTF and three available tracepoints.

From this project directory on Linux, inspect prerequisites:

```bash
clang --version
bpftool version
pkg-config --modversion libbpf
test -r /sys/kernel/btf/vmlinux && echo "Kernel BTF is readable"
sudo cat /sys/kernel/tracing/events/syscalls/sys_enter_openat/format
sudo cat /sys/kernel/tracing/events/syscalls/sys_exit_openat/format
sudo cat /sys/kernel/tracing/events/sched/sched_process_exit/format
```

On systems exposing tracefs under debugfs, the event paths may instead begin
with `/sys/kernel/debug/tracing/events/`.

Build and run:

```bash
make
sudo ./build/syscall_latency
```

Normal output comes from map reads; no trace-pipe reader is required. Empty
buckets are omitted. Each line's range includes its lower bound and excludes
its upper bound. Counts accumulate since attachment, not since the last print.

### Exercise successes and failures

In another terminal in the same VM:

```bash
python3 - <<'PY'
import errno
import os
import tempfile

# A private temporary directory gives us a controlled nonexistent path.
with tempfile.TemporaryDirectory(prefix="p3-latency-") as directory:
    missing = os.path.join(directory, "missing")
    for _ in range(1000):
        fd = os.open("/etc/hostname", os.O_RDONLY)
        os.close(fd)
        try:
            os.open(missing, os.O_RDONLY)
        except FileNotFoundError as error:
            if error.errno != errno.ENOENT:
                raise

print("Completed 1,000 successful and 1,000 deliberately failing opens.")
PY
```

The successful and negative totals should both increase. They need not
increase by exactly 1,000: Python startup and other system processes also
issue calls, and a high-level open API could use another underlying syscall.
On the intended Ubuntu/glibc environment these opens normally use `openat`.

For a visibly slow call, use a FIFO. Opening its read end blocks until a writer
arrives; this demonstrates elapsed time without manipulating disk caches:

```bash
(
    set -eu
    directory=$(mktemp -d)
    trap 'rm -f -- "$directory/pipe"; rmdir -- "$directory"' EXIT
    mkfifo "$directory/pipe"
    (sleep 2; printf 'ready\n' > "$directory/pipe") &
    writer=$!
    cat "$directory/pipe"
    wait "$writer"
)
```

On an otherwise responsive VM, expect a successful call near two seconds,
usually in `[1048576, 2097152)` microseconds. Scheduling delays can put it in a
higher bucket. This is a blocking-open demonstration, not a latency benchmark.

Wait for the next snapshot, then stop the loader with Ctrl+C. All three
attachments and the unpinned maps are released. Restarting resets the data.

```bash
make clean
```

## Deliberate limits

- Only `openat` is measured, not `openat2`, every syscall, or library-call time.
- Histograms are system-wide, not per-process, and do not identify filenames.
- Bucket width trades precision for bounded memory; no exact percentiles are
  calculated.
- Per-CPU and per-bucket reads are not atomic. Attachment of the three programs
  is also not atomic, so boundary observations can be incomplete.
- A call that has not returned is absent from the completion histogram.
- This is an observer, not enforcement or a complete audit trail.

The BPF source is dual MIT/GPL-2.0-only because diagnostic paths use a
GPL-restricted printing helper. Userspace retains the repository's MIT license.

## Completion checkpoint

Be able to explain why correlation uses a thread key and a shared map, when an
entry is deleted, what a negative return means, how nanoseconds become buckets,
why blocked calls appear slow without consuming CPU, how BTF/CO-RE resolves the
return-value field, and why tracking diagnostics must accompany the histogram.
