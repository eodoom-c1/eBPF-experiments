# Container-backed NGINX UDP proxy versus XDP

This is a **single-VM UDP forwarding experiment**, not evidence that XDP is
automatically faster or that a production application's bottleneck is its LB.
All modes use our native batched echo servers and the same fixed warmed tuples.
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
an **NGINX userspace UDP proxy application**, **native/driver veth XDP**, or
**generic/SKB XDP**. Every mode exposes the same VIP to the client and uses the
same backend containers. NGINX receives and sends datagrams through userspace
sockets; XDP rewrites and redirects packets in the kernel.
This measures a UDP transport proxy, not HTTP routing or physical-NIC line rate.
Native veth XDP is still software: normal socket senders initially create SKBs,
unlike a physical NIC's pre-SKB native-XDP receive path.

Mode names are `nginx`, `xdp-native`, and `xdp` (generic/SKB mode).
The default is **`nginx,xdp-native`**. Use `--modes nginx,xdp-native,xdp` to
include generic XDP as an additional control. IPVS is no longer a benchmark
mode: earlier IPVS results compare kernel paths, not the intended application
baseline. Existing result files are retained, but do not mix those baselines.

## Prerequisites and build

Run on `specter` itself, not inside a container. Requires Linux 6.8+, local rootful
Docker at `/var/run/docker.sock`, and at least **two available logical CPUs**.
The user running these commands must be allowed to administer this lab VM.
Do not install Docker if it is already present; its installation is outside this harness.

```bash
cd /home/ericodoom/eBPF-experiments/projects/10-xdp-load-balancer
sudo apt update
sudo apt install python3 iproute2
sudo docker --host unix:///var/run/docker.sock build \
  -f benchmark/Dockerfile -t p10-benchmark:local .
```

No IPVS modules or host NGINX installation are needed; already loaded modules
are left untouched. Image compilation/dependencies live in a Debian 13 container
build, not your host toolchain. Debian supplies standalone `bpftool`; this avoids Ubuntu's kernel-tools
wrapper depending on the exact running Azure kernel version.
The image includes NGINX and its stream module, the XDP loader, and `bench_io`;
nothing is published. The build validates the proxy configuration as its
unprivileged runtime UID. Rebuild after changing C, headers, the Makefile,
Dockerfile, or `benchmark/nginx.conf`.
Changing only the Python harness, tests or documentation does not require an image rebuild.

Focused checks, **when you choose to run them**:

```bash
python3 -m unittest -v test_benchmark.py
make check
```

`make check` uses the existing host checksum-test toolchain. If not installed,
the Docker build compiles both new native code and the loader; Python tests need
only Python. Neither unit test command validates live BPF loading or proxy forwarding.

## First live run

A short paired smoke experiment verifies setup, forwarding, data
integrity, measurement export, and cleanup before the larger sweep:

```bash
sudo python3 benchmark.py run \
  --rates 10000 --seconds 2 --warmup 1 --repeats 1
```

Then the full experiment:

```bash
sudo python3 benchmark.py run
```

Defaults: **128 flows**, **64-byte UDP payload**, 64-message batching,
3-second warmup, 10-second measured send phase, **three repetitions** at
10k, 50k, 100k, 250k and 500k requests/second **per mode**. The default pair makes
30 measured runs; explicitly selecting all three modes makes 45.
Actual rates may be lower; that is reported, not assumed away. Expect several
minutes including repeated container/network setup.

Each measurement has fresh containers/namespaces and LB state. Serial priming
opens every tuple in source-port order, then warmup and measurement reuse the
same tuples. This keeps all state below the 4096-entry XDP capacity and prevents
NGINX scheduling order from depending on concurrent worker startup.
Backend assignment is fixed once primed: round-robin sessions in NGINX, parity in XDP.
Consecutive ports balance both backends; backend namespace counters show actual
distribution. Every priming exchange verifies payload and the translated VIP
return endpoint before measurement begins.

The requested mode order rotates one position per repetition. For three modes,
each starts once across three repeats; the default pair alternates its order.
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

On a two-CPU VM, the smoke command works without extra options.
Explicit placement is also available:

```bash
sudo python3 benchmark.py run --cpus 0,1 --rates 10000 --seconds 2 --warmup 1 --repeats 1
```

