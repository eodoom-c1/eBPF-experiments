# Container-backed IPVS versus generic XDP

This is a **single-VM UDP forwarding experiment**, not evidence that XDP is
automatically faster or that a production application's bottleneck is its LB.
Both modes use our native batched echo servers and the same fixed warmed tuples.
The existing sequential Python correctness client is not used for load.

```text
Docker generator -- veth -- Docker LB namespace -- veth -- Docker backend A
                                   |
                                  veth
                                   |
                            Docker backend B
```

All containers use `--network none`: no Docker bridge, published ports, external
traffic, host routes, or host firewall/forwarding changes. The balancer is either
Linux **IPVS round-robin/NAT**, or the existing **generic/SKB XDP** program.
Both preserve client source addresses and reverse-NAT replies to the VIP.
This does not compare against a userspace proxy, native/driver XDP, or NIC line rate.

## Prerequisites and build

Run on `specter` itself, not inside a container. Requires Linux 6.8+, local rootful
Docker at `/var/run/docker.sock`, and at least **two available logical CPUs**.
The user running these commands must be allowed to administer this lab VM.
Do not install Docker if it is already present; its installation is outside this harness.

```bash
cd /home/ericodoom/eBPF-experiments/projects/10-xdp-load-balancer
sudo apt update
sudo apt install python3 iproute2 kmod
sudo modprobe ip_vs
sudo modprobe ip_vs_rr
sudo docker --host unix:///var/run/docker.sock build \
  -f benchmark/Dockerfile -t p10-benchmark:local .
```

Loading IPVS modules is host-wide and explicit; the harness does not unload them.
Image compilation/dependencies live in a Debian 13 container build, not your host
toolchain. Debian supplies standalone `bpftool`; this avoids Ubuntu's kernel-tools
wrapper depending on the exact running Azure kernel version.
The image includes the same XDP source/loader plus `bench_io`; nothing is published.
Rebuild after changing C, headers, the Makefile, or Dockerfile.
Changing only the Python harness, tests or documentation does not require an image rebuild.

Focused checks, **when you choose to run them**:

```bash
python3 -m unittest -v test_benchmark.py
make check
```

`make check` uses the existing host checksum-test toolchain. If not installed,
the Docker build compiles both new native code and the loader; Python tests need
only Python. Neither unit test command validates live BPF loading or IPVS forwarding.

## First live run

A short paired smoke experiment verifies setup, both forwarding modes, data
integrity, measurement export, and cleanup before the larger sweep:

```bash
sudo python3 benchmark.py run --rates 10000 --seconds 2 --warmup 1 --repeats 1
```

Then the full experiment:

```bash
sudo python3 benchmark.py run
```

Defaults: **128 flows**, **64-byte UDP payload**, 64-message batching,
3-second warmup, 10-second measured send phase, **three repetitions** at
10k, 50k, 100k, 250k and 500k requests/second **per mode**. That's 30 measured
runs and up to **54.6 million requests plus their replies**, excluding warmups.
Actual rates may be lower; that is reported, not assumed away. Expect several
minutes including repeated container/network setup.

Each measurement has fresh containers/namespaces and LB state. Serial priming
opens every tuple in source-port order, then warmup and measurement reuse the
same tuples. This keeps all state below the 4096-entry XDP capacity and prevents
IPVS scheduling order from depending on concurrent worker startup.
Backend assignment is fixed once primed: round-robin in IPVS, parity in XDP.
Consecutive ports balance both backends; backend namespace counters show actual
distribution. Every priming exchange verifies payload and the translated VIP
return endpoint before measurement begins.

The order is IPVS/XDP in odd repetitions and XDP/IPVS in even repetitions.
Keep this VM otherwise quiet; no script can eliminate noisy neighbors on its
physical host. VM CPU steal is captured and flagged.

## CPU placement and network controls

By default use up to the first five allowed logical CPUs. Placement adapts to
the number selected:

