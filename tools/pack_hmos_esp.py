#!/usr/bin/env python3
"""
pack_hmos_esp.py - Pack HarmonyOS 7 (GKI 5.15.178) into \\EFI\\HarmonyOS\\ for
pure Slot-A UEFI direct boot on Xiaomi Pad 6S Pro (sheng / Sharky Boot Menu).

Pure Python 3 stdlib (zero external dependencies).

Outputs:
  <out-dir>/Image       Raw ARM64 Linux Image extracted from boot_hmos.img
  <out-dir>/initrd.img  vendor_ramdisk + init_ramdisk + #BOOTCONFIG trailer
  <out-dir>/hmos.dtb    (when --fdt given) ABL FDT with 8-byte /chosen/linux,initrd-{start,end}
                        and optional /chosen/bootargs from --cmdline
  <out-dir>/SHA256SUMS  SHA-256 manifest of generated files
"""
from __future__ import annotations

import argparse
import gzip
import hashlib
import struct
import subprocess
import sys
from pathlib import Path

BASE_DIR = Path(__file__).resolve().parent.parent
DEFAULT_BOOT = BASE_DIR / "out" / "boot_hmos.img"
DEFAULT_VENDOR_BOOT = BASE_DIR / "out" / "vendor_boot_hmos_130_5os.img"
DEFAULT_INIT_BOOT = BASE_DIR / "out" / "init_boot_hmos.img"
DEFAULT_OUT_DIR = BASE_DIR / "out" / "esp_harmonyos"

FDT_MAGIC = 0xD00DFEED
FDT_BEGIN_NODE = 1
FDT_END_NODE = 2
FDT_PROP = 3
FDT_NOP = 4
FDT_END = 9


def align_up(v: int, a: int) -> int:
    return (v + (a - 1)) & ~(a - 1)


def align4(b: bytes) -> bytes:
    rem = len(b) & 3
    return b + (b"\x00" * (4 - rem) if rem else b"")


