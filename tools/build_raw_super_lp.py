#!/usr/bin/env python3
"""Build and readback-verify a raw 11.000 GiB Android liblp v10.2 super image."""

from __future__ import annotations

import argparse
import hashlib
import json
import struct
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[1]
D130 = Path()
WORK = Path()
OUT = Path()

sys.path.insert(0, str(REPO / "tools"))
import android_sparse

SUPER_BYTES = 11811160064  # 11.000 GiB
SECTOR = 512
ALIGN = 1048576  # 1 MiB
FIRST_LOGICAL_SECTOR = 2048  # 1 MiB
METADATA_MAX_SIZE = 65536
METADATA_SLOTS = 3
LOGICAL_BLOCK_SIZE = 4096
VENDOR_DLKM_SHA256 = "b617bef0e6faba021f02a032b67ae39b51b11c5a8d49ad76e3c865d67846bd3f"


def align_up(value: int, alignment: int) -> int:
    return (value + alignment - 1) // alignment * alignment


def file_sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(4 * 1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest()


class RawImage:
    def __init__(self, path: Path):
        self.path = Path(path)
        self.size = self.path.stat().st_size
        self.file = self.path.open("rb")

    def read_at(self, offset: int, length: int) -> bytes:
        self.file.seek(offset)
        data = self.file.read(length)
        if len(data) != length:
            raise ValueError(f"Short read at {offset} len {length}")
        return data

    def hash_range(self, offset: int, length: int) -> str:
        h = hashlib.sha256()
        self.file.seek(offset)
        rem = length
        while rem:
            b = self.file.read(min(rem, 4 * 1024 * 1024))
            if not b:
                raise ValueError("Unexpected EOF during hash_range")
            h.update(b)
            rem -= len(b)
        return h.hexdigest()

    def close(self) -> None:
        self.file.close()


def pack_name(s: str) -> bytes:
    b = s.encode("ascii")
    if len(b) > 36:
        raise ValueError(f"LP name too long: {s}")
    return b + bytes(36 - len(b))


def build_lp_metadata(sources: list[tuple[str, Path]]) -> tuple[bytes, bytes, list[tuple[str, Path, int, int]]]:
    # Lay out _a partitions sequentially starting at FIRST_LOGICAL_SECTOR, 1 MiB aligned
    cursor_byte = FIRST_LOGICAL_SECTOR * SECTOR
    placements = []  # (name, path, start_byte, padded_bytes)
    part_entries = []
    ext_entries = []

    for name, path in sources:
        raw_sz = path.stat().st_size
        padded_sz = align_up(raw_sz, 4096)
        start_byte = align_up(cursor_byte, ALIGN)
        num_sectors = padded_sz // SECTOR
        start_sector = start_byte // SECTOR
        first_ext = len(ext_entries)
        ext_entries.append(struct.pack("<QIQI", num_sectors, 0, start_sector, 0))
        part_entries.append(struct.pack("<36sIIII", pack_name(f"{name}_a"), 0, first_ext, 1, 1))
        placements.append((name, path, start_byte, padded_sz))
        cursor_byte = start_byte + padded_sz
        if cursor_byte > SUPER_BYTES:
            raise ValueError(f"Super overflow at {name}: {cursor_byte} > {SUPER_BYTES}")

    for name, _ in sources:
        part_entries.append(struct.pack("<36sIIII", pack_name(f"{name}_b"), 0, 0, 0, 2))

    grp_entries = [
        struct.pack("<36sIQ", pack_name("default"), 0, 0),
        struct.pack("<36sIQ", pack_name("qti_dynamic_partitions_a"), 0, SUPER_BYTES),
        struct.pack("<36sIQ", pack_name("qti_dynamic_partitions_b"), 0, SUPER_BYTES),
    ]
    dev_entries = [
        struct.pack(
            "<QIIQ36sI",
            FIRST_LOGICAL_SECTOR,
            ALIGN,
            0,
            SUPER_BYTES,
            pack_name("super"),
            0,
        )
    ]

    p_bytes = b"".join(part_entries)
    e_bytes = b"".join(ext_entries)
    g_bytes = b"".join(grp_entries)
    d_bytes = b"".join(dev_entries)

    p_off = 0
    e_off = p_off + len(p_bytes)
    g_off = e_off + len(e_bytes)
    d_off = g_off + len(g_bytes)
    tables = p_bytes + e_bytes + g_bytes + d_bytes
    tables_sha = hashlib.sha256(tables).digest()

    header_size = 256
    hdr = bytearray(header_size)
    struct.pack_into("<IHH", hdr, 0, 0x414C5030, 10, 2)
    struct.pack_into("<I", hdr, 8, header_size)
    # 12..44 = header_checksum (zeroed while hashing)
    struct.pack_into("<I", hdr, 44, len(tables))
    hdr[48:80] = tables_sha
    struct.pack_into("<III", hdr, 80, p_off, len(part_entries), 52)
    struct.pack_into("<III", hdr, 92, e_off, len(ext_entries), 24)
    struct.pack_into("<III", hdr, 104, g_off, len(grp_entries), 48)
    struct.pack_into("<III", hdr, 116, d_off, len(dev_entries), 64)
    struct.pack_into("<I", hdr, 128, 1)  # LP_HEADER_FLAG_VIRTUAL_AB_DEVICE? Matches testbeta_super.img flags=1
    hdr[12:44] = hashlib.sha256(hdr).digest()

    meta_block = bytes(hdr) + tables
    assert len(meta_block) <= METADATA_MAX_SIZE
    meta_padded = meta_block + bytes(METADATA_MAX_SIZE - len(meta_block))

    # Geometry (52 bytes inside 4096-byte slot)
    geom = bytearray(52)
    struct.pack_into("<II", geom, 0, 0x616C4467, 52)
    # 8..40 checksum
    struct.pack_into("<III", geom, 40, METADATA_MAX_SIZE, METADATA_SLOTS, LOGICAL_BLOCK_SIZE)
    geom[8:40] = hashlib.sha256(geom).digest()
    geom_padded = bytes(geom) + bytes(4096 - len(geom))

    return geom_padded, meta_padded, placements


def main() -> None:
    global D130, WORK, OUT
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--d130", type=Path, required=True, help="Extracted GEM-W00 130(SP12) base/ dir")
    parser.add_argument("--vendor-dlkm", type=Path, default=None, help="Path to stock vendor_dlkm.img (default: <work>/vendor_dlkm.img)")
    parser.add_argument("--work", type=Path, required=True, help="Work dir containing preload-placeholder.img")
    parser.add_argument("--out", type=Path, required=True, help="Output directory for super_hmos_130.img")
    args = parser.parse_args()
    D130 = args.d130.resolve()
    WORK = args.work.resolve()
    OUT = args.out.resolve()
    OUT.mkdir(parents=True, exist_ok=True)
    dlkm = args.vendor_dlkm.resolve() if args.vendor_dlkm else (WORK / "vendor_dlkm.img")
    assert file_sha256(dlkm) == VENDOR_DLKM_SHA256, "vendor_dlkm hash mismatch"

    sources = [
        ("preload", WORK / "preload-placeholder.img"),
        ("system", D130 / "system.img"),
        ("sys_prod", D130 / "sys_prod.img"),
        ("vendor", D130 / "vendor.img"),
        ("vendor_dlkm", dlkm),
    ]
    for name, path in sources:
        assert path.exists(), f"Missing {name}: {path}"

    # Verify extracted donor hashes from extraction-report.json
    ext_report = json.loads((D130 / "extraction-report.json").read_text(encoding="utf-8"))
    expected_hashes = {
        "vendor_dlkm": VENDOR_DLKM_SHA256,
        "preload": file_sha256(WORK / "preload-placeholder.img"),
    }
    for name in ("system", "sys_prod", "vendor"):
        rec = next(c for c in ext_report["components"] if c["name"] == name)
        assert rec["hash_verified"] and rec["extracted"]
        expected_hashes[name] = rec["sha256"]

    geom_padded, meta_padded, placements = build_lp_metadata(sources)
    print("Placements:")
    for name, path, start_b, pad_b in placements:
        print(f"  {name+'_a':<16} off={start_b:>12,} (sec {start_b//512:>9}) raw={path.stat().st_size:>12,} pad={pad_b:>12,}")
    total_end = placements[-1][2] + placements[-1][3]
    print(f"  Total used: {total_end:,} / {SUPER_BYTES:,} ({total_end/1024/1024/1024:.3f} GiB / 11.000 GiB)")

    dest = OUT / "super_hmos_130.img"
    with dest.open("wb") as f:
        f.truncate(SUPER_BYTES)
        # Reserved 4096 bytes at 0
        f.seek(4096)
        f.write(geom_padded)
        f.write(geom_padded)  # backup geometry at 8192
        f.seek(12288)
        for _ in range(METADATA_SLOTS * 2):
            f.write(meta_padded)
        for name, path, start_b, _ in placements:
            f.seek(start_b)
            with path.open("rb") as src:
                for chunk in iter(lambda: src.read(4 * 1024 * 1024), b""):
                    f.write(chunk)
            print(f"  Wrote {name}_a at {start_b:,}", flush=True)

    # Full readback verification using android_sparse.inspect_super
    raw = RawImage(dest)
    layout = android_sparse.inspect_super(raw)
    assert layout["expanded_bytes"] == SUPER_BYTES
    assert layout["devices"][0]["bytes"] == SUPER_BYTES
    assert layout["checksums_and_backups_verified"] is True

    by_name = {p["name"]: p for p in layout["partitions"]}
    for name, path, _, _ in placements:
        p_a = by_name[f"{name}_a"]
        p_b = by_name[f"{name}_b"]
        assert p_b["bytes"] == 0, f"{name}_b not empty"
        assert len(p_a["extents"]) == 1
        start = p_a["extents"][0][2] * 512
        actual_sha = raw.hash_range(start, path.stat().st_size)
        assert actual_sha == expected_hashes[name], f"Readback mismatch {name}: {actual_sha}"
        p_a["content_sha256"] = actual_sha
        p_a["content_readback_verified"] = True
        print(f"  READBACK OK {name}_a sha256={actual_sha}")
    raw.close()

    report = {
        "kind": "sheng-5os-hmos-130-raw-super",
        "donor": "GEM-LGRP3-CHN 207.0.0.130(SP12)",
        "super_bytes": SUPER_BYTES,
        "layout": layout,
    }
    (OUT / "super_hmos_130.layout.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    print("SUPER_HMOS_130_BUILD_AND_READBACK_OK")


if __name__ == "__main__":
    main()
