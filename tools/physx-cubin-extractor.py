#!/usr/bin/env python3
"""Extract embedded 32-bit NVIDIA cubin ELF objects from PhysXCore.dll."""
from __future__ import annotations
import argparse
import json
import re
import struct
from pathlib import Path

ELF_MAGIC = b"\x7fELF"
CUDA_ELF_MACHINE = 0x00BE


def cstr(buf: bytes, off: int) -> str:
    if off < 0 or off >= len(buf):
        return ""
    end = buf.find(b"\0", off)
    if end < 0:
        end = len(buf)
    return buf[off:end].decode("utf-8", "replace")


def parse_elf(data: bytes):
    if len(data) < 52 or data[:7] != ELF_MAGIC + b"\x01\x01\x01":
        raise ValueError("not a 32-bit little-endian ELF")
    e_type, machine = struct.unpack_from("<HH", data, 16)
    e_flags = struct.unpack_from("<I", data, 36)[0]
    shoff = struct.unpack_from("<I", data, 32)[0]
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 46)
    if machine != CUDA_ELF_MACHINE or shentsize != 40 or not shnum or shstrndx >= shnum:
        raise ValueError("not a supported NVIDIA cubin ELF")

    sections = [
        struct.unpack_from("<IIIIIIIIII", data, shoff + i * shentsize)
        for i in range(shnum)
    ]
    shstr_hdr = sections[shstrndx]
    shstr = data[shstr_hdr[4]:shstr_hdr[4] + shstr_hdr[5]]
    names = [cstr(shstr, section[0]) for section in sections]
    end = max([52] + [
        section[4] + section[5] for section in sections if section[1] != 8
    ])

    symbols = []
    for section in sections:
        if section[1] != 2 or section[9] != 16 or section[6] >= len(sections):
            continue
        strings_hdr = sections[section[6]]
        strings = data[strings_hdr[4]:strings_hdr[4] + strings_hdr[5]]
        for off in range(section[4], section[4] + section[5], 16):
            name, value, size, info, other, shndx = struct.unpack_from("<IIIBBH", data, off)
            if name and shndx and (info >> 4) == 1 and (info & 15) == 2:
                symbols.append({
                    "name": cstr(strings, name),
                    "value": value,
                    "size": size,
                    "section": shndx,
                })

    text_sections = [
        {"name": names[i], "offset": section[4], "size": section[5]}
        for i, section in enumerate(sections)
        if names[i].startswith(".text") and section[1] == 1
    ]
    return end, {"e_flags": e_flags, "symbols": symbols, "text_sections": text_sections}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("dll", type=Path, help="Alice PhysXCore.dll")
    parser.add_argument("-o", "--output", type=Path, default=Path("physx-cubins"))
    args = parser.parse_args()

    blob = args.dll.read_bytes()
    args.output.mkdir(parents=True, exist_ok=True)
    starts = []
    pos = 0
    while True:
        pos = blob.find(ELF_MAGIC, pos)
        if pos < 0:
            break
        starts.append(pos)
        pos += 4

    records = []
    current_source = ""
    architecture_flags = {0x140014: "sm20", 0xA000A: "sm10", 0xB000B: "sm11"}
    for index, start in enumerate(starts):
        try:
            size, metadata = parse_elf(blob[start:])
        except (ValueError, struct.error):
            continue

        previous_path = blob.rfind(b"../../gpu/cuda/", max(0, start - 4096), start)
        if previous_path >= 0:
            path_end = blob.find(b"\0", previous_path, start)
            candidate = blob[previous_path:path_end].decode("ascii", "replace")
            if candidate.endswith(".cu"):
                current_source = candidate

        symbols = [symbol for symbol in metadata["symbols"] if symbol["name"]]
        kernel = symbols[0]["name"] if symbols else f"cubin_{index:02d}"
        flags = metadata["e_flags"]
        architecture = architecture_flags.get(flags, f"flags_{flags:08x}")
        safe_name = re.sub(r"[^A-Za-z0-9_.-]+", "_", kernel)[:90]
        filename = f"{index:02d}_{safe_name}_{architecture}.elf"
        (args.output / filename).write_bytes(blob[start:start + size])
        records.append({
            "index": index,
            "dll_file_offset": start,
            "size": size,
            "source": current_source,
            "kernel_symbol": kernel,
            "architecture": architecture,
            "e_flags": f"0x{flags:08X}",
            "file": filename,
            "text_sections": metadata["text_sections"],
        })

    (args.output / "inventory.json").write_text(json.dumps(records, indent=2) + "\n")
    print(f"Extracted {len(records)} cubin ELF objects from {args.dll}; output: {args.output}")
    for record in records:
        print(f"{record['architecture']:>5}  {record['kernel_symbol']}  <- {record['source']}")


if __name__ == "__main__":
    main()
