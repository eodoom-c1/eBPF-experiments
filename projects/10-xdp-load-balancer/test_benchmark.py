#!/usr/bin/env python3
"""<summary>Focused tests for benchmark accounting; no Docker, traffic or BPF execution.</summary>"""

import unittest

from benchmark import COUNT_FIELDS, aggregate, cpu_cost, cpu_mask, cpu_roles, qualify, quantile, udp_stats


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
        self.assertAlmostEqual(result["selected_busy_s"], 0.5)
        self.assertAlmostEqual(result["per_cpu"]["cpu3"]["busy_pct"], 25)
        self.assertAlmostEqual(result["per_cpu"]["cpu3"]["steal_pct"], 12.5)
        with self.assertRaises(RuntimeError):
            cpu_cost(after, (3_000_000_000, before[1]), [3], 100)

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

    def test_lb_loss_is_measurable_but_endpoint_drops_disqualify_an_lb_claim(self):
        """<summary>Do not discard saturation points solely because the LB dropped requests.</summary>"""
        cpus = [0, 1, 2, 3]
        result = {
            "traffic": aggregate([worker({"10": 500}, sent=1000)], 1),
            "cpu": {"selected_busy_s": 0.4,
                    "per_cpu": {name: {"busy_pct": 10, "busy_s": 0.4 if name == "cpu" else 0.1,
                                       "steal_pct": 0}
                                for name in ("cpu", "cpu0", "cpu1", "cpu2", "cpu3")}},
            "udp_delta": {role: {"InErrors": 0, "RcvbufErrors": 0, "SndbufErrors": 0}
                          for role in ("generator", "a", "b")},
        }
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


if __name__ == "__main__":
    unittest.main()
