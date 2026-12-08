# Project 5: XDP packet classifier and rate limiter

## Goal

Classify ingress Ethernet traffic, then optionally drop excess IPv4 UDP packets
to destination port 9090. Begin in pass-only mode. All experiments use a
dedicated veth pair and network namespace inside the Linux VM.

This is the first project that changes packet delivery rather than only
observing activity. The loader accepts only `p5-host` and verifies that its
driver is `veth`; it never configures a real NIC or automatically creates links.

The rate is one aggregate budget for selected traffic on this lab interface,
shared across CPUs. It is not a VM-wide policy, a per-source limit, or a
production firewall.

## Lab and data flow

```text
Network namespace: p5-net                  VM's original network namespace

UDP sender
192.0.2.2
    |
 p5-peer ========= isolated veth pair ========= p5-host
                                                   |
                                                   v ingress
                                           generic XDP program
                                                   |
                                        bounded header parsing
                                                   |
                          +------------------------+-------------------+
                          |                                            |
                     other traffic                           IPv4 UDP port 9090
                          |                                            |
                          |                              rate_config: packets/sec
                          |                                            |
                          |                              shared rate_state + lock
                          |                                            |
                          |                                within / over budget
                          |                                    |         |
                          +---------- XDP_PASS <---------------+     XDP_DROP
                                          |
                                    Linux network stack
                                          |
                                bound UDP socket, if any

Every action --> per-CPU statistics array --> userspace sums and prints
```

The peer has no default route, and no forwarding, NAT, bridge, management-NIC
configuration, or host firewall changes are needed.

## What is new?

### XDP returns control packet delivery

| Action | Meaning here |
|---|---|
| `XDP_PASS` | Continue into the normal kernel networking stack |
| `XDP_DROP` | Discard this selected packet before UDP delivery |
| `XDP_ABORTED` | Unexpected internal error; packet is not passed |

Unlike returning zero from a tracing observer, returning zero from XDP means
`XDP_ABORTED`, not "continue." An XDP program must return the intended action.

We explicitly attach in generic/SKB mode (`XDP_FLAGS_SKB_MODE`) for a
VM-friendly baseline. This runs in the kernel and is not NIC offload or
userspace kernel bypass. Native-driver XDP is a later performance comparison,
not a prerequisite for this project.

### Packet bounds and byte order

`ctx->data` and `ctx->data_end` delimit the accessible packet bytes. Before
reading each parsed header, check that it fits. IPv4 IHL is measured in
four-byte words, so options change where the UDP header begins.

The parser checks IPv4 version, header length, total length, and UDP length.
EtherTypes, lengths, ports, and fragment fields are network byte order;
`bpf_ntohs`/`bpf_htons` perform the required conversion.

VLAN-tagged frames and IPv4 fragments are passed as unsupported. IPv6 is
classified by EtherType and passed without transport parsing. Other malformed
parsed headers are also counted and passed: this is a narrow rate-limiting
exercise, not validation of every packet or an unbypassable security policy.
The kernel can reject a packet after XDP passes it.

### Three maps with different responsibilities

| Map | Type | Purpose |
|---|---|---|
| `statistics` | Per-CPU array | One packet/byte counter pair per classification per CPU |
| `rate_config` | Array, one entry | Packets/second written by userspace before attachment; zero disables limiting |
| `rate_state` | Array, one entry | Shared window start, accepted count, and BPF spinlock |

All array entries exist from creation. `BPF_F_RDONLY_PROG` prevents the BPF
program from changing configuration, while permitting the loader to set it.
Restart the loader to change the rate; each run creates fresh counters/state.

The statistics map is per-CPU to avoid sharing its hot counters. The rate
window is deliberately not per-CPU: otherwise each CPU could spend a separate
budget and multiply the effective aggregate limit.

### A shared fixed-window limiter

With a rate of 10, the first selected packet starts a one-second window. At
most ten selected packets are passed in that window. After it expires, the
next selected packet starts a new window. There is no timer callback and no
quota carried over from idle windows.

A BPF spinlock protects the window check and increment together. Read the
clock before acquiring it; other helper/function calls are forbidden while
holding this lock. Timestamps can arrive at the lock out of order across CPUs,
so compare against the start before subtracting to avoid unsigned underflow.

Fixed windows permit bursts, including up to twice the configured rate across
a boundary in a shorter interval. This is not a smoothly paced token bucket or
a strict limit over every possible sliding one-second interval. A shared lock
also has contention costs; the goal is clear aggregate semantics, not a claim
of production-scale packet throughput.

### Counters and lifetime

Each packet reaching this program contributes to one classification. Bytes are
the frame bytes visible to XDP, including Ethernet headers but not a promised
physical-wire/FCS byte count. Snapshots are cumulative, approximate reads across
CPUs and categories. No per-packet event stream or ring buffer is required.

The loader uses explicit XDP attachment instead of skeleton auto-attach so it
can request generic mode and refuse replacement. Normal shutdown conditionally
detaches only its own program using the expected old program FD.

**Unlike the previous tracepoint attachments, this rtnetlink XDP attachment can
survive process death.** Closing the skeleton alone does not remove it. Use
Ctrl+C/SIGTERM, not `kill -9`; after abnormal termination remove only the lab
links you created as described below.

## Files and reading order

| File | Responsibility |
|---|---|
| `xdp_guard.h` | Lab constants, classifications, and shared counter layout |
| `xdp_guard.bpf.c` | Maps, bounds-checked parsing, shared rate window, XDP actions |
| `xdp_guard.c` | Arguments, veth verification, configuration, attach/detach, statistics |
| `Makefile` | Compiles BPF, generates skeleton, and links the loader |