| Selected CPUs | Placement |
|---|---|
| 2 | First CPU: generator and both backends; second CPU: LB |
| 3 | First CPU: generator; second CPU: LB; third CPU: both backends |
| 4 or more | Last three CPUs: LB, backend A, backend B; earlier CPUs: generator workers |

On two-CPU `specter`, the existing smoke command works without extra options.
Explicit placement is also available:

```bash
sudo python3 benchmark.py run --cpus 0,1 --rates 10000 --seconds 2 --warmup 1 --repeats 1
```

Both modes use the same shared-endpoint placement and RPS masks. CPU 0's cost
combines generation, backend application work and their kernel paths; it is
counted **once**, not once per container. CPU 1 still provides a separate LB
CPU-cost estimate. Near-saturation of the shared endpoint CPU is flagged once.
This permits matched-load CPU/RTT comparisons, but endpoint contention can limit
throughput before the LB. Do not interpret that ceiling as isolated LB capacity.
Start with the smoke run and inspect flags before increasing rates.

Explicit placement example for a five-vCPU VM:

```bash
sudo python3 benchmark.py run --cpus 0,1,2,3,4
```

Here CPUs 0/1 generate and receive, CPU 2 handles LB RX, and CPUs 3/4 handle the
backends. Choose distinct physical cores where VM topology exposes them;
`manifest.json` records the role map, shared/isolated placement and visible SMT
sibling groups. CPUs are pinned, **not
reserved** against unrelated host processes, and no CPU quota is imposed.

Every owned veth has TX checksum offload, GRO, GSO and TSO disabled/verified,
MTU 1500, and explicit receive-packet-steering masks. Permanent neighbors remove
ARP expiry from timed runs. The packet paths, masks and features are the same
for both modes. IP forwarding is enabled **only inside the IPVS LB namespace**;
it remains disabled inside the XDP LB namespace.

Pinning the userspace LB loader would not pin forwarding work. RPS steers LB
ingress to the LB CPU, and endpoint ingress to its assigned CPU(s). TX and other
kernel work can still run on the sending CPU. This is why the harness samples
**host `/proc/stat` per CPU**, including system/IRQ/softirq time, rather than only
container/process CPU. RPS adds a common software steering cost to both modes.
The XDP loader's `--benchmark` mode suppresses periodic map scans while retaining
normal `quit`/signal shutdown and final counters.

Containers drop all capabilities except NET_ADMIN for owned network setup; the
LB additionally gets BPF/PERFMON and unconfined seccomp to load BPF. The Linux
verifier requires PERFMON for the existing packet-pointer subtraction used to
calculate frame length; this is not perf-event sampling. These extra privileges
are not granted to the generator or backends. The LB is not a `--privileged`
container. RPS is configured only on the newly created veth queues
while they are still in the host namespace, then read back and verified after
the devices move into their containers. No sysfs mount/remount is needed;
host mount options are unchanged and Docker's `/sys` stays read-only.
These are trusted lab programs, not a way to run untrusted images safely.

## Reading the results

Results persist under `bench-results/TIMESTAMP/`:

| Artifact | Meaning |
|---|---|
| `summary.csv`, `summary.json` | Median of trial-level throughput, loss, percentile bounds and CPU costs |
| `manifest.json` | Parameters, kernel, CPU topology, immutable image ID and working-tree source hashes |
| `image-runtime.json` | Actual image binary hashes and selected runtime package versions |
| `rN-RATE-MODE/trial.json` | Raw worker histograms/counts, merged metrics, per-CPU accounting, endpoint UDP-counter deltas and flags |
| Trial `links.json` | Verified offloads and RPS masks for all six links |
| Trial `lb.log` / `ipvs.txt` | Final XDP diagnostics / IPVS counters (include priming and warmup) |
| Trial `backend-*.log` | Echo-server lifecycle and cumulative counts |
| Trial `resources.json` | Unique ownership token for interrupted-run cleanup |

