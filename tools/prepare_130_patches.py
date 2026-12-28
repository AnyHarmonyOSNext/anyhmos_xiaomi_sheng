#!/usr/bin/env python3
"""Extract GEM-W00 7.0.0.130(SP12) donor inputs and relocate all 17 ELF patch recipes."""

from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import struct
import subprocess
from pathlib import Path

from elftools.elf.elffile import ELFFile

REPO = Path(__file__).resolve().parents[1]
RECIPE_SRC = REPO / "patches/donor/gem-w00-111-sp12"
D111 = Path()
D130 = Path()
OUT = Path()
DONOR_IN = Path()
RECIPES_OUT = Path()
PATCHED_OUT = Path()
DUMP_EROFS = shutil.which("dump.erofs") or "dump.erofs"

DONOR_EXTRA_FILES = [
    "/system/lib64/libaccountmgr.z.so",
    "/system/lib64/chipset-sdk/libhukssdk.z.so",
    "/system/lib64/chipset-sdk-sp/libcrypto_openssl.z.so",
    "/sys_prod/etc/param/hw_defaults.para",
    "/sys_prod/etc/graphic/hgm_policy_config.xml",
    "/system/etc/sandbox/appdata-sandbox.json",
    "/system/etc/sandbox/appdata-sandbox-isolated.json",
    "/system/etc/init/task_manager_service.cfg",
    "/system/profile/task_manager_service.json",
    "/system/etc/init/huawei_id_svc.cfg",
    "/system/profile/huawei_id_svc.json",
    "/system/lib64/libhuaweiid_svc.z.so",
    "/system/etc/init/samgr_standard.cfg",
    "/system/etc/passwd",
    "/system/etc/group",
]