Start with the shared header, then BPF `classify_packet()`,
`limit_selected_packet()`, and `record_result()`. Finally read userspace
`find_lab_interface()` and `main()`. All handwritten functions have XML-style
documentation.

This project uses Linux UAPI packet headers, not internal kernel structures.
It does not generate `vmlinux.h` or require CO-RE field relocations. Clang still
emits the object's BTF map/type metadata, including the required spinlock layout.

## Build and create the isolated lab

Use the Linux VM, not a shared production host. Required tools are GNU Make, a
C compiler, Clang with a BPF backend, libbpf development files (0.7 or later),
`pkg-config`, `bpftool`, Linux UAPI headers, `ip` from iproute2, and Python 3 for
the exercises. Use the modern Ubuntu kernel from the earlier projects, with
generic XDP and BPF spinlock support.

Build as your normal user from this project directory:

```bash
make
```

Create a new lab. Each command is chained so a name collision stops setup
rather than reconfiguring an existing object. If a command fails, inspect the
partial setup; do not delete objects you did not create.

```bash
sudo ip netns add p5-net &&
sudo ip link add p5-host type veth peer name p5-peer &&
sudo ip link set p5-peer netns p5-net &&
sudo ip addr add 192.0.2.1/30 dev p5-host &&
sudo ip link set p5-host up &&
sudo ip -n p5-net addr add 192.0.2.2/30 dev p5-peer &&
sudo ip -n p5-net link set p5-peer up &&
sudo ip -n p5-net link set lo up
```

Inspect only the lab interfaces:

```bash
ip -details link show dev p5-host
sudo ip -n p5-net addr show dev p5-peer
```

### Phase 1: pass-only classification

Terminal 1:

```bash
sudo ./build/xdp_guard
```

It reports PASS-ONLY mode and prints cumulative counters once per second.
Explicit rate `0` has the same behavior.

In Terminal 2, send 100 selected and 100 nonselected UDP packets. The script
temporarily binds both destination ports to avoid ICMP port-unreachable
responses; it is not an application-throughput test.

```bash
sudo python3 - <<'PY'
import socket
import subprocess

sender = """
import socket
with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
    for port in (9090, 9091):
        for _ in range(100):
            client.sendto(b"project-five", ("192.0.2.1", port))
print("Sent 100 packets to each UDP port.")
"""

with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as selected, \
     socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as other:
    selected.bind(("192.0.2.1", 9090))
    other.bind(("192.0.2.1", 9091))
    subprocess.run(
        ["ip", "netns", "exec", "p5-net", "python3", "-"],
        input=sender, text=True, check=True, timeout=10,
    )
PY
```

Expect `PASS selected UDP` and `PASS other IPv4 UDP` to increase by 100 each,
with zero rate drops. ARP may also increase. Passing XDP does not guarantee
application delivery; the exercise does not drain the bound UDP sockets.

### Phase 2: enable limiting explicitly

Stop Terminal 1 with Ctrl+C and confirm it reports detachment. Restart:

```bash
sudo ./build/xdp_guard 10
```

Repeat the same Terminal 2 script. If the selected burst arrives within its
first one-second window, expect 10 selected passes and 90 rate drops.
Nonselected port 9091 still passes all 100 packets. A slow/descheduled sender
can span windows, so the exact split depends on when packets arrive.

This is a receive-side decision on `p5-host`: `sendto` succeeding does not mean
XDP passed the packet. Use the XDP counters to see the action.

### Phase 3: check a parser boundary

With either mode running, send one Ethernet frame whose IPv4 header is
truncated. This stays on the isolated veth pair:

```bash
sudo ip netns exec p5-net python3 - <<'PY'
import socket

with socket.socket(socket.AF_PACKET, socket.SOCK_RAW) as sender:
    sender.bind(("p5-peer", 0))
    frame = b"\xff" * 6 + b"\x02\x00\x00\x00\x00\x02" + b"\x08\x00" + b"\x45"
    sender.send(frame)
PY
```

Expect `PASS malformed` to increase without an out-of-bounds read or rate drop.
Linux can discard the malformed packet after XDP passes it.

## Stop and clean up

Press Ctrl+C in Terminal 1. Confirm `Detached our XDP program.` Then inspect:

```bash
ip -details link show dev p5-host
```

Remove only the lab pair and namespace you created. Deleting one veth endpoint
also deletes its peer, and deleting the lab link removes any surviving XDP
attachment on it:

```bash
sudo ip link del p5-host &&
sudo ip netns del p5-net
```

If setup was partial, inspect `ip link show` and `sudo ip netns list` first;
remove only the named objects that were successfully created for this lab.
Never use an unconditional XDP-off command against another interface or an
unknown replacement program.

Clean build outputs separately:

```bash
make clean
```

## Deliberate limits

- Fixed lab interface, ingress only, and generic XDP for portability.
- Only untagged, nonfragmented IPv4 UDP destination port 9090 is limited.
- IPv6, VLANs, fragments, unsupported protocols, and malformed parsed headers
  are not enforced. Header checksums are not validated here.
- ARP and other traffic are passed; this is not a general firewall.
- Shared fixed-window budget, not per-flow/source fairness or smooth pacing.
- Restart to change the rate; no live policy service or persistent pins.
- An internal invariant failure aborts the packet and emits a diagnostic trace
  message. `ABORT internal error` should remain zero; a statistics-map lookup
  failure itself cannot be counted in that map.
- VM counters demonstrate behavior, not physical-NIC latency or line rate.

## Completion checkpoint

Explain why XDP return values matter, how packet bounds differ from tracepoint
context reads, why network byte order matters, why the limiter uses shared
state while counters are per-CPU, what may execute while holding a BPF lock,
why a fixed window permits bursts, and why explicit XDP attachment needs
explicit, ownership-checked detachment.
