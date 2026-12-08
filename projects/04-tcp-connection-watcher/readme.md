# Project 4: TCP connection watcher

## Goal

Stream structured events for active IPv4 and IPv6 TCP opens. Observe a socket
entering `SYN_SENT`, its handshake completing, and its later closure; distinguish
closure before establishment from closure afterward.

Unlike Project 3's cumulative histogram, this project sends individual records
to userspace through a BPF ring buffer.

This is deliberately not a complete log of every `connect()` invocation:
attempts rejected before `SYN_SENT` are outside the observation boundary.

## Data flow

```text
sock:inet_sock_set_state
          |
          +-- SYN_SENT --> capture initiating TGID/TID, comm, start time
          |                       |
          |                       v
          |              shared connections hash
          |              key: kernel socket address
          |              value: origin + established flag
          |                       |
          +-- ESTABLISHED --------+--> CONNECTED
          |                       |
          +-- CLOSE --------------+--> FAILED or CLOSED, delete hash entry
                                  |
                                  v
                         emit ATTEMPT / outcome
                                  |
                                  v
                      shared ring buffer (1 MiB)
                                  |
                                  v
                      libbpf invokes handle_event()
                                  |
                                  v
                    format numeric endpoints, print

Reservation/tracking failures --> per-CPU diagnostics --> print every 5 seconds
```

## Event meanings

| Event | Meaning |
|---|---|
| `ATTEMPT` | Observed an active TCP open reaching `SYN_SENT` |
| `CONNECTED` | The tracked socket reached `ESTABLISHED` |
| `FAILED` | The tracked socket reached `TCP_CLOSE` without observed establishment |
| `CLOSED` | The tracked full socket reached `TCP_CLOSE` after establishment |

`FAILED` can mean refusal, timeout, or cancellation; this tracepoint does not
provide an errno. `CLOSED` does not distinguish an orderly FIN exchange from a
reset, and does not measure how long a separate TIME_WAIT object remains.

`AGE(ms)` is elapsed monotonic time since the observed `SYN_SENT`, not CPU time
or time since the previous printed event. For `CONNECTED` it approximates the
observed handshake interval; for `CLOSED` it spans the tracked socket lifetime.

Endpoints come from each transition's tracepoint data. At `SYN_SENT`, the source
port or address may not yet be selected; later events can show the completed
binding. IPv6 endpoints use brackets, for example `[::1]:12345`.

## What is new?

### Structured ring-buffer delivery

`events` is a `BPF_MAP_TYPE_RINGBUF`. Its `max_entries` is the buffer capacity
in bytes, not a number of records. All CPUs publish into one shared ring.

The kernel program:

1. Calls `bpf_ringbuf_reserve` for one `struct tcp_event`.
2. Initializes and fills the reserved memory.
3. Calls `bpf_ringbuf_submit` to publish the record.

Every successful reservation must eventually be submitted or discarded. A
failed reservation increments `ring_drops`. Address fields are copied with
checked `bpf_core_read` calls: these use the kernel's safe-read helper and avoid
compiler-generated dereferences of adjusted tracepoint-context pointers, which
the verifier can reject. If an address read fails, the reserved record is
discarded, `ring_drops` increases, and a diagnostic trace message reports the
read error. The program never blocks a TCP operation waiting for the consumer.

Userspace creates a consumer with `ring_buffer__new` and calls
`ring_buffer__poll`. libbpf manages the mapped ring and invokes `handle_event`
for records. The callback borrows the record; it must not free it or retain its
pointer after returning.

The stream preserves reservation order, not an independently sorted timestamp
order across CPUs. No trace-pipe reader is needed for normal output.

### Attribute asynchronous events to their origin

Handshake completion and closure can happen in another thread or softirq
context. Calling `bpf_get_current_pid_tgid` at those transitions would not
reliably identify the initiating application.

Instead, save the initiating context at `SYN_SENT` and look it up by socket
address later. The hash is shared across CPUs because a connection can move
between execution contexts. The kernel address stays inside the BPF map and
is never exported in events.

The saved task is an observation of the initiating context, not a continually
updated socket owner. Names can change, processes can exit, sockets can be
shared, and kernel-generated connections need not have an ordinary application
owner. TGID/TID use kernel IDs, which can differ from container-visible IDs.

### Bounded state and loss accounting

The hash holds up to 8,192 tracked sockets. Entries remain until `TCP_CLOSE`;
long-lived connections consume capacity. This is not an LRU map: active
connections are not silently evicted to make room.

| Diagnostic | Meaning |
|---|---|
| Ring drops | Could not reserve a record, or discarded it after an address-read failure; counts missing events, not connections |
| Tracking failures | Could not store connection origin/state; later outcomes can be missing |
| Cleanup failures | Could not delete a completed connection entry |
| Comm failures | Could not obtain the initiating task's name |

Diagnostics are cumulative per-CPU counters, summed in userspace every five
seconds and on normal shutdown. Live reads are not atomic snapshots.

A dropped event does not prevent state tracking or cleanup. Therefore a
`CONNECTED` or `CLOSED` record may appear even if its earlier record was lost.
Conversely, an `ATTEMPT` can be delivered despite a tracking insertion failure.

Accepted sockets and sockets already active at attachment are ignored: without
an observed `SYN_SENT`, the tool cannot supply their initiating context.

