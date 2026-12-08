"""<summary>Focused tests for address translation, stack weighting, and SVG output.</summary>"""

from pathlib import Path
import struct
import tempfile
import unittest
import xml.etree.ElementTree as ET

from profile_report import Mapping, flame_svg, folded_profiles, load_segments, object_address


class ReportTests(unittest.TestCase):
    """<summary>Check report behavior without loading BPF or resolving local binaries.</summary>"""

    def test_pie_and_exec_translation_uses_load_segment_virtual_address(self):
        """<summary>Handle ASLR, nonzero map offsets, and ET_EXEC virtual addresses.</summary>"""
        mapping = Mapping(0x70001000, 0x70002000, 0x1000, (8, 1), 123, "/example")
        self.assertEqual(
            object_address(mapping, 0x70001234, [(0x1000, 0x2000, 0x1000)]), 0x2234,
        )
        self.assertEqual(
            object_address(mapping, 0x70001234, [(0x1000, 0x401000, 0x1000)]), 0x401234,
        )
        with self.assertRaisesRegex(ValueError, "No file-backed"):
            object_address(mapping, 0x70001234, [(0, 0, 0x1000)])

    def test_folding_reverses_stacks_and_keeps_weights_in_separate_units(self):
        """<summary>Keep CPU counts separate from elapsed off-CPU time and retain stack errors.</summary>"""
        snapshot = {
            "pid": 42,
            "stacks": {"0": ["0x100", "0x201"], "1": ["0x300", "0x401"]},
            "profiles": [
                {"kind": 1, "user_stack": 0, "kernel_stack": 1, "count": 7, "time_ns": 0},
                {"kind": 2, "user_stack": 0, "kernel_stack": 1, "count": 2, "time_ns": 9000},
                {"kind": 1, "user_stack": -14, "kernel_stack": 1, "count": 3, "time_ns": 0},
            ],
        }
        cpu, offcpu = folded_profiles(
            snapshot, {0x100: "user_leaf", 0x200: "user_root"},
            {0x300: "kernel_leaf", 0x400: "kernel_root"},
        )
        frames = ("pid 42", "user_root", "user_leaf", "kernel_root", "kernel_leaf")
        self.assertEqual(cpu[frames], 7)
        self.assertEqual(offcpu[frames], 9000)
        self.assertEqual(sum(cpu.values()), 10)
        self.assertTrue(any("user stack unavailable" in row[1] for row in cpu))

    def test_svg_is_xml_and_does_not_interpret_symbol_names_as_markup(self):
        """<summary>Escape symbol text in titles/labels and handle an empty capture.</summary>"""
        graph = flame_svg({('root', '<script>alert("x")</script>&'): 10}, "CPU <samples>", "samples")
        parsed = ET.fromstring(graph)
        namespace = "{http://www.w3.org/2000/svg}"
        self.assertEqual(len(parsed.findall(f".//{namespace}script")), 0)
        self.assertIn('<script>alert("x")</script>&', "".join(parsed.itertext()))
        self.assertIn("No observations recorded.", flame_svg({}, "Empty", "nanoseconds"))

    def test_truncated_elf_is_rejected(self):
        """<summary>Do not derive plausible symbol addresses from incomplete ELF metadata.</summary>"""
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "truncated"
            path.write_bytes(b"\x7fELF\x02\x01" + bytes(10))
            with self.assertRaisesRegex(ValueError, "Truncated ELF header"):
                load_segments(path)

    def test_elf_headers_honor_class_and_byte_order(self):
        """<summary>Read real program-header layouts for ELF64 little and ELF32 big endian.</summary>"""
        layouts = (
            (2, 1, "<HHIQQQIHHHHHH", "<IIQQQQQQ", 64, 56,
             (1, 5, 0x1000, 0x2000, 0, 0x300, 0x400, 0x1000)),
            (1, 2, ">HHIIIIIHHHHHH", ">IIIIIIII", 52, 32,
             (1, 0x1000, 0x2000, 0, 0x300, 0x400, 5, 0x1000)),
        )
        with tempfile.TemporaryDirectory() as temporary:
            path = Path(temporary) / "example"
            for elf_class, endian, header_format, program_format, size, entry_size, program in layouts:
                with self.subTest(elf_class=elf_class, endian=endian):
                    identity = b"\x7fELF" + bytes((elf_class, endian, 1)) + bytes(9)
                    header = struct.pack(
                        header_format, 3, 0, 1, 0, size, 0, 0, size, entry_size, 1, 0, 0, 0,
                    )
                    path.write_bytes(identity + header + struct.pack(program_format, *program))
                    self.assertEqual(load_segments(path), [(0x1000, 0x2000, 0x300)])


if __name__ == "__main__":
    unittest.main()