All modes use the same shared-endpoint placement and RPS masks. CPU 0's cost
combines generation, backend application work and their kernel paths; it is
counted **once**, not once per container. CPU 1 provides an LB-CPU cost estimate
for NGINX/generic mode; native work is not isolated there, as explained below.
Near-saturation of the shared endpoint CPU is flagged once.
This permits matched-load total CPU/RTT comparisons, but endpoint contention can limit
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
ARP expiry from timed runs. Each link end explicitly has one RX queue and one
TX queue, so the configured `rx-0` RPS mask covers all receive queues.
Addressing, masks and offloads are
common controls; the forwarding/delivery paths intentionally differ by mode.
IP forwarding is explicitly **disabled in every LB namespace**: NGINX proxies
through local sockets and XDP implements its own forwarding.

The NGINX application runs on the assigned LB CPU. Pinning the XDP loader does
not pin forwarding work. For NGINX/generic XDP, RPS steers LB ingress to the LB
CPU and endpoint ingress to its assigned CPU(s).
**Native XDP runs in veth NAPI before RPS**, so its forwarding work may execute
on other selected CPUs. Native trials therefore report the LB-only normalized
cost as unavailable (`null`); compare selected/whole-VM CPU costs and inspect
the retained per-CPU breakdown instead. TX and other kernel work can still
run on the sending CPU. This is why the harness samples
**host `/proc/stat` per CPU**, including system/IRQ/softirq time, rather than only
container/process CPU. Identical RPS masks do not imply identical steering
work across the three paths.
The XDP loader's `--benchmark` mode suppresses periodic map scans while retaining
normal `quit`/signal shutdown and final counters.

Containers drop all capabilities except NET_ADMIN for owned network setup.
Only XDP LB containers additionally get BPF/PERFMON and unconfined seccomp. In native
mode only, the three endpoints also get BPF and unconfined seccomp for their
minimal XDP_PASS loaders; PERFMON remains LB-only. The Linux
verifier requires PERFMON for the existing packet-pointer subtraction used to
calculate frame length; this is not perf-event sampling. PERFMON is not needed
by endpoint pass-through programs. The LB is not a `--privileged`
container. RPS is configured only on the newly created veth queues
while they are still in the host namespace, then read back and verified after
the devices move into their containers. No sysfs mount/remount is needed;
host mount options are unchanged and Docker's `/sys` stays read-only.
These are trusted lab programs, not a way to run untrusted images safely.

## NGINX application baseline

The LB container's foreground PID 1 is an NGINX master with **one worker**,
running as UID/GID 65534 on the assigned LB CPU. It is an actual userspace
stream/UDP proxy, not IPVS or another kernel forwarding implementation.
It receives no BPF/PERFMON capabilities or unconfined-seccomp exception.
Owned network-setup commands explicitly use root through Docker exec; the
NGINX service remains unprivileged.

`benchmark/nginx.conf` loads Debian's stream module, listens on UDP 9090, and
round-robins new sessions across the two backend addresses. The wildcard
listener can start before veth setup; the client still targets the VIP, and
serial priming verifies each reply's VIP source and payload before load starts.
`proxy_requests 0`, unlimited responses, and a one-hour idle timeout retain
the same sessions across priming, warmup and measurement. There is no
per-packet access logging or automatic upstream failover.

**Source-address semantics differ intentionally:** NGINX opens upstream sockets,
so backends see the LB's backend-facing address and an upstream source port.
XDP preserves the original client address/port. NGINX relays replies back to the
client; XDP reverse-translates them. Both present the same client-visible
request/reply service, but this is not a transparent-source proxy comparison.

Each proxy trial saves its actual image configuration as `nginx.conf`, package
versions/binary hashes in `image-runtime.json`, and shutdown/error diagnostics
as `nginx.log`. Cleanup stops the foreground proxy and checks its exit status
before removing its owned container. Raw `udp_delta.lb` counters include proxy
socket errors/drops. Those are LB-capacity outcomes, not generator/backend
disqualification flags; application reply loss and the SLO still determine
whether a rate qualifies.

## Native veth XDP

