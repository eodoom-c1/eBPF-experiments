# Project 6: native CPU/off-CPU profiler

This is the first larger observability tool in the roadmap. Profile **one native
process**, aggregate its user/kernel stacks, and produce two cumulative flame
graphs without streaming every event to userspace.

- **CPU:** which stacks are observed while the process runs? Width is **samples**.
- **Off-CPU:** which switch-out stacks precede time away from a CPU? Width is
  **nanoseconds**, including blocking **and runnable scheduling delay**.

These are different measurements. Off-CPU is not synonymous with I/O wait, and
neither graph alone proves a performance bottleneck.

## Data flow

```text
software CPU-clock perf events, one per startup-online CPU
    -> filter requested TGID + process start identity
    -> capture user/kernel stack IDs
    -> per-CPU hash: stack pair -> sample count

sched_switch
    -> incoming TID has a pending interval?
         complete elapsed time -> per-CPU hash: stack pair -> count + total ns
    -> outgoing thread belongs to target and is not exiting?
         capture stacks -> shared pending hash: TID -> timestamp + stack pair

sched_process_exit -> clean up an unfinished interval, if one exists

userspace -> sum possible-CPU slots -> replace cumulative JSON every 5 seconds
shutdown  -> detach producers -> stable final JSON + count unfinished intervals
report    -> startup mappings + ELF PT_LOAD headers + addr2line + kallsyms
          -> cpu/offcpu folded stacks, SVG flame graphs, and an HTML overview
```

There is **no ring buffer** here. Repeated observations of the same stack pair
update map values instead of sending thousands of individual records.

## Files and reading order

| File | Purpose |
|---|---|
| `native_profile.h` | Shared configuration, stack keys, values, and diagnostic indices |
| `native_profile.bpf.c` | Perf sampler, scheduler correlation, stack and aggregation maps |
| `native_profile.c` | Target identity, perf attachment, periodic JSON export, shutdown |
| `profile_report.py` | Native/kernel symbolization, folded stacks, static SVG output |
| `workload.c` | Native compute/sleep example with visible frame-pointer call chains |
| `test_profile_report.py` | Focused report tests; no BPF privileges required |

All threads in the selected process contribute to the same stack aggregates.
Children with a different TGID are not included. Stack keys deliberately omit
TID/comm, so this version cannot split a graph by individual thread.

## Requirements and build

Use the Linux VM, not Windows. Start with a modern Ubuntu guest, Linux 5.15 or
newer, kernel BTF at `/sys/kernel/btf/vmlinux`, and libbpf 1.3 or newer. The kernel
must enable BPF, perf events, stack traces, and the scheduler tracepoints.
Software CPU-clock sampling does **not** require a virtual hardware PMU.

Run in the guest's **initial PID namespace**, not a nested container PID
namespace: the kernel TGID filter and the procfs PID must refer to the same ID.
Use only a process and VM you are authorized to profile.

Most dependencies were installed for earlier projects. If any are missing:

```bash
sudo apt update
sudo apt install build-essential clang bpftool libbpf-dev libelf-dev zlib1g-dev pkg-config binutils python3
```

Build as your normal user; only collection needs root:

```bash
cd /home/ericodoom/eBPF-experiments/projects/06-native-profiler
make
```

The Makefile generates `vmlinux.h`, a BPF object, a skeleton, the collector, and
the workload under ignored `build/`. Generated kernel headers are system
includes so their declarations do not disable strict warnings for our source.

## Run the compute/sleep example

**Terminal 1:** run this command block. The small shell writes its own PID and
then replaces itself with the workload, keeping that PID. The workload stays
in the foreground; Ctrl+C stops it normally.

```bash
cd /home/ericodoom/eBPF-experiments/projects/06-native-profiler
mkdir -p -m 700 profiles
bash -c 'printf "%s\n" "$$" > profiles/workload.pid; exec ./build/workload'
```

**Terminal 2:** collect for about 30 seconds, then render while the workload and
its binaries/mappings are unchanged:

```bash
cd /home/ericodoom/eBPF-experiments/projects/06-native-profiler
PID=$(cat profiles/workload.pid)
sudo ./build/native_profile --pid "$PID" --duration 30 --output profiles/profile.json
sudo python3 profile_report.py profiles/profile.json --output-dir profiles/report
```

