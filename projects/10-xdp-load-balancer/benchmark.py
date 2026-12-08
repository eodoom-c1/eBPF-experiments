#!/usr/bin/env python3
"""<summary>Compare an NGINX UDP proxy application with native and generic veth XDP on one Linux VM.</summary>"""

import argparse
from collections import Counter
import csv
import hashlib
import json
import math
import os
from pathlib import Path
import platform
import re
import shutil
import statistics
import subprocess
import sys
import time
import uuid

from lab import MARKER, PORTS, disable_offloads

ROOT = Path(__file__).resolve().parent
DOCKER = ["docker", "--host", "unix:///var/run/docker.sock"]
LABEL = "ebpf.project10.benchmark"
MODES = ("nginx", "xdp-native", "xdp")
NGINX_CONFIG = "/etc/nginx/p10-benchmark.conf"
COUNT_FIELDS = (
    "sent", "received", "duplicates", "invalid",
    "tx_drops", "missed_schedule", "rtt_sum_ns", "rtt_overflow",
)


def run(arguments):
    """<summary>Run an exact command; retain stderr and fail on nonzero exit.</summary>"""
    return subprocess.run(arguments, text=True, capture_output=True, check=True, timeout=60).stdout


def save(path, value):
    """<summary>Persist a complete JSON artifact before proceeding to another trial.</summary>"""
    path.write_text(json.dumps(value, indent=2) + "\n", encoding="utf-8")


def cpu_mask(cpus):
    """<summary>Encode arbitrary logical CPU IDs in the kernel's comma-separated hex mask.</summary>"""
    value = format(sum(1 << cpu for cpu in set(cpus)), "x")
    groups = []
    while value:
        groups.append(value[-8:])
        value = value[:-8]
    return ",".join(reversed(groups))


def quantile(histogram, overflow, percent):
    """<summary>Return a nearest-rank microsecond exclusive upper bound, or None above one second.</summary>"""
    count = sum(histogram.values()) + overflow
    if count == 0:
        return None
    rank = (count * percent + 99) // 100
    cumulative = 0
    for bucket, weight in sorted(histogram.items()):
        cumulative += weight
        if cumulative >= rank:
            return bucket + 1
    return None


def aggregate(workers, duration):
    """<summary>Merge raw worker counts/histograms; never average independently calculated percentiles.</summary>"""
    counts = {field: sum(worker[field] for worker in workers) for field in COUNT_FIELDS}
    histogram = Counter()
    for worker in workers:
        histogram.update({int(bucket): count for bucket, count in worker["histogram_us"].items()})
    received = counts["received"]
    sent = counts["sent"]
    if received > sent or sum(histogram.values()) + counts["rtt_overflow"] != received:
        raise RuntimeError("Inconsistent native generator counts/histogram")
    return {
        **counts,
        "offered_rps": sent / duration,
        "delivered_rps": received / duration,
        "loss_pct": 100 * (sent - received) / sent if sent else None,
        "mean_rtt_us": counts["rtt_sum_ns"] / received / 1000 if received else None,
        **{f"p{percent}_upper_us": quantile(histogram, counts["rtt_overflow"], percent)
           for percent in (50, 95, 99)},
    }


def read_cpu():
    """<summary>Read VM-wide CPU accounting, including kernel/softirq work outside container cgroups.</summary>"""
    values = {}
    for line in Path("/proc/stat").read_text().splitlines():
        fields = line.split()
        if fields and re.fullmatch(r"cpu\d*", fields[0]):
            values[fields[0]] = [int(value) for value in fields[1:]]
    return time.monotonic_ns(), values


def read_kernel_activity(cpus):
    """<summary>Read VM context switches and selected-CPU network/scheduler softirq invocation counts.</summary>"""
    context = [line.split() for line in Path("/proc/stat").read_text().splitlines()
               if line.startswith("ctxt ")]
    lines = Path("/proc/softirqs").read_text().splitlines()
    if len(context) != 1 or len(context[0]) != 2 or not lines:
        raise RuntimeError("Missing or malformed host context-switch/softirq counters")
    header = lines[0].split()
    if not all(f"CPU{cpu}" in header for cpu in cpus):
        raise RuntimeError("Selected CPUs missing from /proc/softirqs")
    indices = [header.index(f"CPU{cpu}") for cpu in cpus]
    rows = {}
    for line in lines[1:]:
        name, _, values = line.partition(":")
        rows[name.strip()] = values.split()
    counters = {"context_switches_vm": int(context[0][1])}
    for name in ("NET_RX", "NET_TX", "SCHED"):
        if name not in rows or len(rows[name]) != len(header):
            raise RuntimeError(f"Missing or malformed /proc/softirqs row: {name}")
        counters[f"softirq_{name}_selected"] = sum(int(rows[name][index]) for index in indices)
    return counters


