# Project 10: XDP UDP L4 load balancer

This version exposes **one IPv4 UDP VIP**, sends each client flow to one of two
backends, and reverse-translates replies so the client sees only the VIP.
It is a deliberately bounded, inspectable lab implementation, not a
production-ready TCP/UDP load balancer.

The new concepts are bidirectional packet rewriting, checksum deltas, redirect,
flow affinity under concurrency, manual backend state, and failure policy.
Projects 7 and 9 are not prerequisites.

For a **millions-of-packets, Docker-backed NGINX UDP proxy versus XDP comparison** on
`specter`, use the separate [benchmark instructions](benchmark/readme.md).
The Python traffic checker below is for correctness, not throughput.

## Topology and packet path

```text
p10-client namespace                       host namespace
198.18.0.2 / eth0 ---- veth ---- p10-front 198.18.0.1
                               VIP        198.18.0.100:9090
                                      |
                   ingress XDP: lookup/pin client flow, DNAT, redirect
                                      |
                   +------------------+------------------+
                   |                                     |
              p10-a 198.18.1.1                       p10-b 198.18.2.1
                   | veth                                | veth
              eth0 198.18.1.2                        eth0 198.18.2.2
              p10-a namespace                       p10-b namespace
              UDP backend A                         UDP backend B
```

The three host-side veths run the **same generic/SKB XDP program**, sharing maps:

1. Client request: `client:port -> VIP:9090`.
2. Frontend XDP chooses/looks up a backend, rewrites destination IP and Ethernet
   addresses, decrements TTL, updates checksums, and redirects to that backend.
   The client's source IP/port are preserved.
3. The backend routes its reply through its namespace's default gateway, the
   corresponding host-side lab interface.
4. Backend-ingress XDP validates the cached backend, rewrites source IP back to
   the VIP, decrements TTL, updates checksums, and redirects to the client MAC.
5. Client receives `VIP:9090 -> client:port`, not a backend address.

No source NAT is needed for requests because these isolated backends route
replies through the balancer. This return-path requirement is essential.
Selected packets bypass ordinary host IP forwarding/netfilter processing:
the program performs the rewriting/redirect itself. **Host forwarding settings
and firewall rules are not changed.**

## Build and focused checksum tests

Use your Linux VM, preferably Ubuntu with Linux 6.8+ and libbpf 1.3+.
No specialized NIC, virtual hardware PMU, AF_XDP, DPDK, or kernel BTF dump is
required. This BPF program uses UAPI packet headers.

Most dependencies came from previous projects. If anything is missing:

```bash
sudo apt update
sudo apt install build-essential clang bpftool libbpf-dev libelf-dev zlib1g-dev pkg-config iproute2 ethtool python3
```

Build/test as your normal user:

```bash
cd /home/ericodoom/eBPF-experiments/projects/10-xdp-load-balancer
make
make check
```

`make check` runs C tests against the **same checksum arithmetic compiled into
BPF**, comparing incremental changes against independent full recomputation.
It covers request/reply NAT, TTL changes, odd UDP payload length, the RFC 1624
zero regression, disabled IPv4 UDP checksums, and computed UDP zero encoded as
`0xffff`. It does not validate the verifier, namespace setup, or live redirect.

## Set up the lab

Run once, before starting the programs:

```bash
cd /home/ericodoom/eBPF-experiments/projects/10-xdp-load-balancer
sudo python3 lab.py setup
```

Setup refuses existing lab names and overlapping nondefault IPv4 routes.
It creates only the three named namespaces/veth pairs, marks both link ends
with `ebpf-project10`, assigns fixed locally administered MACs and MTU 1500,
and creates private namespace routes. Failed setup rolls back the resources
that invocation successfully created and reports rollback failures.

**Checksum-offload detail:** setup disables and verifies TX checksum offload,
GRO, GSO, and TSO on all six new links. A veth can otherwise hand XDP a packet
whose UDP checksum is only partially prepared for offload. Incrementally
rewriting that partial checksum as if it were a completed wire checksum would
be incorrect. Do not re-enable these features during the exercise. No physical
NIC features are changed.

