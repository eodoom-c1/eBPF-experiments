#!/usr/bin/env python3
"""<summary>Create/remove only the marked Project 10 namespace/veth topology.</summary>"""

import argparse
import ipaddress
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys

MARKER = "ebpf-project10"
PORTS = (
    ("p10-client", "p10-front", "198.18.0.1/24", "198.18.0.2/24", "02:10:00:00:00:01"),
    ("p10-a", "p10-a", "198.18.1.1/24", "198.18.1.2/24", "02:10:00:01:00:01"),
    ("p10-b", "p10-b", "198.18.2.1/24", "198.18.2.2/24", "02:10:00:02:00:01"),
)


def run(arguments):
    """<summary>Run an exact argument vector and preserve failures for explicit reporting.</summary>"""
    return subprocess.run(arguments, text=True, capture_output=True, check=True).stdout


def namespace_names():
    """<summary>Read namespace names once without executing commands in unrelated namespaces.</summary>"""
    return {line.split()[0] for line in run(["ip", "netns", "list"]).splitlines() if line}


def disable_offloads(prefix, interface):
    """<summary>Disable and verify checksum/segmentation aggregation on a newly created lab link.</summary>"""
    run(prefix + ["ethtool", "-K", interface, "tx", "off", "gro", "off", "gso", "off", "tso", "off"])
    features = run(prefix + ["ethtool", "-k", interface])
    for feature in (
        "tx-checksumming", "generic-receive-offload",
        "generic-segmentation-offload", "tcp-segmentation-offload",
    ):
        if not re.search(rf"^{feature}:\s+off(?:\s|$)", features, flags=re.MULTILINE):
            raise RuntimeError(f"Required feature did not turn off: {interface}: {feature}")


def rollback(namespaces, links):
    """<summary>Undo only objects this setup invocation successfully created; report rollback errors.</summary>"""
    for arguments in (
        [["ip", "link", "del", name] for name in reversed(links)]
        + [["ip", "netns", "del", name] for name in reversed(namespaces)]
    ):
        try:
            run(arguments)
        except (OSError, subprocess.CalledProcessError) as error:
            print(f"Rollback failed for {arguments}: {error}", file=sys.stderr)
            if isinstance(error, subprocess.CalledProcessError) and error.stderr:
                print(error.stderr.strip(), file=sys.stderr)


def setup():
    """<summary>Preflight names/routes, then create an isolated three-arm lab with no forwarding sysctls.</summary>"""
    existing = namespace_names()
    for namespace, host, _, _, _ in PORTS:
        if namespace in existing or Path(f"/sys/class/net/{host}").exists():
            raise RuntimeError(f"Lab name already exists: {namespace}/{host}; nothing was changed")
    networks = [ipaddress.ip_network(port[2], strict=False) for port in PORTS]
    for route in json.loads(run(["ip", "-j", "-4", "route", "show", "table", "all"])):
        destination = route.get("dst", "default")
        if destination == "default":
            continue
        network = ipaddress.ip_network(destination, strict=False)
        if network.prefixlen == 0:
            continue
        if any(network.overlaps(lab_network) for lab_network in networks):
            raise RuntimeError(f"Existing route overlaps lab address space: {destination}")

    namespaces = []
    links = []
    complete = False
    try:
        for namespace, host, host_address, peer_address, host_mac in PORTS:
            run(["ip", "netns", "add", namespace])
            namespaces.append(namespace)
            # The temporary peer name is intentionally unique and preflighted.
            peer = host + "-peer"
            run(["ip", "link", "add", host, "address", host_mac,
                 "type", "veth", "peer", "name", peer])
            links.append(host)
            run(["ip", "link", "set", host, "alias", MARKER])
            run(["ip", "link", "set", peer, "netns", namespace])
            run(["ip", "-n", namespace, "link", "set", peer, "name", "eth0"])
            peer_mac = host_mac[:-2] + "02"
            run(["ip", "-n", namespace, "link", "set", "eth0",
                 "address", peer_mac, "alias", MARKER])
            run(["ip", "link", "set", host, "mtu", "1500"])
            run(["ip", "-n", namespace, "link", "set", "eth0", "mtu", "1500"])
            disable_offloads([], host)
            disable_offloads(["ip", "netns", "exec", namespace], "eth0")
            run(["ip", "address", "add", host_address, "dev", host])
            run(["ip", "-n", namespace, "address", "add", peer_address, "dev", "eth0"])
            run(["ip", "-n", namespace, "link", "set", "lo", "up"])
            run(["ip", "link", "set", host, "up"])
            run(["ip", "-n", namespace, "link", "set", "eth0", "up"])
            gateway = host_address.split("/")[0]
            run(["ip", "-n", namespace, "route", "add", "default", "via", gateway])
        run(["ip", "address", "add", "198.18.0.100/32", "dev", "p10-front"])
        complete = True
    finally:
        if not complete:
            rollback(namespaces, links)
    print("Created marked Project 10 lab. No host forwarding or firewall settings changed.")


def validate_link(link, mac):
    """<summary>Refuse cleanup of a link that does not match the lab's alias, MAC, and veth type.</summary>"""
    if (link.get("ifalias") != MARKER or link.get("address", "").lower() != mac
            or link.get("linkinfo", {}).get("info_kind") != "veth"):
        raise RuntimeError(f"Refusing unrecognized link: {link.get('ifname')}")


def cleanup():
    """<summary>Validate all present resources before deleting named lab links and empty namespaces.</summary>"""
    existing = namespace_names()
    links = []
    namespaces = []
    for namespace, host, _, _, host_mac in PORTS:
        if Path(f"/sys/class/net/{host}").exists():
            details = json.loads(run(["ip", "-j", "-details", "link", "show", "dev", host]))
            validate_link(details[0], host_mac)
            links.append(host)
        if namespace in existing:
            details = json.loads(run(["ip", "-n", namespace, "-j", "-details", "link", "show"]))
            if {link["ifname"] for link in details} != {"lo", "eth0"}:
                raise RuntimeError(f"Unexpected interfaces in {namespace}; inspect it manually")
            peer = next(link for link in details if link["ifname"] == "eth0")
            validate_link(peer, host_mac[:-2] + "02")
            pids = run(["ip", "netns", "pids", namespace]).strip()
            if pids:
                raise RuntimeError(f"Stop processes in {namespace} first (PIDs: {pids})")
            namespaces.append(namespace)
    for link in links:
        run(["ip", "link", "del", link])
    for namespace in namespaces:
        run(["ip", "netns", "del", namespace])
    print("Removed validated Project 10 resources. No processes were killed.")


def main():
    """<summary>Run an explicitly requested setup/cleanup action or report its concrete failure.</summary>"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("action", choices=("setup", "cleanup"))
    arguments = parser.parse_args()
    try:
        if os.geteuid() != 0:
            raise RuntimeError("Run lab setup/cleanup with sudo")
        for executable in ("ip", "ethtool"):
            if shutil.which(executable) is None:
                raise RuntimeError(f"Missing {executable}; install iproute2 and ethtool")
        if arguments.action == "setup":
            # Check temporary names too, before creating anything.
            for _, host, _, _, _ in PORTS:
                if Path(f"/sys/class/net/{host}-peer").exists():
                    raise RuntimeError(f"Temporary peer name already exists: {host}-peer")
            setup()
        else:
            cleanup()
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        print(f"Lab {arguments.action} failed: {error}", file=sys.stderr)
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            print(error.stderr.strip(), file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