def kernel_activity_delta(before, after):
    """<summary>Retain raw event-count deltas and reject changed/reset host accounting.</summary>"""
    if before.keys() != after.keys():
        raise RuntimeError("Host kernel activity counters changed during trial")
    delta = {key: after[key] - value for key, value in before.items()}
    if any(value < 0 for value in delta.values()):
        raise RuntimeError("Host kernel activity counters reset during trial")
    return delta


def cpu_cost(before, after, cpus, ticks):
    """<summary>Exclude idle, iowait and steal from busy time; guest fields are already included in user/nice.</summary>"""
    elapsed = (after[0] - before[0]) / 1e9
    if elapsed <= 0 or ticks <= 0:
        raise RuntimeError("Invalid host CPU sample interval")
    rows = {}
    for name in ["cpu"] + [f"cpu{cpu}" for cpu in cpus]:
        delta = [right - left for left, right in zip(before[1][name], after[1][name])]
        if len(delta) < 8 or any(value < 0 for value in delta):
            raise RuntimeError(f"CPU accounting changed/reset during trial: {name}")
        values = {
            "user_s": (delta[0] + delta[1]) / ticks,
            "system_s": delta[2] / ticks,
            "irq_s": delta[5] / ticks,
            "softirq_s": delta[6] / ticks,
            "steal_s": delta[7] / ticks,
        }
        busy = sum(values[field] for field in ("user_s", "system_s", "irq_s", "softirq_s"))
        rows[name] = {**values, "busy_s": busy, "busy_pct": 100 * busy / elapsed,
                      "steal_pct": 100 * values["steal_s"] / elapsed}
    selected = sum(rows[f"cpu{cpu}"]["busy_s"] for cpu in cpus)
    return {"window_start_ns": before[0], "window_end_ns": after[0], "window_s": elapsed,
            "selected_busy_s": selected, "per_cpu": rows}


def write_cpu_profiles(output, recording):
    """<summary>Filter a host perf recording to each trial's CLOCK_MONOTONIC measurement window.</summary>"""
    trials = sorted(output.glob("r*-*/trial.json"))
    if not trials:
        raise ValueError(f"No trial.json files found under {output}")
    for path in trials:
        result = json.loads(path.read_text(encoding="utf-8"))
        cpu = result["cpu"]
        if "window_start_ns" not in cpu or "window_end_ns" not in cpu:
            raise ValueError(f"{path} lacks profile timestamps; rerun with the updated harness")
        start, end = cpu["window_start_ns"], cpu["window_end_ns"]
        if not isinstance(start, int) or not isinstance(end, int) or not 0 <= start < end:
            raise ValueError(f"Invalid measurement timestamps in {path}")
        window = ",".join(f"{stamp // 1_000_000_000}.{stamp % 1_000_000_000:09d}"
                          for stamp in (start, end))
        report = path.with_name("perf-kernel.txt")
        with report.open("w", encoding="utf-8") as stream:
            stream.write(f"# Measurement window: {window}; "
                         f"completed requests: {result['traffic']['received']}\n")
            stream.flush()
            try:
                subprocess.run([
                    "perf", "report", "--input", str(recording), "--stdio", "--no-children",
                    "--call-graph", "none", "--sort", "symbol", "--show-nr-samples",
                    "--show-total-period", "--percent-limit", "0", "--time", window,
                ], stdout=stream, stderr=subprocess.STDOUT, text=True, check=True, timeout=60)
            except subprocess.CalledProcessError as error:
                raise RuntimeError(f"perf report failed; inspect {report}") from error
        print(f"Kernel profile: {report}")


def udp_stats(text):
    """<summary>Parse the UDP header/value pair from a namespace's procfs SNMP counters.</summary>"""
    rows = [line.split()[1:] for line in text.splitlines() if line.startswith("Udp:")]
    if len(rows) != 2 or len(rows[0]) != len(rows[1]):
        raise RuntimeError("Missing or malformed /proc/net/snmp UDP counters")
    return dict(zip(rows[0], map(int, rows[1])))


def temporary_links(token):
    """<summary>Derive only this trial's three temporary host-side veth names.</summary>"""
    if not re.fullmatch(r"[0-9a-f]{32}", token):
        raise ValueError("Invalid benchmark ownership token")
    return [f"p10{token[:8]}{index}" for index in range(3)]


