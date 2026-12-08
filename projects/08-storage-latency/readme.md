# Project 8: storage-latency attribution

Skip Project 7 for now. This tool connects two observations that are easy to
confuse:

1. **Application-visible syscall time:** `pread64`, `pwrite64`, `fsync`, and
   `fdatasync` in one process, including all its threads and file descriptors.
2. **Block-layer time:** request queue wait and the last issue-to-completion
   segment on one whole-disk request queue, including other processes' traffic.

The interesting part is not subtracting two timestamps. It is understanding
what can actually be attributed across the filesystem, cache, workers, and
block layer.

## What this version does

```text
target syscall entry
    active_calls[TGID:TID] = { timestamp, operation, syscall-entry cgroup ID }
target syscall exit
    elapsed -> per-CPU syscall histogram
    delete active call

block_rq_insert(request)
    requests[request pointer] = insertion time
    if current thread has a target active call: save its context
block_rq_issue(request)
    save issue time and current request bytes
    if no insertion was observed: capture context here, leave queue time unknown
block_rq_complete(request)
    partial? keep state
    final? record last issue->completion, and insertion->issue when known
           group context-matched completions by saved cgroup ID
           delete request state

block_rq_requeue -> discard old dispatch segment; a later insert/issue starts fresh
block_rq_merge   -> delete the merged-away request's state before it is freed
thread exit     -> clean up its active syscall
```

Ordinary syscall tracepoints supply the application layer. Typed BTF block
tracepoints (`tp_btf/...`) supply the live `struct request *` needed for
correlation. `BPF_PROG` unpacks their argument slots into typed parameters.
CO-RE reads resolve request/queue/disk fields against the running kernel.
Kernel request addresses stay internal correlation keys; they are not printed.

All histories are cumulative, bounded maps. No per-event ring buffer, kernel
modification, cache flushing, device configuration, or data-file interception
is involved.

## Requirements and build

Start with a modern Ubuntu VM using Linux 6.8 or newer and libbpf 1.3 or newer.
Required kernel facilities include BTF, BPF tracing, cgroups, syscall
tracepoints, and typed BTF versions of:

```text
block_rq_insert
block_rq_issue
block_rq_complete
block_rq_requeue
block_rq_merge
```

The initial exercise assumes a regular file on a **local ext4/XFS filesystem
on a single disk or partition**, with sysfs mounted. It does not automatically
walk LVM/device-mapper/RAID stacks or support tmpfs, overlayfs, network storage,
or per-container PID namespaces. Run in the VM's initial PID namespace.

Use the dependencies from earlier projects. If any are missing:

```bash
sudo apt update
sudo apt install build-essential clang bpftool libbpf-dev libelf-dev zlib1g-dev pkg-config
```

Build as your ordinary user:

```bash
cd /home/ericodoom/eBPF-experiments/projects/08-storage-latency
make
```

Generated BPF objects, BTF headers, skeletons, and binaries live in ignored
`build/`. Do not run `sudo make`.

## Buffered-I/O exercise

The workload creates an **exclusive new 8 MiB file**, writes and reads back
4096-byte blocks, and verifies each read. Every 64 pairs it alternates
`fdatasync` and `fsync`. A short sleep limits the request rate. Setup/preallocation
finishes before the workload asks you to attach.

It refuses existing files, symlinks, and existing device nodes. It never writes
to a raw disk. Run it as your normal user on a filesystem with spare space.

**Terminal 1:**

```bash
cd /home/ericodoom/eBPF-experiments/projects/08-storage-latency
mkdir -p -m 700 profiles
bash -c 'printf "%s\n" "$$" > profiles/workload.pid; exec ./build/io_workload profiles/io-lab.bin buffered'
```

Wait for `Attach the collector now, then press Enter here.` Leave this terminal
waiting while you start the collector.

**Terminal 2:**

```bash
cd /home/ericodoom/eBPF-experiments/projects/08-storage-latency
sudo ./build/storage_latency "$(cat profiles/workload.pid)" profiles/io-lab.bin
```

The collector prints the filesystem device and its whole-disk queue. A
partition such as `8:1` is deliberately normalized to its parent disk, such as
`8:0`: `rq->q->disk` describes that whole disk.

