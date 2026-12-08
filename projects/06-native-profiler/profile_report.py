#!/usr/bin/env python3
"""<summary>Render the native profiler's cumulative JSON without third-party packages.</summary>"""

import argparse
import bisect
from collections import defaultdict
from dataclasses import dataclass
import errno
import html
import json
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import zlib


@dataclass(frozen=True)
class Mapping:
    """<summary>A startup mapping and its file identity from procfs.</summary>"""

    start: int
    end: int
    offset: int
    device: tuple[int, int]
    inode: int
    path: str


def parse_mappings(raw):
    """<summary>Parse maps bytes while preserving spaces and filesystem encoding.</summary>"""
    mappings = []
    # Split bytes on procfs's actual line separator, not on Unicode characters
    # such as U+0085 that are legal inside Linux filenames.
    for raw_line in raw.split(b"\n"):
        if not raw_line:
            continue
        line = os.fsdecode(raw_line)
        fields = line.split(maxsplit=5)
        if len(fields) < 5:
            raise ValueError(f"Malformed procfs mapping: {line!r}")
        start, end = fields[0].split("-")
        major, minor = fields[3].split(":")
        mappings.append(Mapping(
            int(start, 16), int(end, 16), int(fields[2], 16),
            (int(major, 16), int(minor, 16)), int(fields[4]),
            fields[5] if len(fields) == 6 else "",
        ))
    return mappings


def load_segments(path):
    """<summary>Read ELF32/ELF64 PT_LOAD headers, respecting file byte order.</summary>
    <returns>Tuples of file offset, virtual address, and file-backed size.</returns>
    """
    with open(path, "rb") as binary:
        identity = binary.read(16)
        if len(identity) != 16 or identity[:4] != b"\x7fELF":
            raise ValueError("Not an ELF file")
        if identity[4] not in (1, 2) or identity[5] not in (1, 2):
            raise ValueError("Unsupported ELF class/byte order")
        endian = "<" if identity[5] == 1 else ">"
        header_format = endian + ("HHIIIIIHHHHHH" if identity[4] == 1 else "HHIQQQIHHHHHH")
        program_format = endian + ("IIIIIIII" if identity[4] == 1 else "IIQQQQQQ")
        header_size = struct.calcsize(header_format)
        header_bytes = binary.read(header_size)
        if len(header_bytes) != header_size:
            raise ValueError("Truncated ELF header")
        header = struct.unpack(header_format, header_bytes)
        if header[0] not in (2, 3):
            raise ValueError("Only ET_EXEC and ET_DYN executable mappings are supported")
        offset, entry_size, count = header[4], header[8], header[9]
        program_size = struct.calcsize(program_format)
        if entry_size < program_size or count == 0xFFFF:
            raise ValueError("Unsupported ELF program-header layout")
        segments = []
        for index in range(count):
            binary.seek(offset + index * entry_size)
            program_bytes = binary.read(program_size)
            if len(program_bytes) != program_size:
                raise ValueError("Truncated ELF program header")
            program = struct.unpack(program_format, program_bytes)
            if program[0] == 1:  # PT_LOAD; other header types do not map code.
                if identity[4] == 1:
                    segments.append((program[1], program[2], program[4]))
                else:
                    segments.append((program[2], program[3], program[5]))
        return segments


def object_address(mapping, instruction, segments):
    """<summary>Translate a runtime IP through its file offset to an ELF virtual address.</summary>
    <remarks>Subtracting only the mapping start breaks ET_EXEC and nonzero segment offsets.</remarks>
    """
    file_offset = instruction - mapping.start + mapping.offset
    for segment_offset, virtual_address, file_size in segments:
        if segment_offset <= file_offset < segment_offset + file_size:
            return virtual_address + file_offset - segment_offset
    raise ValueError(f"No file-backed PT_LOAD segment covers IP {instruction:#x}")


def stack_addresses(snapshot, stack_id):
    """<summary>Read leaf-first IPs, adjusting nonleaf return addresses into their caller.</summary>"""
    raw = snapshot["stacks"].get(str(stack_id), [])
    addresses = []
    for index, value in enumerate(raw):
        instruction = int(value, 16)
        if instruction != 0:
            # A saved return address can point just past its calling function.
            # Keep the sampled leaf PC unchanged; only callers get the -1 bias.
            addresses.append(instruction if index == 0 else instruction - 1)
    return addresses