def cleanup(token):
    """<summary>Remove exact owned container IDs and any validated temporary host veth remnants.</summary>"""
    links = temporary_links(token)
    ids = run(DOCKER + ["ps", "-aq", "--no-trunc", "--filter", f"label={LABEL}={token}"]).split()
    if ids:
        inspected = json.loads(run(DOCKER + ["inspect", "--type", "container", *ids]))
        for item in inspected:
            if item["Config"]["Labels"].get(LABEL) != token or item["Id"] not in ids:
                raise RuntimeError("Cleanup refused a container without this trial's ownership label")
        run(DOCKER + ["rm", "--force", *ids])
    for index, name in enumerate(links):
        if not Path(f"/sys/class/net/{name}").exists():
            continue
        item = json.loads(run(["ip", "-j", "-details", "link", "show", "dev", name]))[0]
        if (item.get("ifalias") != f"p10-bench:{token}"
                or item.get("address") != PORTS[index][4]
                or item.get("linkinfo", {}).get("info_kind") != "veth"):
            raise RuntimeError(f"Cleanup refused unrecognized temporary link {name}")
        run(["ip", "link", "delete", "dev", name])


def cpu_roles(cpus):
    """<summary>Keep the LB on its own CPU, sharing endpoint CPUs only on small VMs.</summary>
    <param name="cpus">An ordered, validated list of 2..11 distinct allowed CPU IDs.</param>
    """
    if len(cpus) < 4:
        backend = cpus[2] if len(cpus) == 3 else cpus[0]
        return {"generator": [cpus[0]], "lb": [cpus[1]], "a": [backend], "b": [backend]}
    return {"generator": cpus[:-3], "lb": [cpus[-3]], "a": [cpus[-2]], "b": [cpus[-1]]}