**Return to Terminal 1 and press Enter.** Observe several five-second snapshots.
Ctrl+C in Terminal 1 stops the workload and syncs its file; the collector stops
when the process exits. Alternatively, Ctrl+C in Terminal 2 detaches collection
without stopping the workload.

Expected qualitative behavior:

- `pwrite64` often returns after dirtying page-cache pages rather than after
  their storage writes finish.
- The immediately following `pread64` normally reads the same cached data and
  may cause **no block read** at all.
- Sync calls can wait for data/metadata completion, but some associated work
  occurs in workers, outside the target thread's syscall context.
- Device requests with no observed target context appear as `unattributed`;
  this includes unrelated system traffic as well as deferred target work.

These are tendencies, not assertions about exact counts or latency ratios.

## Direct-I/O comparison

After both programs from the first exercise have stopped, remove only the
named file created by that exercise:

```bash
cd /home/ericodoom/eBPF-experiments/projects/08-storage-latency
rm -- profiles/io-lab.bin
bash -c 'printf "%s\n" "$$" > profiles/workload.pid; exec ./build/io_workload profiles/io-lab.bin direct'
```

In Terminal 2, start a new collector for the new PID, then press Enter in
Terminal 1:

```bash
sudo ./build/storage_latency "$(cat profiles/workload.pid)" profiles/io-lab.bin
```

Direct mode requests `O_DIRECT` with aligned 4096-byte buffers, sizes, and
offsets. The filesystem/device must support that alignment. Reported
open/transfer errors are surfaced; the workload never retries without `O_DIRECT`.

Expect more block I/O close to the synchronous read/write paths. Do not expect
one syscall to equal one block request: splitting, merging, metadata, flushes,
and different queue paths still exist. `O_DIRECT` bypasses the normal file data
page cache where supported; it does not bypass the filesystem, guest kernel,
hypervisor, or device cache, and does not by itself guarantee durable writes.

## Reading the output

Each snapshot contains:

| Section | Population |
|---|---|
| Target syscalls | Completed selected calls in this PID, across **all FDs**, not just the lab file |
| Device dispatch segments | Last issue-to-final-completion intervals on the selected whole-disk queue |
| Queue rows | Insertion-to-issue times for those completed segments with an observed insertion |
| Cgroup contexts | The context-matched device segment subset, grouped by saved syscall-entry cgroup ID and operation |

`COUNT` is observations, `ERRORS` is observations reporting a negative syscall
return or nonzero block status, `MEAN_US` is mean elapsed microseconds, and
`BYTES` is successful syscall-return bytes or request bytes at the last issue.
Syncs/flushes can legitimately have zero data bytes. Queue-row errors label the
eventual segment result, not a separate failure of the queue.

`P50<US` and `P95<US` are **exclusive histogram bucket upper bounds**, not exact
quantiles. For example, `P95<US = 128` places the nearest-rank p95 in `[64,128)`
microseconds. The first bin is `[0,2)` us. `inf` denotes the saturated last bin,
starting at `2^31` us. Empty rows are omitted.

The file argument selects the device only. This is **not per-file tracing**.
The device view includes other files, processes, and partitions on that queue.
Do not sum queue-row and issue-row counts/bytes as different I/O; they describe
different phases of overlapping observations.

## Attribution is a context match, not proof of ownership

A request receives an operation/cgroup label when its first observed insert,
or issue without an insert, occurs while the current target thread has one of
the four syscalls active. That label is saved through completion; completion
context is often an interrupt and must not be used as the submitter's identity.

This is deliberately a **hint with explicit boundaries**, not a complete
filesystem-to-bio ownership graph:

- A merged request can contain data from several submitters. A surviving
  request keeps its observed context label, not a list of all contributing bios.
- Deferred writeback and filesystem journal work often run in workers and
  remain unattributed.
- Interrupt context can retain an interrupted task's identity, so a coincident
  active syscall does not establish causality for every request.
- The cgroup label is the syscall-entry context, not necessarily every bio's
  blkcg owner. A zero/unknown context is not assigned to a guessed process.
- Async `io_uring`/AIO, `read`/`write`, vectored I/O, mmap faults, and other calls
  are not included in the syscall layer. Their device traffic can still appear
  as unattributed.

Inspect the running example's cgroup path with:

