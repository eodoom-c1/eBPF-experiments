#!/usr/bin/env python3
"""<summary>Focused tests for benchmark accounting; no Docker, traffic or BPF execution.</summary>"""

import json
from pathlib import Path
import subprocess
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from benchmark import (
    COUNT_FIELDS, DOCKER, NGINX_CONFIG, Trial, aggregate, cpu_cost, cpu_mask, cpu_roles, kernel_activity_delta,
    qualify, quantile, read_kernel_activity, udp_stats, write_cpu_profiles, write_summary,
)


def worker(histogram, sent=None, **changes):
    """<summary>Create a native-worker result with explicit weighted samples.</summary>"""
    received = sum(histogram.values())
    return {
        **dict.fromkeys(COUNT_FIELDS, 0), "sent": received if sent is None else sent,
        "received": received, "histogram_us": histogram, **changes,
    }


class BenchmarkTests(unittest.TestCase):
    """<summary>Protect weighted percentiles, CPU units, and bottleneck qualification.</summary>"""

    def test_histograms_merge_before_percentiles_and_duplicates_do_not_inflate_goodput(self):
        """<summary>A tiny slow worker must not receive the weight of a large fast worker.</summary>"""
        result = aggregate([
            worker({"10": 990}, sent=1000, duplicates=100),
            worker({"1000": 10}, sent=10),
        ], 2)
        self.assertEqual(result["p99_upper_us"], 11)
        self.assertEqual(result["delivered_rps"], 500)
        self.assertAlmostEqual(result["loss_pct"], 1000 / 1010)

    def test_overflow_is_unavailable_not_an_invented_one_second_percentile(self):
        """<summary>Retain overflow sample weight but do not give it a false exact latency.</summary>"""
        self.assertIsNone(quantile({10: 98}, 2, 99))
        self.assertEqual(quantile({10: 98}, 2, 95), 11)
        self.assertIsNone(quantile({}, 0, 50))

    def test_cpu_excludes_idle_wait_steal_and_does_not_double_count_guest(self):
        """<summary>Use core-seconds, not percentages of the loader process or all elapsed time.</summary>"""
        before = (0, {"cpu": [0] * 10, "cpu3": [0] * 10})
        after = (2_000_000_000, {"cpu": [10, 5, 20, 100, 25, 5, 10, 25, 8, 2],
                               "cpu3": [10, 5, 20, 100, 25, 5, 10, 25, 8, 2]})
        result = cpu_cost(before, after, [3], 100)
        self.assertEqual(result["window_start_ns"], before[0])
        self.assertEqual(result["window_end_ns"], after[0])
        self.assertAlmostEqual(result["selected_busy_s"], 0.5)
        self.assertAlmostEqual(result["per_cpu"]["cpu3"]["busy_pct"], 25)
        self.assertAlmostEqual(result["per_cpu"]["cpu3"]["steal_pct"], 12.5)
        with self.assertRaises(RuntimeError):
            cpu_cost(after, (3_000_000_000, before[1]), [3], 100)

    def test_cpu_profiles_filter_each_mode_to_its_exact_measurement_window(self):
        """<summary>Exclude setup/warmup and preserve nanoseconds without float rounding or mixing modes.</summary>"""
        with tempfile.TemporaryDirectory() as output:
            root = Path(output)
            windows = [
                (123_456_789_000_000_001, 123_456_799_000_000_002),
                (123_456_899_000_000_003, 123_456_909_000_000_004),
            ]
            for mode, (start, end) in zip(("nginx", "xdp-native"), windows):
                directory = root / f"r1-50000-{mode}"
                directory.mkdir()
                (directory / "trial.json").write_text(json.dumps({
                    "cpu": {"window_start_ns": start, "window_end_ns": end},
                    "traffic": {"received": 500000},
                }), encoding="utf-8")
            with patch("benchmark.subprocess.run") as report:
                write_cpu_profiles(root, root / "capture.data")
            self.assertEqual(report.call_count, 2)
            for call, mode, expected in zip(report.call_args_list, ("nginx", "xdp-native"), (
                "123456789.000000001,123456799.000000002",
                "123456899.000000003,123456909.000000004",
            )):
                command = call.args[0]
                self.assertEqual(command[command.index("--time") + 1], expected)
                self.assertEqual(command[command.index("--input") + 1], str(root / "capture.data"))
                self.assertIn("symbol", command)
                self.assertTrue(call.kwargs["check"])
                self.assertIn("completed requests: 500000",
                              (root / f"r1-50000-{mode}" / "perf-kernel.txt").read_text())

    def test_kernel_activity_selects_header_cpu_ids_and_differences_event_counts(self):
        """<summary>Exclude unselected CPUs and preserve the distinct VM-wide context-switch scope.</summary>"""
        texts = {
            "stat": "cpu 1 2 3 4\nctxt 900\n",
            "softirqs": " CPU0 CPU3 CPU7\n"
                        " NET_RX: 10000 20 30\n NET_TX: 20000 40 50\n SCHED: 30000 60 70\n",
        }

        def fake_read(path, *arguments, **keywords):
            """<summary>Supply host proc snapshots without requiring Linux or kernel activity.</summary>"""
            return texts[path.name]

        with patch.object(Path, "read_text", fake_read):
            before = read_kernel_activity([3, 7])
            texts["stat"] = "cpu 1 2 3 4\nctxt 1300\n"
            texts["softirqs"] = (" CPU0 CPU3 CPU7\n"
                                " NET_RX: 99999 23 35\n NET_TX: 99999 47 61\n SCHED: 99999 73 87\n")
            after = read_kernel_activity([3, 7])
            with self.assertRaisesRegex(RuntimeError, "Selected CPUs missing"):
                read_kernel_activity([1])
            texts["softirqs"] = " CPU0 CPU3 CPU7\n NET_RX: 1 2 3\n"
            with self.assertRaisesRegex(RuntimeError, "Missing or malformed"):
                read_kernel_activity([3, 7])
            texts["stat"] = "cpu 1 2 3 4\n"
            with self.assertRaisesRegex(RuntimeError, "Missing or malformed"):
                read_kernel_activity([3, 7])
        self.assertEqual(kernel_activity_delta(before, after), {
            "context_switches_vm": 400, "softirq_NET_RX_selected": 8,
            "softirq_NET_TX_selected": 18, "softirq_SCHED_selected": 30,
        })
        with self.assertRaisesRegex(RuntimeError, "reset"):
            kernel_activity_delta(after, before)
        with self.assertRaisesRegex(RuntimeError, "changed"):
            kernel_activity_delta(before, {"context_switches_vm": 1300})

    def test_cpu_profiles_reject_missing_windows_and_surface_perf_failure(self):
        """<summary>Never substitute an entire mixed-mode recording for missing phase timestamps.</summary>"""
        with tempfile.TemporaryDirectory() as output:
            root = Path(output)
            with self.assertRaisesRegex(ValueError, "No trial.json"):
                write_cpu_profiles(root, root / "capture.data")
            directory = root / "r1-50000-xdp"
            directory.mkdir()
            path = directory / "trial.json"
            path.write_text(json.dumps({"cpu": {}}), encoding="utf-8")
            with self.assertRaisesRegex(ValueError, "lacks profile timestamps"):
                write_cpu_profiles(root, root / "capture.data")
            for start, end in ((1, 1), (2, 1), (-1, 1)):
                path.write_text(json.dumps({
                    "cpu": {"window_start_ns": start, "window_end_ns": end},
                }), encoding="utf-8")
                with self.assertRaisesRegex(ValueError, "Invalid measurement timestamps"):
                    write_cpu_profiles(root, root / "capture.data")
            path.write_text(json.dumps({
                "cpu": {"window_start_ns": 1, "window_end_ns": 2},
                "traffic": {"received": 1},
            }), encoding="utf-8")
            with patch("benchmark.subprocess.run",
                       side_effect=subprocess.CalledProcessError(1, ["perf", "report"])):
                with self.assertRaisesRegex(RuntimeError, "perf report failed; inspect"):
                    write_cpu_profiles(root, root / "capture.data")

    def test_rps_masks_span_kernel_32_bit_groups(self):
        """<summary>Logical CPUs above 31 must not be encoded as an ungrouped/truncated mask.</summary>"""
        self.assertEqual(cpu_mask([0, 32, 63, 63]), "80000001,00000001")
        self.assertEqual(cpu_mask([64]), "1,00000000,00000000")

    def test_cpu_placement_shares_only_endpoints_on_small_vms(self):
        """<summary>Support noncontiguous two-CPU IDs without changing larger isolated layouts.</summary>"""
        for cpus, expected in (
            ([3, 7], {"generator": [3], "lb": [7], "a": [3], "b": [3]}),
            ([3, 7, 9], {"generator": [3], "lb": [7], "a": [9], "b": [9]}),
            ([3, 7, 9, 12], {"generator": [3], "lb": [7], "a": [9], "b": [12]}),
            ([3, 7, 9, 12, 15], {"generator": [3, 7], "lb": [9], "a": [12], "b": [15]}),
        ):
            with self.subTest(cpus=cpus):
                self.assertEqual(cpu_roles(cpus), expected)

    def test_two_cpu_accounting_counts_shared_endpoints_once_and_excludes_lb_from_endpoint_flags(self):
        """<summary>Deduplicate shared-CPU cost/warnings without treating a saturated LB as an endpoint.</summary>"""
        for endpoint_busy in (40, 95):
            with self.subTest(endpoint_busy=endpoint_busy):
                before = (0, {name: [0] * 10 for name in ("cpu", "cpu0", "cpu1")})
                after = (1_000_000_000, {
                    "cpu": [endpoint_busy, 0, 100, 100 - endpoint_busy, 0, 0, 0, 0, 0, 0],
                    "cpu0": [endpoint_busy, 0, 0, 100 - endpoint_busy, 0, 0, 0, 0, 0, 0],
                    "cpu1": [0, 0, 100, 0, 0, 0, 0, 0, 0, 0],
                })
                result = {
                    "traffic": aggregate([worker({"10": 1000})], 1),
                    "cpu": cpu_cost(before, after, [0, 1], 100),
                    "udp_delta": {role: {"InErrors": 0, "RcvbufErrors": 0, "SndbufErrors": 0}
                                  for role in ("generator", "a", "b")},
                }
                flags = qualify(result, [0, 1], 1000)
                self.assertAlmostEqual(result["cpu"]["selected_busy_s"], 1 + endpoint_busy / 100)
                self.assertAlmostEqual(result["cpu"]["core_s_per_million_completed"],
                                       (1 + endpoint_busy / 100) * 1000)
                self.assertEqual(result["cpu"]["lb_core_s_per_million_completed"], 1000)
                if endpoint_busy < 95:
                    self.assertEqual(flags, [])
                else:
                    self.assertEqual(len(flags), 1)
                    self.assertIn("CPU 0 >=95%", flags[0])
                native_flags = qualify(dict(result, mode="xdp-native"), [0, 1], 1000)
                self.assertIsNone(result["cpu"]["lb_core_s_per_million_completed"])
                self.assertAlmostEqual(result["cpu"]["vm_core_s_per_million_completed"],
                                       (1 + endpoint_busy / 100) * 1000)
                if endpoint_busy >= 95:
                    self.assertIn("endpoint/native-XDP work not separable", native_flags[0])
                    self.assertNotIn("non-LB bottleneck", native_flags[0])

    def test_lb_loss_is_measurable_but_endpoint_drops_disqualify_an_lb_claim(self):
        """<summary>Do not discard saturation points solely because the LB dropped requests.</summary>"""
        cpus = [0, 1, 2, 3]
        result = {
            "mode": "nginx",
            "traffic": aggregate([worker({"10": 500}, sent=1000)], 1),
            "cpu": {"selected_busy_s": 0.4,
                    "per_cpu": {name: {"busy_pct": 10, "busy_s": 0.4 if name == "cpu" else 0.1,
                                       "steal_pct": 0}
                                for name in ("cpu", "cpu0", "cpu1", "cpu2", "cpu3")}},
            "udp_delta": {role: {"InErrors": 0, "RcvbufErrors": 0, "SndbufErrors": 0}
                          for role in ("generator", "lb", "a", "b")},
        }
        result["udp_delta"]["lb"]["RcvbufErrors"] = 500
        result["udp_delta"]["lb"]["InErrors"] = 500
        self.assertEqual(qualify(result, cpus, 1000), [])
        self.assertEqual(result["cpu"]["core_s_per_million_completed"], 800)
        result["udp_delta"]["a"]["RcvbufErrors"] = 2
        self.assertIn("endpoint bottleneck/error", " ".join(qualify(result, cpus, 1000)))

    def test_udp_stats_selects_udp_not_udplite_and_rejects_malformed_pairs(self):
        """<summary>Read named counters without accidentally using another SNMP protocol row.</summary>"""
        self.assertEqual(udp_stats("Udp: InDatagrams RcvbufErrors\nUdp: 90 2\n"
                                   "UdpLite: InDatagrams\nUdpLite: 3\n"),
                         {"InDatagrams": 90, "RcvbufErrors": 2})
        with self.assertRaises(RuntimeError):
            udp_stats("Udp: InDatagrams RcvbufErrors\nUdp: 90\n")

    def test_setup_scopes_lb_privileges_and_sets_rps_before_namespace_moves(self):
        """<summary>Give only the LB its verifier privileges and set RPS before Docker's read-only sysfs applies.</summary>"""
        events = []
        capabilities = {}
        original_write = Path.write_text

        def fake_write(path, text, *arguments, **keywords):
            """<summary>Intercept only queue writes; retain ordinary temporary artifact persistence.</summary>"""
            if path.name == "rps_cpus":
                events.append(("rps", str(path), text.strip()))
                return len(text)
            return original_write(path, text, *arguments, **keywords)

        def fake_run(arguments):
            """<summary>Simulate container creation and stop at the first network-namespace move.</summary>"""
            if arguments[:len(DOCKER) + 1] == DOCKER + ["run"]:
                role = arguments[arguments.index("--name") + 1].rsplit("-", 1)[1]
                capabilities[role] = {arguments[index + 1] for index, value in enumerate(arguments)
                                      if value == "--cap-add"}
                return role
            if arguments[:len(DOCKER) + 1] == DOCKER + ["inspect"]:
                return json.dumps([{"Id": arguments[-1], "State": {"Pid": 123, "Running": True}}])
            if arguments[:3] == ["ip", "link", "add"]:
                return ""
            if arguments[:3] == ["ip", "link", "set"] and "netns" in arguments:
                events.append(("move", arguments, None))
                raise RuntimeError("stop at first namespace move")
            raise AssertionError(f"Unexpected setup command: {arguments}")

        with tempfile.TemporaryDirectory() as output:
            directory = Path(output)
            (directory / "image-runtime.json").write_text("{}\n", encoding="utf-8")
            trial = Trial(SimpleNamespace(image="test-image"), "xdp", directory / "trial", [0, 1])
            with patch("benchmark.run", side_effect=fake_run), patch.object(Path, "write_text", fake_write):
                with self.assertRaisesRegex(RuntimeError, "stop at first namespace move"):
                    trial.setup()
        self.assertEqual([event[0] for event in events], ["rps", "rps", "move"])
        self.assertEqual([event[2] for event in events[:2]], ["2", "1"])
        self.assertNotEqual(events[0][1], events[1][1])
        self.assertEqual(capabilities["lb"], {"NET_ADMIN", "BPF", "PERFMON"})
        for role in ("generator", "a", "b"):
            self.assertEqual(capabilities[role], {"NET_ADMIN"})

    def test_native_setup_readies_endpoint_programs_before_forwarding_without_generic_fallback(self):
        """<summary>Require native peer reception, scoped privileges, and successful attachment before priming.</summary>"""
        for mode, failed_helper in (("nginx", None), ("xdp", None), ("xdp-native", None),
                                    ("xdp-native", "xdp-pass-a"), ("xdp-native", "lb")):
            with self.subTest(mode=mode, failed_helper=failed_helper), tempfile.TemporaryDirectory() as output:
                root = Path(output)
                (root / "image-runtime.json").write_text("{}\n", encoding="utf-8")
                trial = Trial(SimpleNamespace(image="test-image", flows=128, payload=64),
                              mode, root / "trial", [0, 1, 2, 3])
                commands = []
                helpers = []
                creates = {}
                links = []
                original_write = Path.write_text

                def fake_write(path, text, *arguments, **keywords):
                    """<summary>Keep queue writes mocked and trial artifacts in the temporary directory.</summary>"""
                    if path.name == "rps_cpus":
                        return len(text)
                    return original_write(path, text, *arguments, **keywords)

                def fake_run(arguments):
                    """<summary>Model only the owned container and veth setup commands.</summary>"""
                    if arguments[:len(DOCKER) + 1] == DOCKER + ["run"]:
                        role = arguments[arguments.index("--name") + 1].rsplit("-", 1)[1]
                        creates[role] = arguments
                        return role
                    if arguments[:len(DOCKER) + 1] == DOCKER + ["inspect"]:
                        return json.dumps([{"Id": arguments[-1], "State": {"Pid": 123, "Running": True}}])
                    if arguments[:len(DOCKER) + 1] == DOCKER + ["logs"]:
                        return "READY\n"
                    if arguments[:3] == ["ip", "link", "add"]:
                        links.append(arguments)
                        return ""
                    if arguments[:3] == ["ip", "link", "set"] and "netns" in arguments:
                        return ""
                    raise AssertionError(f"Unexpected setup command: {arguments}")

                def fake_execute(role, *arguments):
                    """<summary>Return the configured RPS mask and retain namespace commands for assertions.</summary>"""
                    commands.append((role, arguments))
                    if arguments[0] == "cat" and arguments[1].endswith("/rps_cpus"):
                        return cpu_mask(trial.roles[role])
                    if arguments == ("cat", NGINX_CONFIG):
                        return "proxy configuration from the frozen image\n"
                    return ""

                def fake_spawn(role, name, arguments):
                    """<summary>Simulate READY or a concrete native attachment failure without starting processes.</summary>"""
                    helpers.append((role, name, arguments))
                    if name == failed_helper:
                        raise RuntimeError("native attachment refused")
                    return Mock(), root / f"{name}.log"

                with patch("benchmark.run", side_effect=fake_run), \
                        patch.object(Path, "write_text", fake_write), \
                        patch("benchmark.disable_offloads"), \
                        patch.object(trial, "execute", side_effect=fake_execute), \
                        patch.object(trial, "spawn", side_effect=fake_spawn):
                    if failed_helper:
                        with self.assertRaisesRegex(RuntimeError, "native attachment refused"):
                            trial.setup()
                    else:
                        trial.setup()
                for role, command in creates.items():
                    capabilities = {command[index + 1] for index, value in enumerate(command)
                                    if value == "--cap-add"}
                    expected = {"NET_ADMIN"}
                    if (role == "lb" and mode != "nginx") or mode == "xdp-native":
                        expected.add("BPF")
                        self.assertIn("seccomp=unconfined", command)
                    else:
                        self.assertNotIn("seccomp=unconfined", command)
                    if role == "lb" and mode != "nginx":
                        expected.add("PERFMON")
                    self.assertEqual(capabilities, expected)
                self.assertIn("net.ipv4.ip_forward=0", creates["lb"])
                if mode == "nginx":
                    command = creates["lb"]
                    self.assertEqual(command[command.index("--user") + 1], "65534:65534")
                    self.assertEqual(command[command.index("test-image") + 1:],
                                     ["nginx", "-c", NGINX_CONFIG, "-e", "stderr", "-g", "daemon off;"])
                    self.assertEqual((trial.directory / "nginx.conf").read_text(encoding="utf-8"),
                                     "proxy configuration from the frozen image\n")
                for command in links:
                    self.assertEqual(command.count("numrxqueues"), 2)
                    self.assertEqual(command.count("numtxqueues"), 2)
                    for index, value in enumerate(command):
                        if value in ("numrxqueues", "numtxqueues"):
                            self.assertEqual(command[index + 1], "1")
                primed = any("prime" in command for _, command in commands)
                self.assertEqual(primed, failed_helper is None)
                if mode == "xdp-native":
                    expected = [
                        (role, f"xdp-pass-{role}", ["xdp_lb", "--benchmark", "--native", "--endpoint", role])
                        for role in ("generator", "a", "b")
                    ] + [("lb", "lb", ["xdp_lb", "--benchmark", "--native"])]
                    self.assertEqual(helpers, expected[:len(helpers)])
                    if failed_helper is None:
                        self.assertEqual(len(helpers), 4)
                elif mode == "xdp":
                    self.assertEqual(helpers, [("lb", "lb", ["xdp_lb", "--benchmark"])])
                else:
                    self.assertEqual(helpers, [])

    def test_native_shutdown_detaches_balancer_before_peers_and_reports_helper_failure(self):
        """<summary>Keep redirect destinations available until forwarding stops and still clean up on failure.</summary>"""
        for exit_code in (0, 1):
            with self.subTest(exit_code=exit_code), tempfile.TemporaryDirectory() as output:
                trial = Trial(SimpleNamespace(), "xdp-native", Path(output) / "trial", [0, 1])
                stopped = []
                for name in ("xdp-pass-generator", "xdp-pass-a", "xdp-pass-b", "lb"):
                    process = Mock()
                    process.poll.return_value = None
                    process.wait.return_value = exit_code if name == "lb" else 0
                    process.stdin.write.side_effect = lambda text, name=name: stopped.append((name, text))
                    trial.loaders.append((name, process))
                with patch("benchmark.cleanup") as clean:
                    if exit_code:
                        with self.assertRaisesRegex(RuntimeError, "inspect lb.log"):
                            trial.close()
                    else:
                        trial.close()
                clean.assert_called_once_with(trial.token)
                self.assertEqual(stopped, [
                    ("lb", "quit\n"), ("xdp-pass-b", "quit\n"),
                    ("xdp-pass-a", "quit\n"), ("xdp-pass-generator", "quit\n"),
                ])

    def test_proxy_shutdown_captures_container_logs_and_reports_nonzero_exit(self):
        """<summary>Stop the actual foreground NGINX service and retain diagnostics before removing its container.</summary>"""
        for exit_code in (0, 1):
            with self.subTest(exit_code=exit_code), tempfile.TemporaryDirectory() as output:
                trial = Trial(SimpleNamespace(), "nginx", Path(output) / "trial", [0, 1])
                trial.containers["lb"] = {"Id": "owned-proxy"}
                events = []

                def fake_run(arguments):
                    """<summary>Model only the owned proxy stop and exit-status inspection.</summary>"""
                    if arguments == DOCKER + ["stop", "--time", "3", "owned-proxy"]:
                        events.append("stop")
                        return "owned-proxy\n"
                    if arguments == DOCKER + ["inspect", "--format", "{{.State.ExitCode}}", "owned-proxy"]:
                        return str(exit_code)
                    raise AssertionError(f"Unexpected shutdown command: {arguments}")

                with patch("benchmark.run", side_effect=fake_run), \
                        patch("benchmark.subprocess.run",
                              return_value=SimpleNamespace(stdout="", stderr="NGINX diagnostics\n")), \
                        patch("benchmark.cleanup", side_effect=lambda token: events.append("cleanup")):
                    if exit_code:
                        with self.assertRaisesRegex(RuntimeError, "inspect nginx.log"):
                            trial.close()
                    else:
                        trial.close()
                self.assertEqual(events, ["stop", "cleanup"])
                self.assertEqual((trial.directory / "nginx.log").read_text(encoding="utf-8"),
                                 "NGINX diagnostics\n")

    def test_summary_keeps_native_and_generic_results_separate(self):
        """<summary>Do not merge different attachment modes into one XDP median or qualifying rate.</summary>"""
        arguments = SimpleNamespace(rates=[1000], modes=["nginx", "xdp-native", "xdp"],
                                    max_loss_pct=0.1, slo_us=1000)
        results = [{
            "mode": mode, "rate": 1000, "flags": [],
            "traffic": aggregate([worker({"10": 1000})], 1),
            "cpu": {"core_s_per_million_completed": cost,
                    "lb_core_s_per_million_completed": None if mode == "xdp-native" else cost / 2,
                    "vm_core_s_per_million_completed": cost},
        } for mode, cost in (("nginx", 10), ("xdp-native", 8), ("xdp", 20))]
        with tempfile.TemporaryDirectory() as output:
            root = Path(output)
            write_summary(root, results, arguments)
            summary = json.loads((root / "summary.json").read_text(encoding="utf-8"))
        self.assertEqual([(row["mode"], row["core_s_per_million_completed"])
                          for row in summary["median_trials"]],
                         [("nginx", 10), ("xdp-native", 8), ("xdp", 20)])
        self.assertEqual(summary["highest_tested_qualifying_rps"],
                         {"nginx": 1000, "xdp-native": 1000, "xdp": 1000})
        self.assertIsNone(summary["median_trials"][1]["lb_core_s_per_million_completed"])


if __name__ == "__main__":
    unittest.main()