class Trial:
    """<summary>Own four private containers and their veths for exactly one mode/rate/repetition.</summary>"""

    def __init__(self, arguments, mode, directory, cpus):
        """<summary>Persist the ownership token before the first resource-creating command.</summary>"""
        self.args = arguments
        self.mode = mode
        self.directory = directory
        self.cpus = cpus
        self.roles = cpu_roles(cpus)
        self.token = uuid.uuid4().hex
        self.containers = {}
        self.processes = []
        self.files = []
        self.loaders = []
        directory.mkdir()
        save(directory / "resources.json", {"token": self.token, "label": LABEL})

    def execute(self, role, *arguments):
        """<summary>Use root for owned network setup even when the proxy container runs unprivileged.</summary>"""
        return run(DOCKER + ["exec", "--user", "0", self.containers[role]["Id"], *arguments])

    def spawn(self, role, name, arguments):
        """<summary>Capture one owned Docker-exec helper's output without pipe-buffer deadlocks.</summary>"""
        path = self.directory / f"{name}.log"
        stream = path.open("w", encoding="utf-8")
        self.files.append(stream)
        process = subprocess.Popen(
            DOCKER + ["exec", "-i", self.containers[role]["Id"], *arguments],
            stdin=subprocess.PIPE, stdout=stream, stderr=subprocess.STDOUT, text=True,
        )
        self.processes.append(process)
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            if process.poll() is not None:
                raise RuntimeError(f"{name} exited before readiness; inspect {path}")
            if "READY" in path.read_text(encoding="utf-8").splitlines():
                return process, path
            time.sleep(0.05)
        raise RuntimeError(f"{name} never became ready; inspect {path}")

    def setup(self):
        """<summary>Create a Docker-bridge-free three-arm network; never change host routing/firewall/sysctls.</summary>"""
        roles = self.roles
        for role, cpus in roles.items():
            command = DOCKER + [
                "run", "--detach", "--network", "none", "--userns", "host",
                "--name", f"p10bench-{self.token[:12]}-{role}",
                "--label", f"{LABEL}={self.token}", "--cap-drop", "ALL", "--cap-add", "NET_ADMIN",
                "--cpuset-cpus", ",".join(map(str, cpus)), "--ulimit", "nofile=4096:4096",
            ]
            if (role == "lb" and self.mode != "nginx") or self.mode == "xdp-native":
                command += ["--cap-add", "BPF", "--security-opt", "seccomp=unconfined"]
            if role == "lb":
                command += ["--sysctl", "net.ipv4.ip_forward=0"]
                if self.mode != "nginx":
                    # The verifier requires PERFMON for packet-pointer subtraction.
                    command += ["--cap-add", "PERFMON"]
                else:
                    command += ["--user", "65534:65534"]
            command += [self.args.image]
            if role in ("a", "b"):
                command += ["bench_io", "server"]
            elif role == "lb" and self.mode == "nginx":
                command += ["nginx", "-c", NGINX_CONFIG, "-e", "stderr", "-g", "daemon off;"]
            identifier = run(command).strip()
            self.containers[role] = json.loads(
                run(DOCKER + ["inspect", "--type", "container", identifier]))[0]
            save(self.directory / "containers.json",
                 {key: value["Id"] for key, value in self.containers.items()})
            if not self.containers[role]["State"]["Running"]:
                raise RuntimeError(f"Container {role} exited during startup")
            if role == "generator" and not (self.directory.parent / "image-runtime.json").exists():
                save(self.directory.parent / "image-runtime.json", {
                    "image_id": self.args.image,
                    "binary_sha256": self.execute(
                        role, "sha256sum", "/usr/local/bin/xdp_lb", "/usr/local/bin/bench_io",
                        "/usr/sbin/nginx"),
                    "runtime_packages": self.execute(
                        role, "dpkg-query", "-W", "libc6", "libbpf1", "iproute2",
                        "ethtool", "nginx", "libnginx-mod-stream", "util-linux"),
                })

        link_settings = []
        for index, ((_, name, host_ip, peer_ip, mac), role) in enumerate(
                zip(PORTS, ("generator", "a", "b"))):
            temporary = temporary_links(self.token)[index]
            if Path(f"/sys/class/net/{temporary}").exists() or Path(f"/sys/class/net/{temporary}p").exists():
                raise RuntimeError(f"Temporary veth name already exists: {temporary}")
            run(["ip", "link", "add", temporary, "address", mac, "alias", f"p10-bench:{self.token}",
                 "numrxqueues", "1", "numtxqueues", "1",
                 "type", "veth", "peer", "name", temporary + "p",
                 "numrxqueues", "1", "numtxqueues", "1"])
            # Configure the owned queues before Docker's read-only sysfs view
            # applies. Namespace moves preserve these queues and their RPS maps.
            for device, rx_cpus in ((temporary, roles["lb"]), (temporary + "p", roles[role])):
                Path(f"/sys/class/net/{device}/queues/rx-0/rps_cpus").write_text(
                    cpu_mask(rx_cpus) + "\n", encoding="ascii")
            run(["ip", "link", "set", temporary + "p", "netns",
                 str(self.containers[role]["State"]["Pid"])])
            run(["ip", "link", "set", temporary, "netns",
                 str(self.containers["lb"]["State"]["Pid"])])
            peer_mac = mac[:-2] + "02"
            for target, old, device, address, hardware, rx_cpus in (
                ("lb", temporary, name, host_ip, mac, roles["lb"]),
                (role, temporary + "p", "eth0", peer_ip, peer_mac, roles[role]),
            ):
                self.execute(target, "ip", "link", "set", old, "name", device)
                self.execute(target, "ip", "link", "set", device,
                             "address", hardware, "alias", MARKER, "mtu", "1500")
                disable_offloads(DOCKER + ["exec", "--user", "0", self.containers[target]["Id"]], device)
                self.execute(target, "ip", "address", "add", address, "dev", device)
                self.execute(target, "ip", "link", "set", "lo", "up")
                self.execute(target, "ip", "link", "set", device, "up")
                mask = cpu_mask(rx_cpus)
                actual = self.execute(target, "cat", f"/sys/class/net/{device}/queues/rx-0/rps_cpus").strip()
                if int(actual.replace(",", ""), 16) != int(mask.replace(",", ""), 16):
                    raise RuntimeError(f"RPS mask did not stick on {target}/{device}")
                link_settings.append({"role": target, "device": device, "rps_cpus": actual,
                                      "offloads": self.execute(target, "ethtool", "-k", device)})
            gateway = host_ip.split("/")[0]
            self.execute(role, "ip", "route", "add", "default", "via", gateway)
            self.execute(role, "ip", "neigh", "replace", gateway, "lladdr", mac,
                         "nud", "permanent", "dev", "eth0")
            self.execute("lb", "ip", "neigh", "replace", peer_ip.split("/")[0],
                         "lladdr", peer_mac, "nud", "permanent", "dev", name)
        self.execute("lb", "ip", "address", "add", "198.18.0.100/32", "dev", "p10-front")
        self.execute("generator", "ip", "neigh", "replace", "198.18.0.100",
                     "lladdr", PORTS[0][4], "nud", "permanent", "dev", "eth0")
        save(self.directory / "links.json", link_settings)
        for role in ("a", "b"):
            if "READY" not in run(DOCKER + ["logs", self.containers[role]["Id"]]).splitlines():
                raise RuntimeError(f"Backend {role} failed to become ready")
        if self.mode == "nginx":
            (self.directory / "nginx.conf").write_text(
                self.execute("lb", "cat", NGINX_CONFIG), encoding="utf-8")
        else:
            if self.mode == "xdp-native":
                for role in ("generator", "a", "b"):
                    name = f"xdp-pass-{role}"
                    process, _ = self.spawn(role, name, [
                        "xdp_lb", "--benchmark", "--native", "--endpoint", role,
                    ])
                    self.loaders.append((name, process))
            process, _ = self.spawn("lb", "lb", ["xdp_lb", "--benchmark"] +
                                    (["--native"] if self.mode == "xdp-native" else []))
            self.loaders.append(("lb", process))
        # Serial priming gives NGINX round-robin a deterministic consecutive-port
        # order before multiple generator workers touch those same tuples.
        self.execute("generator", "taskset", "-c", str(roles["generator"][0]), "bench_io", "prime",
                     str(self.args.flows), "40000", str(self.args.payload))

    def generate(self, rate, seconds, phase, measure):
        """<summary>Synchronize native workers, sample host CPU around their full send/drain window.</summary>"""
        workers = []
        offset = 0
        generators = self.roles["generator"]
        for index, cpu in enumerate(generators):
            flows = self.args.flows // len(generators) + int(index < self.args.flows % len(generators))
            worker_rate = rate // len(generators) + int(index < rate % len(generators))
            process, path = self.spawn("generator", f"{phase}-{index}", [
                "taskset", "-c", str(cpu), "bench_io", "client", str(flows), str(40000 + offset),
                str(worker_rate), str(seconds), str(self.args.payload),
            ])
            workers.append((process, path))
            offset += flows
        udp_before = {role: udp_stats(self.execute(role, "cat", "/proc/net/snmp"))
                      for role in ("generator", "lb", "a", "b")} if measure else {}
        activity_before = read_kernel_activity(self.cpus) if measure else None
        before = read_cpu() if measure else None
        started = time.monotonic_ns() + 100_000_000
        for process, _ in workers:
            process.stdin.write(f"{started}\n")
            process.stdin.flush()
        for process, path in workers:
            if process.wait(timeout=seconds + 5) != 0:
                raise RuntimeError(f"Native generator failed; inspect {path}")
        after = read_cpu() if measure else None
        activity_after = read_kernel_activity(self.cpus) if measure else None
        raw = [json.loads(path.read_text(encoding="utf-8").splitlines()[-1]) for _, path in workers]
        result = {"workers": raw, "traffic": aggregate(raw, seconds)}
        if measure:
            result["cpu"] = cpu_cost(before, after, self.cpus, os.sysconf("SC_CLK_TCK"))
            result["kernel_activity"] = kernel_activity_delta(activity_before, activity_after)
            result["udp_delta"] = {}
            for role, previous in udp_before.items():
                latest = udp_stats(self.execute(role, "cat", "/proc/net/snmp"))
                delta = {key: latest[key] - value for key, value in previous.items()}
                if any(value < 0 for value in delta.values()):
                    raise RuntimeError("Namespace UDP accounting reset during trial")
                result["udp_delta"][role] = delta
        return result

    def close(self):
        """<summary>Stop owned forwarders/services, retain their logs, and clean only this trial even on failure.</summary>"""
        errors = []
        # Stop forwarding before removing the receive programs it redirects to.
        for name, process in reversed(self.loaders):
            try:
                if process.poll() is None:
                    process.stdin.write("quit\n")
                    process.stdin.flush()
                if process.wait(timeout=10) != 0:
                    errors.append(f"XDP loader failed; inspect {name}.log")
            except (OSError, subprocess.TimeoutExpired) as error:
                errors.append(f"XDP shutdown failed for {name}: {error}")
        for role in (("lb", "a", "b") if self.mode == "nginx" else ("a", "b")):
            if role not in self.containers:
                continue
            identifier = self.containers[role]["Id"]
            try:
                run(DOCKER + ["stop", "--time", "3", identifier])
                logs = subprocess.run(DOCKER + ["logs", identifier], text=True,
                                      capture_output=True, check=True, timeout=30)
                log_name = "nginx.log" if role == "lb" else f"backend-{role}.log"
                (self.directory / log_name).write_text(
                    logs.stdout + logs.stderr, encoding="utf-8")
                code = int(run(DOCKER + ["inspect", "--format", "{{.State.ExitCode}}", identifier]))
                if code != 0:
                    errors.append(f"Service {role} exited {code}; inspect {log_name}")
            except (OSError, ValueError, subprocess.SubprocessError) as error:
                detail = error.stderr if isinstance(error, subprocess.CalledProcessError) else str(error)
                errors.append(f"Service {role} shutdown failed: {detail}")
        try:
            cleanup(self.token)
        except (OSError, RuntimeError, subprocess.SubprocessError) as error:
            detail = error.stderr if isinstance(error, subprocess.CalledProcessError) else str(error)
            errors.append(f"Resource cleanup failed: {detail}")
        finally:
            for process in self.processes:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()
                try:
                    process.stdin.close()
                except OSError as error:
                    errors.append(f"Cannot close owned helper stdin: {error}")
            for stream in self.files:
                stream.close()
        if errors:
            raise RuntimeError("; ".join(errors) +
                               f"; recover with: sudo python3 benchmark.py cleanup {self.directory}")