def sha256_bytes(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def extract_arm64_image(boot_img_path: Path) -> bytes:
    data = boot_img_path.read_bytes()
    if len(data) < 8192 or data[:8] != b"ANDROID!":
        raise ValueError(f"{boot_img_path}: not a valid Android boot image")
    ksize = struct.unpack_from("<I", data, 8)[0]
    hdr_ver = struct.unpack_from("<I", data, 40)[0]
    if hdr_ver < 3:
        pg = struct.unpack_from("<I", data, 36)[0]
    else:
        pg = 4096
    if ksize < 64 or pg + ksize > len(data):
        raise ValueError(f"{boot_img_path}: invalid kernel size={ksize} (ver={hdr_ver}, len={len(data)})")
    image = data[pg:pg + ksize]
    if image[0x38:0x3C] != b"ARM\x64":
        raise ValueError(f"{boot_img_path}: extracted kernel lacks ARM64 'ARM\\x64' magic at +0x38")
    return image


def extract_init_ramdisk(init_boot_path: Path) -> bytes:
    data = init_boot_path.read_bytes()
    if len(data) < 4096 or data[:8] != b"ANDROID!":
        raise ValueError(f"{init_boot_path}: not a valid Android init_boot image")
    ksize, rsize = struct.unpack_from("<II", data, 8)
    hdr_ver = struct.unpack_from("<I", data, 40)[0]
    if hdr_ver < 3:
        pg = struct.unpack_from("<I", data, 36)[0]
    else:
        pg = 4096
    if rsize == 0:
        raise ValueError(f"{init_boot_path}: ramdisk_size is 0")
    k_end = pg + align_up(ksize, pg)
    if k_end + rsize > len(data):
        raise ValueError(f"{init_boot_path}: ramdisk truncated ({k_end + rsize} > {len(data)})")
    return data[k_end:k_end + rsize]


def extract_vendor_boot_parts(vboot_path: Path) -> tuple[bytes, bytes, str]:
    data = vboot_path.read_bytes()
    if len(data) < 4096 or data[:8] != b"VNDRBOOT":
        raise ValueError(f"{vboot_path}: not a valid vendor_boot image")
    ver, pg, _kaddr, _raddr, rsize = struct.unpack_from("<IIIII", data, 8)
    cmdline = data[28:28 + 2048].split(b"\x00", 1)[0].decode("utf-8", "replace")
    if ver < 4:
        raise ValueError(f"{vboot_path}: expected vendor_boot v4, got v{ver}")
    hdr_sz, dtb_sz, _dtb_addr = struct.unpack_from("<IIQ", data, 2096)
    rtbl_sz, _rtbl_cnt, _rtbl_esz, bcfg_sz = struct.unpack_from("<IIII", data, 2112)

    o_ramdisk = align_up(hdr_sz, pg)
    o_dtb = o_ramdisk + align_up(rsize, pg)
    o_rtbl = o_dtb + align_up(dtb_sz, pg)
    o_bcfg = o_rtbl + align_up(rtbl_sz, pg)

    if o_ramdisk + rsize > len(data):
        raise ValueError(f"{vboot_path}: vendor ramdisk out of bounds")
    if o_bcfg + bcfg_sz > len(data):
        raise ValueError(f"{vboot_path}: bootconfig out of bounds")

    vendor_ramdisk = data[o_ramdisk:o_ramdisk + rsize]
    bootconfig = data[o_bcfg:o_bcfg + bcfg_sz]
    return vendor_ramdisk, bootconfig, cmdline


def decompress_if_lz4_legacy(data: bytes) -> bytes:
    """Decompress an LZ4 legacy archive (magic 02 21 4c 18) to raw CPIO."""
    if data[:4] == b"\x02\x21\x4c\x18":
        return subprocess.check_output(["lz4", "-d", "-c"], input=data)
    return data


def pack_single_gzip_initrd(vendor_rd: bytes, init_rd: bytes, trailer: bytes) -> bytes:
    """Merge vendor_rd + init_rd into one gzip -1 stream with 4-byte NUL padding before #BOOTCONFIG."""
    c1 = decompress_if_lz4_legacy(vendor_rd)
    c2 = decompress_if_lz4_legacy(init_rd)
    gz = gzip.compress(c1 + c2, compresslevel=1)
    return align4(gz) + trailer


def build_bootconfig_trailer(bc_bytes: bytes) -> bytes:
    # Ensure trailing newline before 4-byte NUL padding if non-empty
    clean = bc_bytes.rstrip(b"\x00")
    if clean and not clean.endswith(b"\n"):
        clean += b"\n"
    bc_padded = align4(clean)
    csum = sum(bc_padded) & 0xFFFFFFFF
    return bc_padded + struct.pack("<II12s", len(bc_padded), csum, b"#BOOTCONFIG\n")


def parse_bootconfig_trailer(initrd: bytes) -> tuple[bytes, int, int, bool]:
    if len(initrd) < 20 or initrd[-12:] != b"#BOOTCONFIG\n":
        return b"", 0, 0, False
    sz, csum = struct.unpack_from("<II", initrd, len(initrd) - 20)
    if sz > len(initrd) - 20:
        return b"", sz, csum, False
    bc = initrd[len(initrd) - 20 - sz:len(initrd) - 20]
    ok = (sum(bc) & 0xFFFFFFFF) == csum
    return bc, sz, csum, ok


# ---- Pure Python FDT v17 AST parser & serializer ----

class FdtNode:
    def __init__(self, name: str) -> None:
        self.name = name
        self.props: list[tuple[str, bytes]] = []
        self.children: list[FdtNode] = []

    def get_child(self, name: str) -> FdtNode | None:
        for c in self.children:
            if c.name == name:
                return c
        return None

    def ensure_child(self, name: str) -> FdtNode:
        c = self.get_child(name)
        if c is None:
            c = FdtNode(name)
            self.children.append(c)
        return c

    def set_prop(self, name: str, val: bytes) -> None:
        for i, (k, _v) in enumerate(self.props):
            if k == name:
                self.props[i] = (name, val)
                return
        self.props.append((name, val))


def parse_fdt(fdt: bytes) -> tuple[FdtNode, list[tuple[int, int]], int]:
    if len(fdt) < 40:
        raise ValueError("FDT too short")
    (
        magic,
        totalsize,
        off_struct,
        off_strings,
        off_mem_rsvmap,
        version,
        _last_comp_ver,
        boot_cpuid_phys,
        size_strings,
        size_struct,
    ) = struct.unpack_from(">IIIIIIIIII", fdt, 0)
    if magic != FDT_MAGIC or version < 16 or totalsize > len(fdt):
        raise ValueError(f"Invalid FDT header (magic=0x{magic:x} ver={version} total={totalsize})")
    if off_struct + size_struct > totalsize or off_strings + size_strings > totalsize:
        raise ValueError("FDT section bounds exceed totalsize")

    rsvmap: list[tuple[int, int]] = []
    rp = off_mem_rsvmap
    while rp + 16 <= totalsize:
        addr, sz = struct.unpack_from(">QQ", fdt, rp)
        rp += 16
        if addr == 0 and sz == 0:
            break
        rsvmap.append((addr, sz))

    str_blob = fdt[off_strings:off_strings + size_strings]

    def read_str(off: int) -> str:
        end = str_blob.find(b"\x00", off)
        if end < 0:
            raise ValueError(f"Unterminated FDT string at offset {off}")
        return str_blob[off:end].decode("ascii")

    pos = off_struct
    end = off_struct + size_struct
    stack: list[FdtNode] = []
    root: FdtNode | None = None

    while pos + 4 <= end:
        tok = struct.unpack_from(">I", fdt, pos)[0]
        pos += 4
        if tok == FDT_BEGIN_NODE:
            nul = fdt.find(b"\x00", pos, end)
            if nul < 0:
                raise ValueError("Unterminated FDT node name")
            name = fdt[pos:nul].decode("ascii")
            pos = off_struct + align_up((nul + 1) - off_struct, 4)
            node = FdtNode(name)
            if stack:
                stack[-1].children.append(node)
            else:
                if root is not None:
                    raise ValueError("Multiple FDT root nodes")
                root = node
            stack.append(node)
        elif tok == FDT_END_NODE:
            if not stack:
                raise ValueError("Unbalanced FDT_END_NODE")
            stack.pop()
        elif tok == FDT_PROP:
            if pos + 8 > end or not stack:
                raise ValueError("Malformed FDT_PROP")
            plen, noff = struct.unpack_from(">II", fdt, pos)
            pos += 8
            val = fdt[pos:pos + plen]
            pos += align_up(plen, 4)
            if pos > end:
                raise ValueError("FDT_PROP overflows struct section")
            stack[-1].props.append((read_str(noff), val))
        elif tok == FDT_NOP:
            continue
        elif tok == FDT_END:
            break
        else:
            raise ValueError(f"Unknown FDT token 0x{tok:x} at {pos - 4}")

    if root is None or stack:
        raise ValueError("Incomplete FDT tree")
    return root, rsvmap, boot_cpuid_phys


def serialize_fdt(root: FdtNode, rsvmap: list[tuple[int, int]], boot_cpuid_phys: int) -> bytes:
    strings = bytearray()
    str_cache: dict[str, int] = {}

    def add_str(s: str) -> int:
        if s in str_cache:
            return str_cache[s]
        raw = s.encode("ascii") + b"\x00"
        idx = strings.find(raw)
        if idx >= 0:
            str_cache[s] = idx
            return idx
        off = len(strings)
        strings.extend(raw)
        str_cache[s] = off
        return off

    st = bytearray()

    def emit_node(node: FdtNode) -> None:
        st.extend(struct.pack(">I", FDT_BEGIN_NODE))
        st.extend(align4(node.name.encode("ascii") + b"\x00"))
        for k, v in node.props:
            st.extend(struct.pack(">III", FDT_PROP, len(v), add_str(k)))
            st.extend(align4(v))
        for c in node.children:
            emit_node(c)
        st.extend(struct.pack(">I", FDT_END_NODE))

    emit_node(root)
    st.extend(struct.pack(">I", FDT_END))

    off_mem_rsvmap = 40
    rsv_bytes = bytearray()
    for addr, sz in rsvmap:
        rsv_bytes.extend(struct.pack(">QQ", addr, sz))
    rsv_bytes.extend(struct.pack(">QQ", 0, 0))

    off_struct = off_mem_rsvmap + len(rsv_bytes)
    off_strings = off_struct + len(st)
    totalsize = off_strings + len(strings)

    hdr = struct.pack(
        ">IIIIIIIIII",
        FDT_MAGIC,
        totalsize,
        off_struct,
        off_strings,
        off_mem_rsvmap,
        17,
        16,
        boot_cpuid_phys,
        len(strings),
        len(st),
    )
    return hdr + bytes(rsv_bytes) + bytes(st) + bytes(strings)


def prepare_hmos_fdt(fdt_bytes: bytes, cmdline_override: str | None = None) -> bytes:
    root, rsvmap, boot_cpu = parse_fdt(fdt_bytes)
    chosen = root.ensure_child("chosen")
    # Guarantee 8-byte (64-bit) placeholders so SharkyPatchFdtInitrdInPlace can patch any address
    chosen.set_prop("linux,initrd-start", b"\x00" * 8)
    chosen.set_prop("linux,initrd-end", b"\x00" * 8)

    # Read cont_splash_region (base, size) from /reserved-memory/splash_region
    splash_base, splash_size = 0xB8000000, 0x02B00000
    rsv_mem = root.get_child("reserved-memory")
    if rsv_mem is not None:
        splash_node = rsv_mem.get_child("splash_region")
        if splash_node is not None:
            for k, v in splash_node.props:
                if k == "reg" and len(v) == 16:
                    splash_base, splash_size = struct.unpack(">QQ", v)
                    break

    # Populate reg on every /soc/disp_rdump_region* node so sde_kms_hw_init gets the full
    # cont_splash range and _sde_kms_release_shared_buffer skips __free_pages() on NOMAP pages.
    soc = root.get_child("soc")
    if soc is not None:
        reg_val = struct.pack(">II", splash_base, splash_size)
        for child in soc.children:
            if child.name == "disp_rdump_region" or child.name.startswith("disp_rdump_region@"):
                child.set_prop("reg", reg_val)

    # Extract bootargs (override or existing) and enforce debugpolicy=0x1 + efi=noruntime
    raw_cmd = ""
    if cmdline_override is not None:
        raw_cmd = cmdline_override.strip()
    else:
        for k, v in chosen.props:
            if k == "bootargs":
                raw_cmd = v.rstrip(b"\x00").decode("utf-8", "replace").strip()
                break

    tokens = raw_cmd.split() if raw_cmd else []
    new_tokens: list[str] = []
    saw_dp = False
    saw_efi = False
    for tok in tokens:
        if tok in ("msm_drm.debugpolicy=0x20", "msm_drm.debugpolicy=0x0"):
            if not saw_dp:
                new_tokens.append("msm_drm.debugpolicy=0x1")
                saw_dp = True
        elif tok.startswith("msm_drm.debugpolicy="):
            if not saw_dp:
                new_tokens.append(tok)
                saw_dp = True
        elif tok == "efi=noruntime":
            if not saw_efi:
                new_tokens.append(tok)
                saw_efi = True
        else:
            new_tokens.append(tok)
    if not saw_dp:
        new_tokens.append("msm_drm.debugpolicy=0x1")
    if not saw_efi:
        new_tokens.append("efi=noruntime")

    clean_cmd = " ".join(new_tokens)
    chosen.set_prop("bootargs", clean_cmd.encode("utf-8") + b"\x00")

    out = serialize_fdt(root, rsvmap, boot_cpu)
    if len(out) > 2 * 1024 * 1024:
        raise ValueError(f"Prepared hmos.dtb exceeds 2 MiB limit ({len(out)} bytes)")
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description="Pack HarmonyOS 7 for pure Slot-A UEFI boot (\\EFI\\HarmonyOS\\)")
    ap.add_argument("--boot-img", type=Path, default=DEFAULT_BOOT)
    ap.add_argument("--vendor-boot", type=Path, default=DEFAULT_VENDOR_BOOT)
    ap.add_argument("--init-boot", type=Path, default=DEFAULT_INIT_BOOT)
    ap.add_argument("--bootconfig", type=Path, default=None, help="Live /proc/bootconfig from HarmonyOS 7")
    ap.add_argument("--fdt", type=Path, default=None, help="Live /sys/firmware/fdt from HarmonyOS 7")
    ap.add_argument("--cmdline", type=Path, default=None, help="Live /proc/cmdline from HarmonyOS 7")
    ap.add_argument("--out-dir", type=Path, default=DEFAULT_OUT_DIR)
    args = ap.parse_args()

    out_dir: Path = args.out_dir
    out_dir.mkdir(parents=True, exist_ok=True)

    image = extract_arm64_image(args.boot_img)
    vendor_rd, embedded_bc, vboot_cmd = extract_vendor_boot_parts(args.vendor_boot)
    init_rd = extract_init_ramdisk(args.init_boot)

    if args.bootconfig is not None:
        bc_raw = args.bootconfig.read_bytes()
        bc_src = str(args.bootconfig)
    else:
        bc_raw = embedded_bc
        bc_src = f"{args.vendor_boot} (embedded)"
        print(
            "[WARN] --bootconfig not supplied; using vendor_boot embedded bootconfig. "
            "For real boot on tablet, pass live /proc/bootconfig from HarmonyOS 7.",
            file=sys.stderr,
        )

    trailer = build_bootconfig_trailer(bc_raw)
    initrd = pack_single_gzip_initrd(vendor_rd, init_rd, trailer)
    _bc_check, bc_sz, bc_csum, bc_ok = parse_bootconfig_trailer(initrd)
    if not bc_ok:
        raise RuntimeError("Generated #BOOTCONFIG trailer self-check failed")

    sums: list[str] = []

    img_out = out_dir / "Image"
    img_out.write_bytes(image)
    img_sha = sha256_bytes(image)
    sums.append(f"{img_sha}  Image")
    print(f"[OK] Image: {len(image):,} B ({len(image)/(1024*1024):.2f} MiB) sha256={img_sha[:16]}...")

    rd_out = out_dir / "initrd.img"
    rd_out.write_bytes(initrd)
    rd_sha = sha256_bytes(initrd)
    sums.append(f"{rd_sha}  initrd.img")
    print(
        f"[OK] initrd.img: {len(initrd):,} B ({len(initrd)/(1024*1024):.2f} MiB) "
        f"[vendor={len(vendor_rd):,} init={len(init_rd):,} bc={bc_sz} csum=0x{bc_csum:08x} src={bc_src}] "
        f"sha256={rd_sha[:16]}..."
    )

    if args.fdt is not None:
        cmd_override: str | None = None
        if args.cmdline is not None:
            cmd_override = args.cmdline.read_text(encoding="utf-8", errors="replace").strip()
        hmos_dtb = prepare_hmos_fdt(args.fdt.read_bytes(), cmd_override)
        dtb_out = out_dir / "hmos.dtb"
        dtb_out.write_bytes(hmos_dtb)
        dtb_sha = sha256_bytes(hmos_dtb)
        sums.append(f"{dtb_sha}  hmos.dtb")
        print(
            f"[OK] hmos.dtb: {len(hmos_dtb):,} B (cmdline={'override' if cmd_override is not None else 'preserved'}) "
            f"sha256={dtb_sha[:16]}..."
        )
    else:
        print(
            f"[INFO] --fdt not supplied; skipped hmos.dtb. "
            f"(vendor_boot cmdline='{vboot_cmd}')"
        )

    sums_out = out_dir / "SHA256SUMS"
    sums_out.write_text("\n".join(sums) + "\n", encoding="utf-8")
    print(f"[OK] Manifest: {sums_out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
