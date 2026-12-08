#!/usr/bin/env python3
"""<summary>Small UDP backends and end-to-end NAT/affinity/health probes for Project 10.</summary>"""

import argparse
import secrets
import socket
import sys

VIP = ("198.18.0.100", 9090)
BACKENDS = {"A": "198.18.1.2", "B": "198.18.2.2"}


def serve_backend(label):
    """<summary>Echo small datagrams with a backend label from the namespace's service IP.</summary>"""
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as server:
        server.bind((BACKENDS[label], 9090))
        print(f"Backend {label} listening on {BACKENDS[label]}:9090; Ctrl+C stops.", flush=True)
        while True:
            payload, client = server.recvfrom(513)
            if len(payload) > 512:
                print("Rejected payload larger than 512 bytes.", file=sys.stderr)
                continue
            server.sendto(label.encode("ascii") + b":" + payload, client)


def exercise_client(arguments, previous=None):
    """<summary>Verify payloads, the VIP return endpoint, affinity, and explicitly expected DOWN drops.</summary>
    <returns>Per-source-port backend assignments, retaining known labels for expected drop probes.</returns>
    """
    assignments = {}
    nonce = secrets.token_hex(8)
    for index in range(arguments.flows):
        port = arguments.base_port + index
        expected = None if previous is None else previous[port]
        should_drop = previous is not None and arguments.down_after == expected
        with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as client:
            client.bind(("198.18.0.2", port))
            client.settimeout(2)
            for sequence in range(1 if should_drop else arguments.messages):
                payload = f"{nonce}/{index}/{sequence}".encode("ascii")
                client.sendto(payload, VIP)
                try:
                    reply, endpoint = client.recvfrom(1024)
                except socket.timeout as error:
                    if should_drop:
                        if not arguments.quiet:
                            print(f"port {port}: verified drop for pinned backend {expected}")
                        continue
                    raise RuntimeError(f"port {port}: timed out waiting for VIP reply") from error
                if should_drop:
                    raise RuntimeError(f"port {port}: DOWN flow unexpectedly received a reply")
                if endpoint != VIP:
                    raise RuntimeError(f"Reverse NAT failed: reply came from {endpoint}, not {VIP}")
                if len(reply) < 2 or reply[:2] not in (b"A:", b"B:") or reply[2:] != payload:
                    raise RuntimeError(f"port {port}: invalid backend label or echoed payload")
                actual = reply[:1].decode("ascii")
                if expected is not None and actual != expected:
                    raise RuntimeError(f"port {port}: affinity changed {expected} -> {actual}")
                if arguments.expect != "either" and actual != arguments.expect:
                    raise RuntimeError(f"Expected {arguments.expect}, received {actual}")
                expected = actual
        assignments[port] = expected
        if not arguments.quiet and not should_drop:
            print(f"port {port}: {expected}, verified {arguments.messages} replies from VIP")
    print(f"Validated {len(assignments)} flows" + (" after control change." if previous else "."))
    return assignments


def main():
    """<summary>Run a backend or a bounded client probe; unexpected loss/translation changes fail loudly.</summary>"""
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    server = commands.add_parser("backend")
    server.add_argument("label", choices=("A", "B"))
    client = commands.add_parser("client")
    client.add_argument("--base-port", type=int, default=40000)
    client.add_argument("--flows", type=int, default=8)
    client.add_argument("--messages", type=int, default=3)
    client.add_argument("--expect", choices=("either", "A", "B"), default="either")
    client.add_argument("--pause", action="store_true", help="Repeat the same tuples after a manual state change")
    client.add_argument("--down-after", choices=("A", "B"), help="After pause, expect this backend's pinned flows to drop")
    client.add_argument("--quiet", action="store_true")
    arguments = parser.parse_args()
    if arguments.command == "client":
        if (arguments.flows < 1 or arguments.messages < 1 or arguments.base_port < 1024
                or arguments.base_port + arguments.flows - 1 > 65535):
            parser.error("Choose positive counts and a source-port range within 1024..65535")
        if arguments.down_after and arguments.flows < 2:
            parser.error("--down-after requires at least two flows to verify surviving traffic too")
    try:
        if arguments.command == "backend":
            serve_backend(arguments.label)
        else:
            baseline = exercise_client(arguments)
            if arguments.pause or arguments.down_after:
                if arguments.down_after and set(baseline.values()) != {"A", "B"}:
                    raise RuntimeError("DOWN test needs both backends UP and represented in the baseline")
                input("Change state in the load-balancer terminal, then press Enter here: ")
                exercise_client(arguments, baseline)
    except KeyboardInterrupt:
        print("Stopped.", file=sys.stderr)
        return 0 if arguments.command == "backend" else 130
    except (OSError, RuntimeError, EOFError) as error:
        print(f"Traffic check failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