def qualify(result, cpus, rate):
    """<summary>Flag sender/backend capacity and measurement integrity problems, not LB loss itself.</summary>"""
    roles = cpu_roles(cpus)
    traffic = result["traffic"]
    flags = []
    if traffic["offered_rps"] < 0.98 * rate:
        flags.append("generator did not reach 98% of requested rate")
    for key in ("invalid", "duplicates", "tx_drops", "rtt_overflow"):
        if traffic[key]:
            flags.append(f"{key}={traffic[key]}")
    if traffic["received"] == 0:
        flags.append("no completed requests")
    for cpu in sorted(set(roles["generator"] + roles["a"] + roles["b"])):
        if result["cpu"]["per_cpu"][f"cpu{cpu}"]["busy_pct"] >= 95:
            detail = ("endpoint/native-XDP work not separable" if result.get("mode") == "xdp-native"
                      else "possible non-LB bottleneck")
            flags.append(f"generator/backend CPU {cpu} >=95% busy; {detail}")
    for cpu in cpus:
        if result["cpu"]["per_cpu"][f"cpu{cpu}"]["steal_pct"] >= 1:
            flags.append(f"CPU {cpu} steal >=1%; virtualization noise")
    for role, counters in result["udp_delta"].items():
        # Proxy socket drops are LB-capacity outcomes, not endpoint disqualifiers.
        if role == "lb":
            continue
        for field in ("InErrors", "RcvbufErrors", "SndbufErrors"):
            if counters[field]:
                flags.append(f"{role} UDP {field}={counters[field]}; endpoint bottleneck/error")
    received = traffic["received"]
    result["cpu"]["core_s_per_million_completed"] = (
        result["cpu"]["selected_busy_s"] * 1_000_000 / received if received else None)
    for label, name in (("lb", f"cpu{roles['lb'][0]}"), ("vm", "cpu")):
        result["cpu"][f"{label}_core_s_per_million_completed"] = (
            result["cpu"]["per_cpu"][name]["busy_s"] * 1_000_000 / received
            if received and not (label == "lb" and result.get("mode") == "xdp-native") else None)
    return flags