`offered_rps = successfully submitted requests / send-phase seconds`;
`delivered_rps = unique valid replies / send-phase seconds`.
Missing requests at the end of the **up-to-200ms drain** are reported as loss.
This means "not observed by the completion cutoff", not proof of a physical
packet drop. Duplicates never inflate success. A successful echo transaction is
**two directional UDP packets**; request rate is not bidirectional packet rate.
Each worker retains a received-sequence bitmap for the whole run, with echoed
timestamps for RTT: old missing requests do not consume/reuse a pending-flow
ring or make late replies indistinguishable from duplicates. Bitmap memory is
bounded by the configured request budget (about 0.63MB for five million requests).

RTT is application-observed round trip, including batching, sender/receiver
scheduling, and both endpoint stacks, **not isolated LB or NIC latency**.
Microsecond histograms are merged with their actual weights before calculating
nearest-rank p50/p95/p99 exclusive upper bounds. Values >=1 second are overflow,
never a fabricated 1-second p99. The summary takes medians of trial percentiles;
it is not a pooled cross-trial percentile.

CPU costs are **busy core-seconds per million completed requests**, for selected
role CPUs, the LB CPU, and the whole VM separately. Busy excludes idle, iowait
and steal. The host sampling window includes the synchronized start lead,
send phase, bounded drain, and native result reporting. Its actual duration and
CLOCK_MONOTONIC start/end nanoseconds are saved. All work on sampled CPUs counts,
including unrelated background work; the LB-CPU number is a placement-based
estimate, not exact function attribution.

Flags identify an achieved offered rate below 98% of target, endpoint UDP errors,
near-saturated generator/backend CPUs, >=1% CPU steal, invalid/duplicate replies,
and RTT overflow. **Flagged points cannot establish
an LB-only speedup.** RPS/global softnet congestion or another VM limitation may
still need investigation; clean flags are not proof that the LB is the bottleneck.

`highest_tested_qualifying_rps` requires every repeat at that rate to be unflagged,
loss <=0.1%, and p99 upper bound <=1000us by default. It is the highest **tested**
passing point, not measured maximum capacity. If all rates pass, increase the
sweep; if the generator/backends saturate first, lower the offered rate or address those limits before
claiming an XDP benefit. Generic XDP can lose to IPVS.

Example longer high-rate experiment, after inspecting the first results:

```bash
sudo python3 benchmark.py run --rates 100000,250000,500000,750000,1000000 \
  --seconds 20 --repeats 4 --slo-us 2000 --max-loss-pct 0.1
```

## Investigating CPU cost

Profile a matched, unflagged rate before attributing extra CPU to the BPF program.
Generic-XDP skb preparation/redirect, map lookups, statistics updates, and endpoint
kernel paths are candidates, not measured explanations. The host recorder must
cover all selected CPUs, not just the userspace loader or its assigned CPU.

Run these commands **inside the Ubuntu VM**, from the Project 10 directory.
Install a host `perf` matching the running kernel; the Docker image is unchanged:

```bash
sudo apt update
sudo apt install -y linux-tools-common "linux-tools-$(uname -r)"
perf --version
python3 -m unittest -v test_benchmark.py
```

For an eight-CPU VM, capture one diagnostic pair at the same 50k rate:

```bash
mkdir -p bench-results
profile="bench-results/cpu-profile-$(date +%Y%m%d-%H%M%S)"
sudo perf record -a -C 0,1,2,3,4,5,6,7 -e cpu-clock:k -F 199 \
  -g --sample-cpu --clockid mono --bpf-event -o "${profile}.data" -- \
  python3 benchmark.py run --output "$profile" --cpus 0,1,2,3,4,5,6,7 \
    --rates 50000 --seconds 20 --warmup 3 --repeats 1
sudo python3 benchmark.py profile-report "$profile" --data "${profile}.data"
head -n 70 "$profile/r1-50000-ipvs/perf-kernel.txt"
head -n 70 "$profile/r1-50000-xdp/perf-kernel.txt"
```