def sha(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def erofs_cat(base_dir: Path, vpath: str) -> bytes:
    part = vpath.split("/")[1]
    rel = vpath if part == "system" else "/" + vpath.split("/", 2)[2]
    return subprocess.check_output(
        [DUMP_EROFS, "--cat", f"--path={rel}", str(base_dir / f"{part}.img")]
    )


def va_to_foff(blob: bytes, vaddr: int) -> int:
    import io

    elf = ELFFile(io.BytesIO(blob))
    for seg in elf.iter_segments():
        if seg["p_type"] != "PT_LOAD":
            continue
        p_va = seg["p_vaddr"]
        p_fsz = seg["p_filesz"]
        if p_va <= vaddr < p_va + p_fsz:
            return seg["p_offset"] + (vaddr - p_va)
    raise ValueError(f"vaddr {hex(vaddr)} not inside any PT_LOAD segment")


def norm_insn(word: int) -> int:
    if (word & 0x7C000000) == 0x14000000:
        return word & 0xFC000000
    if (word & 0x1F000000) == 0x10000000:
        return word & 0x9F00001F
    if (word & 0x1F800000) == 0x11000000:
        return word & 0xFFC003FF
    if (word & 0x3B000000) == 0x39000000:
        return word & 0xFFC003FF
    if (word & 0x7E000000) == 0x34000000:
        return word & 0xFF00001F
    if (word & 0xFF000010) == 0x54000000:
        return word & 0xFF00001F
    return word


def find_reloc(b111: bytes, b130: bytes, off: int, before_bytes: bytes) -> tuple[str, int]:
    if len(before_bytes) != 4 or all(32 <= c < 127 or c == 0 for c in before_bytes):
        if b130.count(before_bytes) == 1:
            return ("unique_str", b130.index(before_bytes))
        ctx = b111[max(0, off - 16) : off + len(before_bytes) + 16]
        if b130.count(ctx) == 1:
            return ("ctx32_str", b130.index(ctx) + (off - max(0, off - 16)))
    lo = max(0, off - 24)
    hi = min(len(b111), off + len(before_bytes) + 24)
    win = b111[lo:hi]
    if b130.count(win) == 1:
        return ("exact_win52", b130.index(win) + (off - lo))
    if off % 4 == 0 and len(before_bytes) == 4:
        half = 6
        if off >= half * 4 and off + (half + 1) * 4 <= len(b111):
            pat = [norm_insn(struct.unpack_from("<I", b111, off + (k - half) * 4)[0]) for k in range(13)]
            hits = []
            pos = 0
            while True:
                idx = b130.find(before_bytes, pos)
                if idx < 0:
                    break
                pos = idx + 1
                if idx % 4 != 0 or idx < half * 4 or idx + (half + 1) * 4 > len(b130):
                    continue
                cand = [norm_insn(struct.unpack_from("<I", b130, idx + (k - half) * 4)[0]) for k in range(13)]
                if cand == pat:
                    hits.append(idx)
            if len(hits) == 1:
                return ("norm_aarch64_13", hits[0])
    raise RuntimeError(f"Failed to relocate offset {off} ({before_bytes.hex()})")


def main() -> None:
    global D111, D130, OUT, DONOR_IN, RECIPES_OUT, PATCHED_OUT, DUMP_EROFS
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--d111", type=Path, required=True, help="Extracted GEM-W00 111(SP12) base/ dir")
    parser.add_argument("--d130", type=Path, required=True, help="Extracted GEM-W00 130(SP12) base/ dir")
    parser.add_argument("--out", type=Path, required=True, help="Output directory (donor_inputs, recipes_130, patched)")
    parser.add_argument("--dump-erofs", default=shutil.which("dump.erofs") or "dump.erofs", help="Path to dump.erofs")
    args = parser.parse_args()
    D111 = args.d111.resolve()
    D130 = args.d130.resolve()
    OUT = args.out.resolve()
    DONOR_IN = OUT / "donor_inputs"
    RECIPES_OUT = OUT / "recipes_130"
    PATCHED_OUT = OUT / "patched"
    DUMP_EROFS = args.dump_erofs

    DONOR_IN.mkdir(parents=True, exist_ok=True)
    RECIPES_OUT.mkdir(parents=True, exist_ok=True)
    PATCHED_OUT.mkdir(parents=True, exist_ok=True)

    # 1. Extract extra donor inputs from 130(SP12)
    for vp in DONOR_EXTRA_FILES:
        data = erofs_cat(D130, vp)
        dst = DONOR_IN / vp.lstrip("/")
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)
        print(f"EXTRACTED {vp} ({len(data)} B, sha256={sha(data)[:16]})")

    # 2. Relocate and verify all 17 ELF recipes
    summary = []
    for rp in sorted(RECIPE_SRC.glob("*.json")):
        r111 = json.loads(rp.read_text(encoding="utf-8"))
        vp = r111["path"]
        b111 = erofs_cat(D111, vp)
        assert sha(b111) == r111["input_sha256"], f"111 hash mismatch: {vp}"
        b130 = erofs_cat(D130, vp)
        dst_in = DONOR_IN / vp.lstrip("/")
        dst_in.parent.mkdir(parents=True, exist_ok=True)
        dst_in.write_bytes(b130)

        new_changes = []
        evidence = []

        if rp.name == "libdevicestatus_service.z.so.json":
            sites = [
                (0x80D98, "77010094", "1f2003d5", "DeviceStatusService::OnStart call 1"),
                (0x80DAC, "db010094", "1f2003d5", "DeviceStatusService::OnStart call 2"),
            ]
            for va, bef_hex, aft_hex, desc in sites:
                off = va_to_foff(b130, va)
                bef = bytes.fromhex(bef_hex)
                aft = bytes.fromhex(aft_hex)
                actual = b130[off : off + len(bef)]
                assert actual == bef, f"{rp.name} @{hex(va)}->{off}: got {actual.hex()}, expected {bef_hex}"
                new_changes.append({"offset": off, "before": bef_hex, "after": aft_hex})
                evidence.append({"kind": "disasm_verified_vaddr", "vaddr": hex(va), "offset": off, "desc": desc})

        elif rp.name == "librender_service_base.z.so.json":
            o0 = va_to_foff(b130, 0x44419C)
            o2 = va_to_foff(b130, 0x3F4904)
            sites = [
                (o0, "21008052", "01008052", "CommitTransaction sync flag (vaddr 0x44419c)"),
                (4147148, "09009052", "09008452", "CreateVkImage exact_win52"),
                (o2, "e9008052", "e9028052", "MakeBackendTextureFromNativeBuffer (vaddr 0x3f4904)"),
            ]
            for off, bef_hex, aft_hex, desc in sites:
                bef = bytes.fromhex(bef_hex)
                actual = b130[off : off + len(bef)]
                assert actual == bef, f"{rp.name} @{off}: got {actual.hex()}, expected {bef_hex}"
                new_changes.append({"offset": off, "before": bef_hex, "after": aft_hex})
                evidence.append({"kind": "disasm_verified", "offset": off, "desc": desc})

        elif rp.name == "libwifi_sdk.z.so.json":
            kind0, off0 = find_reloc(b111, b130, r111["changes"][0]["offset"], bytes.fromhex(r111["changes"][0]["before"]))
            off1 = va_to_foff(b130, 0x4EA14)
            sites = [
                (off0, r111["changes"][0]["before"], r111["changes"][0]["after"], kind0),
                (off1, "dbc80094", "1b000014", "disasm_verified_vaddr 0x4ea14->0x4ea80"),
            ]
            for off, bef_hex, aft_hex, desc in sites:
                bef = bytes.fromhex(bef_hex)
                actual = b130[off : off + len(bef)]
                assert actual == bef, f"{rp.name} @{off}: got {actual.hex()}, expected {bef_hex}"
                new_changes.append({"offset": off, "before": bef_hex, "after": aft_hex})
                evidence.append({"kind": desc, "offset": off})

        elif rp.name == "libmemmgrservice.z.so.json":
            off0 = 1269028
            aft0 = bytes.fromhex(r111["changes"][0]["after"])
            assert len(aft0) == 348
            bef0 = b130[off0 : off0 + len(aft0)]
            assert bef0[:4] == bytes.fromhex("7f2303d5"), f"memmgr start != pacibsp: {bef0[:4].hex()}"
            assert bytes.fromhex("01a089520101b072") in bef0, "memmgr ioctl 0x80084d00 missing"
            assert b130[off0 + len(aft0) : off0 + len(aft0) + 4] == bytes.fromhex("7f2303d5"), "next func != pacibsp"
            off1 = 1632212
            bef1 = b130[off1 : off1 + 4]
            assert bef1 == bytes.fromhex("1c190194"), f"memmgr hook got {bef1.hex()}, expected 1c190194"
            new_changes = [
                {"offset": off0, "before": bef0.hex(), "after": aft0.hex()},
                {"offset": off1, "before": "1c190194", "after": "03000014"},
            ]
            evidence = [
                {"kind": "disasm_verified_helper_replacement", "offset": off0, "bytes": len(aft0)},
                {"kind": "disasm_verified_startup_hook", "offset": off1},
            ]

        else:
            for ch in r111["changes"]:
                bef = bytes.fromhex(ch["before"])
                kind, off = find_reloc(b111, b130, ch["offset"], bef)
                actual = b130[off : off + len(bef)]
                assert actual == bef, f"{rp.name} @{off} mismatch"
                new_changes.append({"offset": off, "before": ch["before"], "after": ch["after"]})
                evidence.append({"kind": kind, "old_offset": ch["offset"], "new_offset": off})

        # Apply and verify
        patched = bytearray(b130)
        for ch in new_changes:
            at = ch["offset"]
            bef = bytes.fromhex(ch["before"])
            aft = bytes.fromhex(ch["after"])
            assert len(bef) == len(aft), f"{rp.name} len mismatch"
            assert patched[at : at + len(bef)] == bef, f"{rp.name} pre-write mismatch"
            patched[at : at + len(aft)] = aft
        patched_bytes = bytes(patched)
        out_sha = sha(patched_bytes)
        in_sha = sha(b130)

        new_recipe = {
            "path": vp,
            "donor": "GEM-LGRP3-CHN 207.0.0.130(SP12)",
            "input_sha256": in_sha,
            "output_sha256": out_sha,
            "changes": new_changes,
            "relocation_evidence": evidence,
            "device_validated": False,
        }
        (RECIPES_OUT / rp.name).write_text(json.dumps(new_recipe, indent=2) + "\n", encoding="utf-8")
        dst_patched = PATCHED_OUT / vp.lstrip("/")
        dst_patched.parent.mkdir(parents=True, exist_ok=True)
        dst_patched.write_bytes(patched_bytes)
        summary.append({"recipe": rp.name, "path": vp, "in_sha256": in_sha, "out_sha256": out_sha, "changes": len(new_changes)})
        print(f"PATCHED OK {rp.name:<48} changes={len(new_changes)} in={in_sha[:12]} out={out_sha[:12]}")

    (OUT / "recipes_130_summary.json").write_text(json.dumps(summary, indent=2) + "\n", encoding="utf-8")
    print(f"\nALL {len(summary)}/17 RECIPES VERIFIED & PATCHED FOR GEM-W00 7.0.0.130(SP12)!")


if __name__ == "__main__":
    main()