def needed_addresses(snapshot, field):
    """<summary>Collect only the addresses actually referenced by profile records.</summary>"""
    addresses = set()
    for record in snapshot["profiles"]:
        stack_id = record[field]
        if stack_id >= 0:
            addresses.update(stack_addresses(snapshot, stack_id))
    return addresses


def user_symbols(addresses, mappings):
    """<summary>Batch addr2line requests by verified local ELF file identity.</summary>
    <returns>IP-to-label dictionary; failures retain explicit raw-address labels.</returns>
    """
    labels = {address: f"[user {address:#x}: unknown mapping]" for address in addresses}
    if addresses and shutil.which("addr2line") is None:
        raise FileNotFoundError("addr2line is missing; install Ubuntu's binutils package")

    grouped = defaultdict(list)
    for address in addresses:
        mapping = next((item for item in mappings if item.start <= address < item.end), None)
        if mapping is None:
            continue
        labels[address] = f"[user {address:#x}: {mapping.path or 'anonymous'} unresolved]"
        if mapping.path.startswith("/") and not mapping.path.endswith(" (deleted)"):
            grouped[(mapping.path, mapping.device, mapping.inode)].append((address, mapping))

    for (path, device, inode), requests in grouped.items():
        try:
            status = os.stat(path)
            if status.st_ino != inode or (os.major(status.st_dev), os.minor(status.st_dev)) != device:
                raise ValueError("file device/inode differs from the captured mapping")
            segments = load_segments(path)
            translated = [object_address(mapping, address, segments) for address, mapping in requests]
            # stdin avoids ARG_MAX and lets addr2line load each binary only once.
            result = subprocess.run(
                ["addr2line", "-f", "-C", "-e", path],
                input="".join(f"{address:x}\n" for address in translated),
                text=True, encoding="utf-8", errors="replace",
                capture_output=True, check=True, timeout=30,
            )
            lines = result.stdout.splitlines()
            if len(lines) != 2 * len(requests):
                raise ValueError("unexpected addr2line function/location output")
            for index, ((address, _), virtual) in enumerate(zip(requests, translated)):
                function = lines[2 * index]
                labels[address] = (
                    f"{function} [user:{os.path.basename(path)}]"
                    if function != "??"
                    else f"[user {os.path.basename(path)}+{virtual:#x}: no symbol]"
                )
        except (OSError, ValueError, struct.error, subprocess.SubprocessError) as error:
            print(f"Warning: user symbols unavailable for {path!r}: {error}", file=sys.stderr)
    return labels


def kernel_symbols(addresses, boot_id):
    """<summary>Resolve kernel addresses only against readable symbols from the same boot.</summary>"""
    labels = {address: f"[kernel {address:#x}: unresolved]" for address in addresses}
    if not addresses:
        return labels
    try:
        current_boot = Path("/proc/sys/kernel/random/boot_id").read_text().strip()
        if current_boot != boot_id:
            raise ValueError("snapshot and current kernel have different boot IDs")
        symbols = []
        with open("/proc/kallsyms", encoding="utf-8", errors="replace") as source:
            for line in source:
                fields = line.split()
                if len(fields) >= 3 and fields[1] in ("t", "T", "w", "W"):
                    address = int(fields[0], 16)
                    if address:
                        module = f" {fields[3]}" if len(fields) > 3 else ""
                        symbols.append((address, fields[2] + module))
        if not symbols:
            raise ValueError("kallsyms addresses are hidden or no text symbols are readable")
        symbols.sort()
        starts = [item[0] for item in symbols]
        for address in addresses:
            index = bisect.bisect_right(starts, address) - 1
            if index >= 0:
                _, name = symbols[index]
                # Group by function rather than splitting a flame into every
                # distinct sampled instruction offset within that function.
                labels[address] = f"{name} [kernel]"
    except (OSError, ValueError) as error:
        print(f"Warning: kernel symbolization unavailable: {error}", file=sys.stderr)
    return labels