The loader independently checks the three host links' veth driver, alias, MAC,
MTU, and up/carrier flags. It refuses to attach to a management NIC or an
unrecognized link. It also refuses to replace an existing XDP program.

## Start the two backends and balancer

Keep these foreground programs in separate terminals.

**Terminal 1, backend A:**

```bash
cd /home/ericodoom/eBPF-experiments/projects/10-xdp-load-balancer
sudo ip netns exec p10-a python3 traffic.py backend A
```

**Terminal 2, backend B:**

```bash
cd /home/ericodoom/eBPF-experiments/projects/10-xdp-load-balancer
sudo ip netns exec p10-b python3 traffic.py backend B
```

**Terminal 3, balancer/control plane:**

```bash
cd /home/ericodoom/eBPF-experiments/projects/10-xdp-load-balancer
sudo ./build/xdp_lb
```

The initial backend states are both `up`. Snapshots appear approximately every
five seconds; commands are entered directly into the balancer terminal.

**Terminal 4, client correctness check:**

```bash
cd /home/ericodoom/eBPF-experiments/projects/10-xdp-load-balancer
sudo ip netns exec p10-client python3 traffic.py client
```

The default test uses eight source ports, 40000..40007, and three messages per
flow. It checks echoed payloads, that replies originate from the VIP/port, and
that each tuple stays on the same backend. Consecutive source ports distribute
across both UP backends with this lab's simple IP/port parity hash.

An unexpected timeout, wrong reply endpoint, corrupt payload, or affinity
change returns a nonzero exit status. These checks are not throughput benchmarks.

## Backend controls and affinity

Enter these commands in **Terminal 3**, not in a shell:

```text
a up
a drain
a down
b up
b drain
b down
status
quit
```

| State | New flow selections | Cached flows and replies |
|---|---|---|
| `up` | Eligible | Forwarded |
| `drain` | Not eligible | Forwarded to the same backend |
| `down` | Not eligible | Dropped, not reassigned |

These are **manual operator states**, not active health probes. Stopping a
backend server does not automatically mark it DOWN. Packets/flow creations
already in flight can straddle a state update; commands are not quiescence
barriers or transactions across both backends.

### Verify draining

First put both backends `up` in Terminal 3. In Terminal 4:

```bash
sudo ip netns exec p10-client python3 traffic.py client --pause
```

After its baseline checks, the client waits. Enter `a drain` in Terminal 3,
then press Enter in Terminal 4. The client reopens **the same UDP tuples** and
asserts that their original assignments remain unchanged, including A's.
Socket closure alone does not remove a cached UDP tuple.

With A still draining, verify that fresh tuples use only B:

```bash
sudo ip netns exec p10-client python3 traffic.py client --base-port 41000 --expect B
```

### Verify hard-down behavior

Return both backends to `up`, then run:

```bash
sudo ip netns exec p10-client python3 traffic.py client --base-port 42000 --down-after A
```

The client establishes and verifies a baseline on both backends, then waits.
Enter `a down` in Terminal 3 and press Enter in Terminal 4. It now verifies
timeouts for the tuples originally pinned to A and successful, unchanged
VIP replies for B's tuples. Expected drops are explicit negative checks, not
silently treated as successful replies.

Fresh flows still use B:

```bash
sudo ip netns exec p10-client python3 traffic.py client --base-port 43000 --expect B
```

If both backends are DRAIN/DOWN, new tuples drop with `DROP no UP backend`.
Existing tuples pointing to a DOWN backend drop even when another backend is
UP. This avoids silently moving a potentially stateful session.

## Bounded state and failure behavior

The shared flow hash has **4,096 immutable entries**. Its key is client IPv4
address/port: UDP protocol, VIP, and service port are implicit because there is
only one service. Replies derive that same key from their destination tuple.
The value stores the chosen backend and learned client MAC.