def write_summary(output, results, arguments):
    """<summary>Write median-of-trial comparisons and highest tested qualifying rates, never an inferred maximum.</summary>"""
    fields = ("rate", "mode", "trials", "offered_rps", "delivered_rps", "loss_pct",
              "p50_upper_us", "p95_upper_us", "p99_upper_us",
              "core_s_per_million_completed", "lb_core_s_per_million_completed",
              "vm_core_s_per_million_completed", "flagged_trials")
    rows = []
    passing = {mode: [] for mode in arguments.modes}
    for rate in arguments.rates:
        for mode in arguments.modes:
            group = [item for item in results if item["rate"] == rate and item["mode"] == mode]
            row = {"rate": rate, "mode": mode, "trials": len(group),
                   "flagged_trials": sum(bool(item["flags"]) for item in group)}
            for field in fields[3:-1]:
                values = [item["cpu"][field] if "core_s_per_million" in field
                          else item["traffic"][field] for item in group]
                row[field] = statistics.median(values) if all(value is not None for value in values) else None
            rows.append(row)
            if all(not item["flags"] and item["traffic"]["loss_pct"] <= arguments.max_loss_pct
                   and item["traffic"]["p99_upper_us"] is not None
                   and item["traffic"]["p99_upper_us"] <= arguments.slo_us for item in group):
                passing[mode].append(rate)
    with (output / "summary.csv").open("w", newline="", encoding="utf-8") as stream:
        writer = csv.DictWriter(stream, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)
    save(output / "summary.json", {
        "median_trials": rows,
        "thresholds": {"max_loss_pct": arguments.max_loss_pct, "p99_upper_us": arguments.slo_us},
        "highest_tested_qualifying_rps": {mode: max(rates) if rates else None for mode, rates in passing.items()},
    })
    print("\nMedians across repeats (RTTs are exclusive upper bounds; '-' means unavailable/>=1s):")
    print("REQUESTED  MODE        DELIVERED/s   LOSS%   P99us    SELECTED CORE-s/Million   FLAGGED")
    for row in rows:
        loss = f"{row['loss_pct']:.3f}" if row["loss_pct"] is not None else "-"
        cost = f"{row['core_s_per_million_completed']:.3f}" if row["core_s_per_million_completed"] is not None else "-"
        print(f"{row['rate']:<10} {row['mode']:<11} {row['delivered_rps']:<13.0f} "
              f"{loss:<7} {str(row['p99_upper_us'] or '-'):<8} {cost:<16} {row['flagged_trials']}")
    print("Flags are in trial.json. Flagged rows do not establish an LB-only performance difference.")