`cpu-clock:k` samples kernel execution without requiring virtualized hardware
PMU counters. `--bpf-event` retains BPF program metadata when available.
`--clockid mono` is required: `profile-report` uses the recorded trial's exact
monotonic CPU-measurement boundaries with `perf report --time`. Setup, priming,
warmup, other modes and cleanup are excluded from each report, though they are
present in the original recording. Older results lack these timestamps and must
be recaptured; do not combine a recording with trials from a different run.

Each `perf-kernel.txt` contains all flat self samples/periods grouped by symbol
across CPUs, without a percentage cutoff. Idle samples can dominate a lightly
loaded eight-CPU VM; a cutoff against all samples would hide much of the actual
packet-processing work, especially if also split by CPU. The commands above
display only the first 70 lines; complete reports remain on disk. The original
recording retains CPU IDs and call chains for follow-up analysis.
Report percentages are distributions
within that profile, **not busy core-seconds per request**; idle, profiler and
unrelated host activity can appear. Interpret hotspots alongside that trial's
completed-request counts, per-CPU busy costs and flags. These kernel-only profiles
do not explain userspace time. Keep any recorder/report warnings about lost samples,
throttling or unresolved symbols; an incomplete profile is not proof of absence.
Profiling adds overhead, so use the earlier unprofiled repeats as the performance
baseline. No forwarding changes, global sysctl changes or extra container
capabilities are introduced by this workflow.

After updating report formatting, regenerate reports from the existing capture
without running any more traffic. For the most recent capture:

```bash
data=$(ls -t bench-results/cpu-profile-*.data | head -n 1)
sudo python3 benchmark.py profile-report "${data%.data}" --data "$data"
head -n 70 "${data%.data}/r1-50000-ipvs/perf-kernel.txt"
head -n 70 "${data%.data}/r1-50000-xdp/perf-kernel.txt"
```

For a dispatch/scheduling follow-up, each new measured `trial.json` also includes
`kernel_activity`: VM-wide context-switch counts from `/proc/stat`, plus NET_RX,
NET_TX and SCHED softirq invocation counts summed over the selected CPUs from
`/proc/softirqs`. These are **event counts, not packets or CPU time**. The snapshots
bracket the CPU-measurement window (including start lead and drain), not setup or
warmup; reads of the separate proc files are not atomic. Context switches include
all VM CPUs and unrelated host activity. Compare deltas at matched completed
request counts; sampling at `handle_softirqs` alone does not count activations.
An unprofiled pair avoids attributing the recorder's own activity to forwarding:

```bash
out="bench-results/activity-$(date +%Y%m%d-%H%M%S)"
sudo python3 benchmark.py run --cpus 0,1,2,3,4,5,6,7 \
  --rates 50000 --seconds 20 --warmup 3 --repeats 1 --output "$out"

python3 - "$out" <<'PY'
import json
from pathlib import Path
import sys

for path in sorted(Path(sys.argv[1]).glob("*/trial.json")):
    data = json.loads(path.read_text())
    print(json.dumps({
        "mode": data["mode"], "completed": data["traffic"]["received"],
        "core_s_per_million": data["cpu"]["core_s_per_million_completed"],
        **data["kernel_activity"], "flags": data["flags"],
    }))
PY
```

Only the Python harness changes; no Docker image rebuild is required.

## Cleanup

Normal completion, errors and Ctrl+C attempt cleanup. No container/image prune,
host process-name kill, global sysctl update, or removal of another lab is used.
The loader quits/detaches before the backend containers stop. Only exact
containers carrying the current trial's random ownership label and validated
temporary veth remnants are removed.

SIGKILL, a host crash or Docker outage can prevent cleanup. For a specific
leftover trial, use its **actual printed path**, for example:

```bash
sudo python3 benchmark.py cleanup \
  bench-results/20260720-120000/r1-10000-ipvs
```

The helper validates ownership and does not kill unrelated containers. Result
files and the locally built image are retained deliberately.