Native mode uses the same balancer program and maps, with explicit
`XDP_FLAGS_DRV_MODE`; it never retries with generic/SKB attachment. Before the
balancer starts, each marked endpoint `eth0` receives a minimal native XDP_PASS
program. Attaching these programs enables veth NAPI reception with GRO still
disabled and provides the receive rings required by native redirects.
The endpoint helpers do not rewrite packets or collect per-packet statistics.

Every loader queries the selected attachment mode and checks that the actual
program ID matches its loaded program **before READY**. Unsupported native mode,
failed peer attachment, or a verification mismatch aborts setup before priming.
Existing programs are never replaced. Shutdown detaches the balancer first,
then the endpoint helpers, using the expected program FD in the selected mode.
Partial failures still use the trial's owned-container/link cleanup.

After rebuilding the image, the eight-CPU VM's matched 50k comparison is:

```bash
sudo python3 benchmark.py run --cpus 0,1,2,3,4,5,6,7 \
  --modes nginx,xdp-native,xdp --rates 50000 --seconds 20 --warmup 3 --repeats 3
```

The summary keeps `xdp-native` and `xdp` separate. Native mode changes veth
delivery/NAPI behavior as well as the attachment point and requires endpoint
pass-through programs; a difference is not attributable solely to SKB allocation.
This experiment does not establish a hardware-NIC/native-XDP throughput ceiling.

## Reading the results

Results persist under `bench-results/TIMESTAMP/`:

| Artifact | Meaning |
|---|---|
| `summary.csv`, `summary.json` | Median of trial-level throughput, loss, percentile bounds and CPU costs |
| `manifest.json` | Parameters, kernel, CPU topology, immutable image ID and working-tree source hashes |
| `image-runtime.json` | Actual image binary hashes and selected runtime package versions |
| `rN-RATE-MODE/trial.json` | Raw worker histograms/counts, merged metrics, per-CPU accounting, endpoint UDP-counter deltas and flags |
| Trial `links.json` | Verified offloads and RPS masks for all six links |
| XDP trial `lb.log` | Verified XDP attachment IDs/mode and final diagnostics |
| Proxy trial `nginx.conf`, `nginx.log` | Actual image proxy configuration and service diagnostics |
| Native trial `xdp-pass-*.log` | Verified endpoint native-XDP attachment IDs and helper lifecycle |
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
claiming an XDP benefit. Neither XDP mode is assumed to beat the proxy.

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
head -n 70 "$profile/r1-50000-nginx/perf-kernel.txt"
head -n 70 "$profile/r1-50000-xdp-native/perf-kernel.txt"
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
do not explain NGINX userspace time. To include it, record `-e cpu-clock` instead
of `-e cpu-clock:k`; reports retain the historical `perf-kernel.txt` filename
but include the recorded userspace events too. Keep any recorder/report warnings about lost samples,
throttling or unresolved symbols; an incomplete profile is not proof of absence.
Profiling adds overhead, so use the earlier unprofiled repeats as the performance
baseline. No forwarding changes, global sysctl changes or extra container
capabilities are introduced by this workflow.

After updating report formatting, regenerate reports from the existing capture
without running any more traffic. For the most recent capture:

```bash
data=$(ls -t bench-results/cpu-profile-*.data | head -n 1)
sudo python3 benchmark.py profile-report "${data%.data}" --data "$data"
head -n 70 "${data%.data}/r1-50000-nginx/perf-kernel.txt"
head -n 70 "${data%.data}/r1-50000-xdp-native/perf-kernel.txt"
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

Collecting these counters needs no additional image changes; use the current
benchmark image built above.

## Cleanup

Normal completion, errors and Ctrl+C attempt cleanup. No container/image prune,
host process-name kill, global sysctl update, or removal of another lab is used.
XDP loaders detach, or the NGINX service stops, before the backend containers stop. Only exact
containers carrying the current trial's random ownership label and validated
temporary veth remnants are removed.

SIGKILL, a host crash or Docker outage can prevent cleanup. For a specific
leftover trial, use its **actual printed path**, for example:

```bash
sudo python3 benchmark.py cleanup \
  bench-results/20260720-120000/r1-10000-nginx
```

The helper validates ownership and does not kill unrelated containers. Result
files and the locally built image are retained deliberately.