```bash
PID=$(cat profiles/workload.pid)
cat "/proc/$PID/cgroup"
```

IDs in the output are kernel cgroup IDs, not portable container names.
This first version does not resolve container labels.

## Timing and lifecycle details

Issue-to-completion includes driver, guest/device queueing, virtualization,
completion handling, and other software effects. It is **not a measurement of
physical-media service time**. Queue time starts at the observed
`block_rq_insert`, not when the application first attempted I/O; it excludes
earlier filesystem, allocation, plugging, and other waits.

Direct dispatch can omit `block_rq_insert`. Such segments have issue-to-done
measurements but **no queue sample**; unknown queue time is not reported as zero.
Partial completions retain the timestamp until the final event. The completion
tracepoint runs before `blk_update_request` reduces `rq->__data_len`; the code
uses the remaining bytes and bio presence to identify the final event.

A requeue discards the old segment and its context. A later insertion/issue
starts a fresh one. Consequently, the histogram does not include total request
lifetime across retries/requeues, and its byte/error values describe the
retained last segment. Merge-victim state is removed before pointer reuse.
Observed replacement or abandoned state is diagnosed rather than silently
assumed to be an uninterrupted interval.

The collector detaches before the final snapshot. Still-active syscall/request
states are counted and excluded rather than given synthetic completion times.
Attachment/detachment across hooks is sequential. Already-in-flight I/O at
startup can cause unmatched completions. PID filtering is numeric; the pidfd
stops capture when the original process exits, but this is not a security or
PID-reuse-isolation mechanism.

## Maps and diagnostics

| Map | Type and bound |
|---|---|
| `active_calls` | Shared hash, 4,096 thread contexts |
| `requests` | Shared hash, 16,384 request states |
| `syscall_histogram` | Per-CPU array, four operations x 32 buckets |
| `block_histogram` | Per-CPU array, five contexts x two phases x 32 buckets |
| `cgroup_totals` | Per-CPU hash, 256 cgroup/operation keys |
| `diagnostics` | Per-CPU array, one counter per diagnostic kind |

Shared correlations allow CPU migration. Atomic updates protect interrupted
same-CPU counter updates. Userspace sums slots for **possible**, not only
online, CPUs. Live snapshots read different slots/fields at different times,
so they are approximate rather than atomic accounting transactions.

`missing_inserts`, `partial_completions`, `merged_away`, and `requeues` describe
observed lifecycle/coverage, not automatically tool errors. Unmatched events can
also occur at startup or after map failures. `replaced_states` indicates an
unfinished context or request segment was replaced.

Map, histogram, cgroup, cleanup, metadata-read, and clock failures identify
detected omissions. Bounded maps can fill under load; capacity failures do not
silently grow memory or fall back to another attribution scheme. The tool
cannot detect every lost/suppressed event.

## Validation and cleanup

The buffered/direct exercises above are the initial integration checks:
verify readback succeeds, both views collect sensible samples, queue absence
is not reported as zero, diagnostics are understandable, and Ctrl+C/target
exit detaches and produces final unfinished-state counts.

There are no userspace-only tests pretending to validate the kernel lifecycle.
Compilation, verifier acceptance, tracepoint availability, live correlation,
and cleanup require validation on your Linux guest. No build or test is run
automatically.

Use this workload to learn the boundaries, not to claim an optimization or
production overhead figure. Performance research should start with a measured
bottleneck in a real workload; compare fixed-input baseline/profiled runs,
including application throughput/latency and guest CPU. All block hooks execute
system-wide before filtering, so the observer itself has cost.

After both programs stop, remove only the named exercise files if desired:

```bash
rm -- profiles/io-lab.bin profiles/workload.pid
make clean
```

No disk settings, sysctls, services, mounts, or pinned BPF objects are changed,
and no global cache flush is requested. Ordinary file I/O naturally affects the
page cache and filesystem contents.

Kernel references checked for this implementation:
[block tracepoint definitions](https://github.com/torvalds/linux/blob/v6.8/include/trace/events/block.h),
[`blk_update_request`](https://github.com/torvalds/linux/blob/v6.8/block/blk-mq.c),
and [merge-victim lifecycle](https://github.com/torvalds/linux/blob/v6.8/block/blk-merge.c).