def clean_frame(label):
    """<summary>Make a frame safe for folded-stack separators and XML text encoding.</summary>"""
    return "".join(
        " " if character in ";\r\n\t" else
        "?" if ord(character) < 32 or 0xD800 <= ord(character) <= 0xDFFF
        or ord(character) in (0xFFFE, 0xFFFF) else character
        for character in label
    )


def resolved_stack(snapshot, stack_id, mode, labels):
    """<summary>Reverse a captured call chain to root-first frames, exposing unavailable stacks.</summary>"""
    if stack_id < 0:
        error = errno.errorcode.get(-stack_id, f"errno {-stack_id}")
        return [f"[{mode} stack unavailable: {error} ({stack_id})]"]
    if str(stack_id) not in snapshot["stacks"]:
        raise ValueError(f"Profile references absent stack ID {stack_id}")
    addresses = stack_addresses(snapshot, stack_id)
    if not addresses:
        return [f"[{mode} stack empty]"]
    return [clean_frame(labels[address]) for address in reversed(addresses)]


def folded_profiles(snapshot, user_labels, kernel_labels):
    """<summary>Build separate sample-weighted CPU and nanosecond-weighted off-CPU stacks.</summary>"""
    cpu = defaultdict(int)
    offcpu = defaultdict(int)
    for record in snapshot["profiles"]:
        if record["kind"] not in (1, 2) or record["count"] < 0 or record["time_ns"] < 0:
            raise ValueError("Invalid profile kind or negative profile weight")
        frames = (
            [f"pid {snapshot['pid']}"]
            + resolved_stack(snapshot, record["user_stack"], "user", user_labels)
            + resolved_stack(snapshot, record["kernel_stack"], "kernel", kernel_labels)
        )
        destination = cpu if record["kind"] == 1 else offcpu
        weight = record["count"] if record["kind"] == 1 else record["time_ns"]
        if weight:
            destination[tuple(frames)] += weight
    return dict(cpu), dict(offcpu)


def flame_svg(rows, title, unit):
    """<summary>Render weighted prefix-tree rectangles as a self-contained, script-free SVG.</summary>"""
    root = {"weight": 0, "children": {}}
    maximum_depth = 0
    for frames, weight in rows.items():
        root["weight"] += weight
        node = root
        maximum_depth = max(maximum_depth, len(frames))
        for frame in frames:
            node = node["children"].setdefault(frame, {"weight": 0, "children": {}})
            node["weight"] += weight
    height = 88 + 22 * maximum_depth
    total = root["weight"]
    output = [
        f'<svg xmlns="http://www.w3.org/2000/svg" width="1200" height="{height}" '
        f'viewBox="0 0 1200 {height}">',
        '<rect width="100%" height="100%" fill="#fafafa"/>',
        f'<text x="12" y="24" font-family="sans-serif" font-size="16">{html.escape(title)}</text>',
        f'<text x="12" y="45" font-family="sans-serif" font-size="12">'
        f'Total: {total:,} {html.escape(unit)}. Width = inclusive weight; hover for details.</text>',
    ]

    def draw(node, left, depth):
        """<summary>Draw sorted child spans within their parent's proportional width.</summary>"""
        for frame, child in sorted(node["children"].items()):
            width = 1176 * child["weight"] / total
            top = height - 24 - 22 * (depth + 1)
            color = zlib.crc32(frame.encode("utf-8"))
            fill = f"rgb({190 + color % 60},{120 + (color >> 8) % 80},{75 + (color >> 16) % 60})"
            tooltip = html.escape(
                f"{frame}: {child['weight']:,} {unit} ({100 * child['weight'] / total:.2f}%)"
            )
            output.append(
                f'<g><title>{tooltip}</title><rect x="{left:.3f}" y="{top}" '
                f'width="{width:.3f}" height="20" fill="{fill}" stroke="white" stroke-width="0.5"/>'
            )
            # Estimate text space conservatively rather than letting long names
            # overlap unrelated rectangles. Hover retains the complete name.
            characters = int(width / 7) - 2
            if characters > 2:
                label = frame if len(frame) <= characters else frame[:characters - 2] + ".."
                output.append(
                    f'<text x="{left + 3:.3f}" y="{top + 14}" '
                    f'font-family="monospace" font-size="11">{html.escape(label)}</text>'
                )
            output.append("</g>")
            draw(child, left, depth + 1)
            left += width

    if total:
        draw(root, 12, 0)
    else:
        output.append('<text x="12" y="70" font-family="sans-serif">No observations recorded.</text>')
    output.append("</svg>")
    return "\n".join(output)