def main():
    """<summary>Run requested benchmarks, read-only profile reports, or narrowly owned crash cleanup.</summary>"""
    parser = argparse.ArgumentParser(description=__doc__)
    actions = parser.add_subparsers(dest="action", required=True)
    removal = actions.add_parser("cleanup")
    removal.add_argument("trial", type=Path)
    profiles = actions.add_parser("profile-report")
    profiles.add_argument("output", type=Path, help="Results directory from the recorded benchmark")
    profiles.add_argument("--data", type=Path, required=True, help="Host perf recording with --clockid mono")
    experiment = actions.add_parser("run")
    experiment.add_argument("--image", default="p10-benchmark:local")
    experiment.add_argument("--output", type=Path)
    experiment.add_argument("--modes", default="nginx,xdp-native",
                            help="Comma-separated nginx,xdp-native,xdp (xdp is generic/SKB mode)")
    experiment.add_argument(
        "--cpus", help="2..11 CPU IDs: with 2, endpoints share the first and LB uses the second; "
        "with 3, generator/LB/shared backends; with 4+, last three are LB/A/B")
    experiment.add_argument("--rates", default="10000,50000,100000,250000,500000")
    experiment.add_argument("--seconds", type=int, default=10)
    experiment.add_argument("--warmup", type=int, default=3)
    experiment.add_argument("--repeats", type=int, default=3)
    experiment.add_argument("--flows", type=int, default=128)
    experiment.add_argument("--payload", type=int, default=64)
    experiment.add_argument("--slo-us", type=float, default=1000)
    experiment.add_argument("--max-loss-pct", type=float, default=0.1)
    args = parser.parse_args()
    if sys.platform != "linux" or os.geteuid() != 0 or Path("/.dockerenv").exists():
        raise RuntimeError("Run with sudo on the specter Linux VM itself, not inside a container")
    if args.action == "profile-report":
        if shutil.which("perf") is None:
            raise RuntimeError("Missing host command: perf")
        write_cpu_profiles(args.output, args.data)
        return 0
    for executable in ("docker", "ip"):
        if shutil.which(executable) is None:
            raise RuntimeError(f"Missing host command: {executable}")
    if args.action == "cleanup":
        cleanup(json.loads((args.trial / "resources.json").read_text())["token"])
        print("Removed only resources matching the selected trial's ownership token.")
        return 0
    allowed = sorted(os.sched_getaffinity(0))
    cpus = [int(value) for value in args.cpus.split(",")] if args.cpus else allowed[:5]
    args.rates = [int(value) for value in args.rates.split(",")]
    args.modes = args.modes.split(",")
    if not args.modes or len(set(args.modes)) != len(args.modes) or not set(args.modes) <= set(MODES):
        raise ValueError(f"--modes requires distinct choices from {','.join(MODES)}")
    if (not 2 <= len(cpus) <= 11 or len(cpus) != len(set(cpus))
            or not set(cpus) <= set(allowed)):
        raise ValueError(
            f"CPU placement requires 2..11 distinct allowed CPUs. "
            f"Available ({len(allowed)}): {allowed}; selected ({len(cpus)}): {cpus}. "
            "At least one CPU is required for endpoints and another for the LB.")
    roles = cpu_roles(cpus)
    if (not len(roles["generator"]) <= args.flows <= 1024
            or not 1 <= args.seconds <= 300 or not 1 <= args.warmup <= 60
            or not 1 <= args.repeats <= 20 or not 32 <= args.payload <= 1200
            or not args.rates or len(set(args.rates)) != len(args.rates)
            or any(not 1000 <= rate <= 5000000 for rate in args.rates)
            or not math.isfinite(args.slo_us) or args.slo_us <= 0
            or not math.isfinite(args.max_loss_pct) or not 0 <= args.max_loss_pct < 100):
        raise ValueError("Invalid load settings: need at least one flow per generator and <=1024 flows, "
                         "1000..5000000 PPS, 1..300 seconds, and valid thresholds")
    image = json.loads(run(DOCKER + ["image", "inspect", args.image]))[0]
    # Freeze the tag to its content-addressed image for the whole experiment.
    args.image = image["Id"]
    output = args.output or ROOT / "bench-results" / time.strftime("%Y%m%d-%H%M%S")
    output = output.resolve()
    output.mkdir(parents=True, exist_ok=False)
    sources = ("benchmark.py", "lab.py", "Makefile", "xdp_lb.c", "xdp_lb.h",
               "xdp_lb.bpf.c", "checksum_math.h", "benchmark/bench_io.c", "benchmark/Dockerfile",
               "benchmark/nginx.conf")
    manifest = {
        "settings": {key: str(value) if isinstance(value, Path) else value for key, value in vars(args).items()},
        "kernel": platform.release(), "architecture": platform.machine(), "cpus": cpus,
        "cpu_accounting_ticks_per_second": os.sysconf("SC_CLK_TCK"),
        "roles": {role: assigned if role == "generator" else assigned[0]
                  for role, assigned in roles.items()},
        "cpu_placement": "shared-endpoints" if len(cpus) < 4 else "isolated-roles",
        "cpu_model": sorted({line.split(":", 1)[1].strip()
                             for line in Path("/proc/cpuinfo").read_text().splitlines()
                             if line.startswith("model name")}),
        "thread_siblings": {cpu: Path(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list")
                           .read_text().strip() for cpu in cpus},
        "image_id": args.image,
        "docker_version": run(DOCKER + ["version", "--format", "{{.Server.Version}}"]).strip(),
        "working_tree_source_sha256": {
            name: hashlib.sha256((ROOT / name).read_bytes()).hexdigest() for name in sources},
    }
    save(output / "manifest.json", manifest)
    print(f"Results: {output}\nCPUs: {manifest['roles']}\nModes: {', '.join(args.modes)}", flush=True)
    if "xdp-native" in args.modes:
        print("Native veth XDP runs before RPS: LB-only CPU cost is unavailable. "
              "Compare selected/whole-VM CPU costs; per-CPU samples remain available.", flush=True)
    if len(cpus) < 4:
        print("Shared endpoint placement: generator/backend CPU costs are not fully separable. "
              "Endpoint saturation is flagged; throughput is not isolated LB capacity.", flush=True)
    results = []
    for repetition in range(args.repeats):
        for rate in args.rates:
            shift = repetition % len(args.modes)
            modes = args.modes[shift:] + args.modes[:shift]
            for mode in modes:
                directory = output / f"r{repetition + 1}-{rate}-{mode}"
                print(f"{directory.name}: warm {args.warmup}s, measure {args.seconds}s", flush=True)
                trial = Trial(args, mode, directory, cpus)
                try:
                    trial.setup()
                    save(directory / "warmup.json", trial.generate(rate, args.warmup, "warmup", False))
                    result = trial.generate(rate, args.seconds, "measured", True)
                    result.update({"mode": mode, "rate": rate, "repetition": repetition + 1,
                                   "xdp_mode": {"xdp": "generic", "xdp-native": "native"}.get(mode)})
                    result["flags"] = qualify(result, cpus, rate)
                    save(directory / "trial.json", result)
                    results.append(result)
                finally:
                    trial.close()
    write_summary(output, results, args)
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except KeyboardInterrupt:
        print("Interrupted; trial cleanup was attempted. Artifacts remain for inspection.", file=sys.stderr)
        sys.exit(130)
    except (OSError, ValueError, RuntimeError, subprocess.SubprocessError, KeyError) as error:
        print(f"Benchmark failed: {error}", file=sys.stderr)
        if isinstance(error, subprocess.CalledProcessError) and error.stderr:
            print(error.stderr.strip(), file=sys.stderr)
        sys.exit(1)