## Files and reading order

| File | Responsibility |
|---|---|
| `tcp_watch.h` | Shared event schema, capacities, and diagnostics |
| `tcp_watch.bpf.c` | Maps, TCP state tracking, ring-buffer publication |
| `tcp_watch.c` | Skeleton lifecycle, callback, endpoint formatting, diagnostics |
| `Makefile` | Generates kernel types, compiles BPF, generates skeleton, links loader |

Read `tcp_watch.h`, then BPF `watch_tcp_state()` and `emit_event()`. Next read
userspace `handle_event()` and finally `main()`. All handwritten functions
have XML-style documentation.

As in Project 3, generated `vmlinux.h` types carry CO-RE annotations so libbpf
can relocate tracepoint field accesses. Generated headers are system includes
for BPF compilation; handwritten code remains under `-Wall -Wextra -Werror`.

## Build and run

Use an isolated Linux VM, not a shared production kernel. You need the Project 3
toolchain: a C compiler, Clang with a BPF backend, Make, `pkg-config`, libbpf
development files, Linux UAPI headers, and `bpftool`. BPF ring buffers require
Linux 5.8 or later; readable kernel BTF and the socket tracepoint are also
required.

Check the kernel facilities:

```bash
test -r /sys/kernel/btf/vmlinux && echo "Kernel BTF is readable"
sudo cat /sys/kernel/tracing/events/sock/inet_sock_set_state/format
```

On systems exposing tracefs under debugfs, the event path may instead begin
with `/sys/kernel/debug/tracing/events/`.

From this project directory, build as your normal user. Only the tracer needs
elevated privileges:

```bash
make &&
sudo ./build/tcp_watch
```

No events while idle is normal. Existing SSH sessions and listening sockets
will not produce a new active-open event merely because the tool starts.
Diagnostics go to standard error; event rows go to standard output.

### Exercise IPv4/IPv6 success and refusal

Keep the tracer running. In a second terminal in the same VM, run this bounded
loopback exercise. It requires IPv6 loopback support and uses only standard
Python libraries; it does not contact the internet or modify services.

```bash
python3 - <<'PY'
import errno
import os
import socket

print("Initiating TGID:", os.getpid(), flush=True)

for family, host in ((socket.AF_INET, "127.0.0.1"), (socket.AF_INET6, "::1")):
    with socket.socket(family, socket.SOCK_STREAM) as listener:
        listener.settimeout(3)
        listener.bind((host, 0))
        listener.listen(1)
        with socket.socket(family, socket.SOCK_STREAM) as client:
            client.settimeout(3)
            client.connect(listener.getsockname())
            peer, _ = listener.accept()
            with peer:
                peer.settimeout(3)
                client.sendall(b"x")
                assert peer.recv(1) == b"x"
                peer.sendall(b"y")
                assert client.recv(1) == b"y"
    print("Successful exchange:", host)

    # Keep a TCP port bound but not listening, avoiding a free-port reuse race.
    with socket.socket(family, socket.SOCK_STREAM) as reserved:
        reserved.bind((host, 0))
        with socket.socket(family, socket.SOCK_STREAM) as client:
            client.settimeout(3)
            try:
                client.connect(reserved.getsockname())
            except OSError as error:
                if error.errno != errno.ECONNREFUSED:
                    raise
                print("Expected refusal:", host)
            else:
                raise RuntimeError("Expected the non-listening port to refuse")
PY
```

For each family, look for `ATTEMPT -> CONNECTED -> CLOSED` on the successful
client socket, and `ATTEMPT -> FAILED` for the refused connection. The accepted
server side is intentionally not tracked. Other system connections can
interleave; use TGID and endpoints to identify the exercise.

Wait for a diagnostic report, then press Ctrl+C in the tracer terminal. Normal
shutdown detaches the producer, drains committed events, prints final
diagnostics, and releases unpinned maps and the consumer. Restarting resets
tracking and counters.

```bash
make clean
```

## Deliberate limits

- Only active opens observed at `SYN_SENT`, not incoming accepts or every
  `connect()` attempt. Invalid descriptors/addresses and other early failures
  can occur without a matching state transition.
- Only sockets whose tracepoint protocol is TCP and family is IPv4/IPv6.
- No errno, command-line arguments, DNS names, payloads, byte counts,
  retransmission metrics, or connection-policy enforcement.
- No retroactive discovery of connections established before attachment.
- Missing events or tracking failures mean this is not a complete audit trail.
- Process names are limited to the kernel's 16-byte task-name buffer.
- Addresses are the socket's view at the tracepoint, not necessarily
  post-NAT wire addresses; IPv6 scope IDs and network-namespace IDs are not
  exported.

The BPF source is dual MIT/GPL-2.0-only for its diagnostic printing helper.
Userspace retains the repository's MIT license.

## Completion checkpoint

Explain the difference between state observations and syscall returns, why
`EINPROGRESS` from nonblocking `connect()` is not proof of handshake completion,
why origin attribution must be saved, how ring reservation/submit/consumption
works, what an event pointer's lifetime is, and why dropped events and failed
tracking need separate counters.

Tracepoint definition reference:
[Linux inet_sock_set_state](https://github.com/torvalds/linux/blob/v6.8/include/trace/events/sock.h).