def write_report(snapshot, directory):
    """<summary>Resolve referenced frames and write two graphs, folded stacks, and diagnostics.</summary>"""
    mappings = parse_mappings(bytes.fromhex(snapshot["maps_hex"]))
    print(
        "Symbolization assumes unchanged executable mappings/binaries and kernel modules. "
        "Do not use exec/dlopen/JIT or replaced/in-place-modified binaries during capture.",
        file=sys.stderr,
    )
    users = user_symbols(needed_addresses(snapshot, "user_stack"), mappings)
    kernels = kernel_symbols(needed_addresses(snapshot, "kernel_stack"), snapshot["boot_id"])
    cpu, offcpu = folded_profiles(snapshot, users, kernels)
    directory.mkdir(parents=True, exist_ok=True)
    for name, rows, title, unit in (
        ("cpu", cpu, "CPU stack samples", "samples"),
        ("offcpu", offcpu, "Off-CPU time by switch-out stack", "nanoseconds"),
    ):
        folded = "".join(f"{';'.join(frames)} {weight}\n" for frames, weight in sorted(rows.items()))
        (directory / f"{name}.folded").write_text(folded, encoding="utf-8")
        (directory / f"{name}.svg").write_text(flame_svg(rows, title, unit), encoding="utf-8")

    details = {
        key: snapshot[key] for key in
        ("pid", "start_ticks", "frequency_hz", "elapsed_ns", "running",
         "pending_at_stop", "diagnostics")
    }
    (directory / "index.html").write_text(
        '<!doctype html><meta charset="utf-8"><title>Native CPU/off-CPU profile</title>'
        '<h1>Native CPU/off-CPU profile</h1>'
        '<p>Cumulative snapshot; CPU weights are samples, off-CPU weights are nanoseconds. '
        'Off-CPU includes runnable scheduling delay and is not an I/O-only measurement. '
        'Unfinished intervals are excluded. Symbolization assumes unchanged mappings/files/modules.</p>'
        f'<pre>{html.escape(json.dumps(details, indent=2))}</pre>'
        f'<h2>CPU</h2><object type="image/svg+xml" data="cpu.svg" width="1200" '
        f'height="{88 + 22 * max(map(len, cpu), default=0)}"></object>'
        f'<h2>Off-CPU</h2><object type="image/svg+xml" data="offcpu.svg" width="1200" '
        f'height="{88 + 22 * max(map(len, offcpu), default=0)}"></object>',
        encoding="utf-8",
    )
    print(f"CPU: {sum(cpu.values()):,} samples; off-CPU: {sum(offcpu.values()):,} ns.")
    print(f"Diagnostics: {json.dumps(snapshot['diagnostics'], sort_keys=True)}")
    print(f"Open {directory / 'index.html'} or the individual SVG files.")


def main():
    """<summary>Render a supported collector snapshot or report the concrete failure.</summary>"""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("snapshot", type=Path)
    parser.add_argument("--output-dir", type=Path, default=Path("profiles/report"))
    arguments = parser.parse_args()
    try:
        snapshot = json.loads(arguments.snapshot.read_text(encoding="utf-8"))
        required = (
            "pid", "start_ticks", "frequency_hz", "elapsed_ns", "running",
            "boot_id", "maps_hex", "profiles", "stacks", "pending_at_stop", "diagnostics",
        )
        if snapshot.get("version") != 1 or any(key not in snapshot for key in required):
            raise ValueError("Unsupported or incomplete native-profile snapshot")
        write_report(snapshot, arguments.output_dir)
    except (OSError, ValueError, KeyError, TypeError) as error:
        print(f"Report failed: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