Open `profiles/report/index.html` or the individual `cpu.svg` and `offcpu.svg`
in a browser. Copy the completed report directory to your workstation if the
VM has no browser; rendering itself should happen on the capturing VM, with
the same boot and executable files available.

Expect CPU frames such as `main -> compute_batch -> mix_values`. Off-CPU user
frames should include the sleeping path. Exact symbol names, libc coverage,
sample counts, kernel frames, and proportions depend on the guest/toolchain.
Unavailable stacks and unresolved addresses remain explicitly labeled.

In the graphs:

- The root is at the bottom; callers appear below callees.
- Width is inclusive weight, **not chronological order**. Hover for full labels.
- CPU samples and off-CPU nanoseconds are never added together.
- Off-CPU time is summed across threads and can exceed wall time.

Stop the workload with Ctrl+C in Terminal 1 when finished.

### Options

```text
./build/native_profile --pid PID [--duration SECONDS] [--frequency HZ] [--output FILE]
```

The default frequency is 49 samples/second **per CPU**, filtered in BPF to the
target. Allowed requested frequency: 1..1000 Hz. Omit duration, or set it to
zero, for continuous capture until Ctrl+C, SIGTERM, or target process exit.
The loader uses a pidfd to wait for exit and checks the leader's start ticks
in BPF to guard against ordinary PID reuse.

For continuous capture of the same running example:

```bash
sudo ./build/native_profile --pid "$(cat profiles/workload.pid)" \
  --frequency 49 --output profiles/continuous.json
```

Ctrl+C detaches producers and writes the final snapshot. Attachments are held
by file descriptors, unlike Project 5's persistent rtnetlink XDP attachment.
If the collector is killed, its descriptors close and its probes detach, but
there is no final export; only the last successfully published live snapshot
remains. Do not treat `running: true` as a completed capture.

Output snapshots replace the previous file rather than append. A same-directory
temporary file is published with `rename` only after a complete export. This
provides atomic visibility, not power-loss durability. Raw JSON is created with
mode 0600 because it contains process paths and raw instruction addresses.
Keep reports private and inspect them before sharing.

## Stacks, maps, and accounting

`BPF_MAP_TYPE_STACK_TRACE` stores up to 8,192 call chains, each at most 127
instruction pointers. A nonnegative stack ID is an index, not an
instruction address. User and kernel call chains share this map. IDs are not
reused or replaced during a run.

Stack lookup can return negative errno values: inaccessible user stacks,
unsupported unwinding, hash collisions, or exhausted map capacity can prevent
capture. The aggregation key preserves that negative ID. The observation can
still contribute its count/time, but its missing side has an unavailable-stack
marker. Capturing one side does not imply the other side succeeded.

The per-CPU aggregate hash allows up to 8,192 stack-pair/kind keys. Its keys are
shared, but each CPU has its own value slot. Userspace allocates slots for
**possible**, not merely online, CPUs and sums them. Atomic increments protect
same-CPU interruption; live reads still do not provide an atomic transaction
across counters or CPUs.

The pending hash holds at most 4,096 switched-out target threads. It is shared
because a thread can migrate before resuming. `sched_switch` runs in the
outgoing thread's context: this is where its stacks must be captured. When that
TID appears as `next_pid`, we charge the interval to the saved **switch-out**
stack, not to whichever task happens to be current at the later event.

Only fully observed switch-out/switch-in intervals are aggregated:

- Already-switched-out threads at attachment have no recorded start.
- Still-switched-out threads at shutdown have no observed end.
- Final `pending_at_stop` counts the latter without assigning invented durations.
- Live snapshots use `pending_at_stop: null`; only the detached map is counted.

The diagnostics are a per-CPU array with one counter per diagnostic kind:

| Counter | Meaning |
|---|---|
| `cpu_samples` | Target samples reaching stack capture, including unavailable stacks |
| `offcpu_intervals` | Completed target off-CPU intervals before possible aggregation loss |
| `stack_failures` | Failed user/kernel stack captures; one observation can increment twice |
| `aggregate_failures` | Observations not added because aggregate insertion/lookup failed |
| `pending_failures` | Switch-out state could not be stored |
| `incomplete_intervals` | Existing pending state overwritten or removed at thread exit |
| `context_failures` | Invalid/read-failed target context or unexpected timestamp ordering |
| `cleanup_failures` | Pending state could not be removed |