`BPF_NOEXIST` protects first-packet races: after insertion or `-EEXIST`, the
program looks up and uses the winner's actual stored assignment. The reverse
path checks the selected backend/interface/source IP/MAC before translating.
A changed client MAC on a cached tuple is rejected.

There is **no LRU eviction, idle expiration, flow deletion command, or automatic
retry/failover** in this first version. At capacity, new entries fail closed
with `DROP flow insertion`; old entries remain usable. Other insertion errors
use that same diagnostic rather than pretending forwarding succeeded.

Cached counts are not counts of live sockets. They do not decrease during
draining. Restarting the balancer clears all flow state and restores backend
states to UP; stop client traffic before doing this. Production-grade aging,
admission limits, health probing, persistence, and coordinated updates require
additional lifecycle design.

For an optional capacity check, stop/restart only the balancer with `quit` and
`sudo ./build/xdp_lb`, leaving the lab/backends running. With an empty flow map:

```bash
sudo ip netns exec p10-client python3 traffic.py client \
  --base-port 20000 --flows 4097 --messages 1 --quiet
```

The final flow should time out and this command should **fail**, while `status`
shows 4096 cached entries and a flow-insertion drop. The client opens sockets
sequentially, so it does not require thousands of simultaneous FDs. Then verify
an earlier entry still works:

```bash
sudo ip netns exec p10-client python3 traffic.py client \
  --base-port 20000 --flows 1 --messages 3
```

## Packet scope and counters

Only untagged, nonfragmented IPv4 UDP for the lab service is translated. Basic
parsed-header truncation/inconsistent lengths are dropped on the lab ports.
Other Ethernet protocols, ARP, IPv6, non-UDP IPv4, and unrelated UDP pass to the
normal stack. VLAN traffic is not translated.

Selected IPv4 UDP with options/fragments is dropped before ports can always
be inspected; that policy can include other UDP ports to the VIP or from the
backend IPs toward the frontend subnet. TTL <= 1 and IP packets over 1500 bytes
drop; the program does not generate ICMP Time Exceeded or PMTU errors.

NAT changes one IP address in each direction and the TTL. It updates the IPv4
header checksum and UDP pseudoheader checksum without rescanning the payload.
A zero IPv4 UDP checksum stays disabled; a computed zero becomes `0xffff`.
The balancer does not independently validate incoming IP/UDP checksums; normal
receivers validate completed checksums. This is not a security-complete firewall.

Each ingress event increments one per-CPU classification. Userspace sums every
possible CPU slot. REDIRECT counters are **helper-accepted decisions**, not
proof of egress delivery: later driver/device drops are outside those counters.
Forward requests and reverse replies are separate packets; ARP/background
traffic also contributes. Live snapshots are approximate; the final snapshot
is read after detachment.

This is generic/SKB XDP for VM accessibility, not a native-XDP line-rate claim.
Measure any performance impact with a real workload and a measured bottleneck,
fixed packet/application behavior, loss, tail latency, and CPU utilization.
The sequential echo checker is for correctness, not a production benchmark.

## Shutdown and cleanup

Use `quit` or Ctrl+C in Terminal 3. The loader attempts all three detachments
with expected-program-FD matching, refusing to remove an unknown replacement.
No maps are pinned.

As in Project 5, rtnetlink XDP attachments can survive a killed loader. Do not
use `kill -9` for normal shutdown. If an attachment is left behind, deleting
these validated lab links during cleanup removes it.

Stop both backend servers and any paused client with Ctrl+C, then run:

```bash
cd /home/ericodoom/eBPF-experiments/projects/10-xdp-load-balancer
sudo python3 lab.py cleanup
make clean
```

Cleanup validates all present links' veth type, alias, and MAC before deleting
anything. It refuses namespaces containing unexpected interfaces or active
processes and never kills processes. It removes only the named lab resources,
not unrelated namespaces/interfaces. A forcibly interrupted partial setup may
need manual inspection if its remaining resources cannot be validated.

No build, test, namespace setup, attachment, or traffic generator is run
automatically. Guest compilation/verifier acceptance and the live checks above
still need to be verified on your VM.