Diagnostics explain detected loss, not every possible omission. Perf events may
be throttled/skipped, unwinding can truncate without an error, and the kernel can
suppress nested BPF execution. The tool is not an exact accounting/audit system.

## Symbolization and its limits

Raw stacks are leaf-first. The renderer reverses them and joins user root-to-leaf
with kernel root-to-leaf. It biases nonleaf return addresses by minus one byte
to avoid attributing a return address to the next function.

PIE/ASLR handling uses:

```text
file_offset = runtime_IP - mapping_start + mapping_file_offset
ELF_address = PT_LOAD.virtual_address + file_offset - PT_LOAD.file_offset
```

That is why simply subtracting a mapping base is insufficient. The report checks
the file's device/inode against the captured mapping, reads ELF program headers,
and batches addresses through `addr2line`. Unreadable, deleted, mismatched,
anonymous, or unsymbolized mappings retain explicit unresolved labels.

This first version intentionally assumes **fixed executable mappings**:

- Do not `exec`, `dlopen`, unload/remap code, or change native binaries in place
  during a capture. Initial procfs mappings are not a mapping-change event log.
  The report warns about this assumption; it cannot detect every violation.
- Do not rebuild/replace binaries between capture and rendering. An inode check
  detects replacement, not same-inode modification.
- Use trusted local binaries when invoking binutils.
- Kernel symbols come from the rendering machine's `/proc/kallsyms`, checked
  against the captured boot ID. Hidden/zeroed addresses cause a warning and raw
  fallback. Kernel-module load/unload/address reuse during or after capture is
  outside this version's supported symbolization model.
- Native user unwinding needs usable frame pointers. The workload enables
  `-fno-omit-frame-pointer -fno-optimize-sibling-calls`; system libraries may not.
  Missing DWARF/debug symbols can reduce symbol names/coverage.
- There is no DWARF stack unwinder, managed Python/Java stack decoding, JIT symbol
  support, cgroup-wide capture, or cross-host symbol server.

Capture uses the CPU set online at startup; CPU hotplug during a run is
unsupported. Attach/detach across CPUs and hooks is sequential, not a simultaneous
start/stop boundary. Requested sampling frequency is not guaranteed delivery;
CPU graphs use actual sample counts rather than inventing exact CPU nanoseconds.

## Validation and overhead experiment

Run the report tests yourself:

```bash
cd /home/ericodoom/eBPF-experiments/projects/06-native-profiler
python3 -m unittest -v test_profile_report.py
```

They cover PIE/ET_EXEC translation, ELF32/ELF64 byte order, stack direction and
unit separation, unavailable stack markers, SVG escaping, and truncated ELF.
They do **not** validate the BPF verifier, guest perf support, or live unwinding.
The compute/sleep capture above is the first manual integration exercise.

For an initial counter comparison, keep the same workload alive. If `perf` is
available in the guest, run this once without the collector, then again with
continuous capture active in another terminal:

```bash
PID=$(cat profiles/workload.pid)
sudo perf stat -e task-clock,context-switches,cpu-migrations,page-faults \
  -p "$PID" -- sleep 30
```

These software counters work without a hardware PMU, but do not alone quantify
application performance impact. For a meaningful overhead result, use an actual
workload with a measured bottleneck, fixed inputs/concurrency, warmup, and
throughput/latency measurements. Repeat baseline versus 49 Hz, then 99 Hz,
keeping other settings unchanged. Measure host/guest CPU as well as workload
behavior: the scheduler programs run system-wide and filter in BPF, so collector
userspace CPU consumption alone misses instrumentation cost. VM scheduling noise
limits conclusions; the small compute/sleep example is for correctness/learning,
not evidence of production overhead.

## Cleanup

Stop the collector normally and Ctrl+C the workload. No network namespace,
interface, service, pin, or persistent kernel setting is created.

To remove only generated build outputs:

```bash
make clean
```

`profiles/` is deliberately retained for inspecting results.
