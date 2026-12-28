#!/usr/bin/env python3
"""Integrate PR #1 + PR #2 upgrades onto our 5-OS isolated GEM-W00 7.0.0.130(SP12) vendor_boot."""

from __future__ import annotations

import argparse
import copy
import difflib
import gzip
import hashlib
import io
import json
import os
import re
import shutil
import struct
import subprocess
import sys
import tarfile
from pathlib import Path

from elftools.elf.elffile import ELFFile

REPO = Path(__file__).resolve().parents[1]
D111 = Path()
D130 = Path()
OUT_ROOT = Path()
DONOR_IN = Path()
PATCHED = Path()
RECIPES = Path()
PR12 = Path()
WORK = Path()
OUT = Path()
BASE_VB = Path()
DUMP_EROFS = shutil.which("dump.erofs") or "dump.erofs"
LZ4_BIN = shutil.which("lz4") or "lz4"
LLVM_STRIP_BIN = shutil.which("llvm-strip") or shutil.which("aarch64-linux-gnu-strip") or "llvm-strip"
EXPECTED_BASE_SHA = "6fd2ed9de8442a8c1301d8e8c3835a1bdf83ca145f25375491ba56e84b9fc615"

sys.path.insert(0, str(REPO / "tools"))
import vendor_ramdisk_edit as vr
from patch_refresh_policy import patch_policy
from samgr_original_role import SAMGR_INPUTS, restore_samgr_role

P = "sheng-compat-v118/"
G = P + "graphics/"
# Supply your own synthetic 16-char serial via --serial / SHENG_HMOS_SERIAL
SHENG_HMOS_SERIAL = "0000000000000000"
SHENG_HMOS_UDID = "0000000000000000000000000000000000000000000000000000000000000000"


def sha(b: bytes) -> str:
    return hashlib.sha256(b).hexdigest()


def erofs_cat_111(vpath: str) -> bytes:
    part = vpath.split("/")[1]
    rel = vpath if part == "system" else "/" + vpath.split("/", 2)[2]
    return subprocess.check_output(
        [DUMP_EROFS, "--cat", f"--path={rel}", str(D111 / "base" / f"{part}.img")]
    )


def erofs_cat_130(vpath: str) -> bytes:
    part = vpath.split("/")[1]
    rel = vpath if part == "system" else "/" + vpath.split("/", 2)[2]
    return subprocess.check_output(
        [DUMP_EROFS, "--cat", f"--path={rel}", str(D130 / "base" / f"{part}.img")]
    )


def verify_hmos_probe(blob: bytes) -> None:
    elf = ELFFile(io.BytesIO(blob))
    assert elf["e_machine"] == "EM_AARCH64" and elf["e_type"] == "ET_EXEC"
    segs = list(elf.iter_segments())
    assert all(s["p_type"] not in ("PT_INTERP", "PT_DYNAMIC") for s in segs)
    assert [s["p_flags"] for s in segs if s["p_type"] == "PT_GNU_STACK"] == [6]
    assert b"hmos_super" in blob and b"hmos_data" in blob


def add_privacy_service(platform: dict, native_init: dict, tracked_platform: dict) -> None:
    selected = [s for s in tracked_platform["services"] if s["name"] == "privacy_service"]
    assert len(selected) == 1
    if not any(s["name"] == "privacy_service" for s in platform["services"]):
        platform["services"].append(copy.deepcopy(selected[0]))
    coredeps = next(j for j in native_init["jobs"] if j["name"] == "param:sheng-debug-coredeps")
    cmds = coredeps["cmds"]
    pos = cmds.index("start accesstoken_service") + 1
    if "start privacy_service" not in cmds:
        cmds.insert(pos, "start privacy_service")


def add_huawei_id_service(desktop: dict, donor: dict) -> None:
    service = copy.deepcopy(donor["services"][0])
    service.update({"disabled": 1, "once": 1, "saspawn": False, "start-mode": "condition"})
    desktop["services"].append(service)
    desktop["jobs"].extend(copy.deepcopy(donor["jobs"]))
    desktop["jobs"].append(
        {"name": "param:sheng-huaweiid-service", "condition": "sheng.debug.start.huaweiid=true", "cmds": ["start huawei_id_svc"]}
    )


def add_huawei_id_startup(startup: str) -> str:
    anchor = "stage=scene\ntrace_stage\ndeadline=$(($(now)+600))\n"
    assert startup.count(anchor) == 1
    block = """stage=huaweiid
trace_stage
huaweiid_ready=1
deadline=$(($(now)+20))
for id in 200 401 1151 3299; do
 while ! $B timeout 3 $B chroot "$R" /compat/bin/native_sa_check "$id"; do
  if [ "$(now)" -ge "$deadline" ]; then
   echo "HUAWEIID_DEPENDENCY_NOT_READY=$id"
   huaweiid_ready=0
   break
  fi
  $B sleep 1
 done
done
if [ "$huaweiid_ready" -eq 1 ]; then
 if $B chroot "$R" /system/bin/param set sheng.debug.start.huaweiid true; then
  deadline=$(($(now)+15))
  while :; do
   if $B timeout 3 $B chroot "$R" /compat/bin/native_sa_check 65926; then
    echo HUAWEIID_SA65926_READY=1
    break
   fi
   if [ "$(now)" -ge "$deadline" ]; then
    echo HUAWEIID_SA65926_NOT_READY=1
    break
   fi
   $B sleep 1
  done
 else
  echo HUAWEIID_START_REQUEST_FAILED=1
 fi
fi
"""
    return startup.replace(anchor, block + anchor, 1)


def add_core_runtime_services(desktop: dict, foundation: dict, donor_rc: dict, donor_rp: dict, donor_fp: dict):
    service = copy.deepcopy(next(s for s in donor_rc["services"] if s["name"] == "resource_schedule_service"))
    assert service["uid"] == "ressched"
    ans = [sa for sa in donor_fp["systemability"] if sa["name"] == 3203]
    assert len(ans) == 1 and ans[0]["libpath"] == "libans.z.so" and ans[0].get("run-on-create") is True
    selected_sas = []
    for ident, libpath in (
        (1901, "libresschedsvc.z.so"),
        (1903, "libbgtaskmgr_service.z.so"),
        (1904, "libworkschedservice.z.so"),
        (1905, "libcomponent_sched_server.z.so"),
        (1906, "libsocperf_server.z.so"),
        (1910, "libsuspend_manager_service.z.so"),
        (1911, "libabnormal_efficiency_mgr_service.z.so"),
        (1914, "libstandby_service.z.so"),
        (66837, "liblowpower_manager_service.z.so"),
    ):
        sas = [sa for sa in donor_rp["systemability"] if sa["name"] == ident]
        assert len(sas) == 1 and sas[0]["libpath"] == libpath
        sa_copy = copy.deepcopy(sas[0])
        if ident in (1904, 1906, 1910, 1911, 1914) and "min_hdi_proxy_version" in sa_copy:
            sa_copy["min_hdi_proxy_version"] = []
        selected_sas.append(sa_copy)
    postfs = next(j for j in donor_rc["jobs"] if j["name"] == "post-fs-data")
    dirs = []
    for name, mode in (
        ("ressched", "0700"),
        ("efficiency_manager", "0700"),
        ("device_standby", "0700"),
        ("appnap", "0700"),
        ("background_task_mgr", "0711"),
        ("WorkScheduler", "0711"),
        ("bundle_usage", "0711"),
    ):
        cmd = f"mkdir /data/service/el1/public/{name} {mode} ressched ressched"
        if cmd in postfs["cmds"]:
            dirs.append(cmd)
    service.update({
        "path": ["/system/bin/sa_main", "/compat/etc/resource-schedule-core.json"],
        "disabled": 1,
        "once": 1,
        "saspawn": False,
        "start-mode": "condition",
    })
    new_foundation = copy.deepcopy(foundation)
    if not any(sa["name"] == 3203 for sa in new_foundation["systemability"]):
        new_foundation["systemability"].append(copy.deepcopy(ans[0]))
    new_resource = copy.deepcopy(donor_rp)
    new_resource["systemability"] = selected_sas
    desktop["services"].append(service)
    desktop["jobs"].append({
        "name": "param:sheng-core-runtime-services",
        "condition": "sheng.debug.start.resourceschedule=true",
        "cmds": dirs + ["start resource_schedule_service"],
    })
    return new_foundation, new_resource


def main() -> None:
    global D111, D130, OUT_ROOT, DONOR_IN, PATCHED, RECIPES, PR12, WORK, OUT
    global BASE_VB, DUMP_EROFS, LZ4_BIN, LLVM_STRIP_BIN, SHENG_HMOS_SERIAL, SHENG_HMOS_UDID
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--d111", type=Path, required=True, help="Extracted GEM-W00 111(SP12) root dir (contains base/)")
    parser.add_argument("--d130", type=Path, required=True, help="Extracted GEM-W00 130(SP12) root dir (contains base/)")
    parser.add_argument("--build-root", type=Path, required=True, help="Build root (donor_inputs, patched, recipes_130, pr12_build, work, out, xiaomi_charging)")
    parser.add_argument("--base-vendor-boot", type=Path, required=True, help="Base sheng vendor_boot.img matching EXPECTED_BASE_SHA")
    parser.add_argument("--dump-erofs", default=shutil.which("dump.erofs") or "dump.erofs")
    parser.add_argument("--lz4", default=shutil.which("lz4") or "lz4")
    parser.add_argument("--llvm-strip", default=shutil.which("llvm-strip") or shutil.which("aarch64-linux-gnu-strip") or "llvm-strip")
    parser.add_argument("--serial", default=os.environ.get("SHENG_HMOS_SERIAL", "0000000000000000"), help="Synthetic 16-char ohos.boot.sn value (placeholder by default)")
    parser.add_argument("--udid", default=os.environ.get("SHENG_HMOS_UDID", "0000000000000000000000000000000000000000000000000000000000000000"), help="Synthetic 64-hex const.product.udid value (placeholder by default)")
    args = parser.parse_args()
    D111 = args.d111.resolve()
    D130 = args.d130.resolve()
    OUT_ROOT = args.build_root.resolve()
    DONOR_IN = OUT_ROOT / "donor_inputs"
    PATCHED = OUT_ROOT / "patched"
    RECIPES = OUT_ROOT / "recipes_130"
    PR12 = OUT_ROOT / "pr12_build"
    WORK = OUT_ROOT / "work"
    OUT = OUT_ROOT / "out"
    BASE_VB = args.base_vendor_boot.resolve()
    DUMP_EROFS = args.dump_erofs
    LZ4_BIN = args.lz4
    LLVM_STRIP_BIN = args.llvm_strip
    SHENG_HMOS_SERIAL = args.serial
    SHENG_HMOS_UDID = args.udid

    WORK.mkdir(parents=True, exist_ok=True)
    OUT.mkdir(parents=True, exist_ok=True)

    base_bytes = BASE_VB.read_bytes()
    assert sha(base_bytes) == EXPECTED_BASE_SHA
    magic, version, page = struct.unpack_from("<8sII", base_bytes, 0)
    hs, ds = struct.unpack_from("<II", base_bytes, 2096)
    ts, ne, es, bs = struct.unpack_from("<IIII", base_bytes, 2112)
    assert magic == b"VNDRBOOT" and (version, hs, ne) == (4, 2128, 1)
    align = lambda x: (x + page - 1) // page * page
    rs = align(hs)
    rsize = struct.unpack_from("<I", base_bytes, 24)[0]
    dt = rs + align(rsize)
    tt = dt + align(ds)
    bc = tt + align(ts)

    base_cpio = subprocess.check_output([LZ4_BIN, "-d", "-c"], input=base_bytes[rs : rs + rsize])
    old = vr.parse(base_cpio)
    new = dict(old)

    def setfile(name: str, data: bytes | str, mode: int = 0o100644) -> None:
        if isinstance(data, str):
            data = data.encode("utf-8")
        if name in new:
            fields = new[name][0].copy()
        else:
            fields = [max(v[0][0] for v in new.values()) + 1, mode, 0, 0, 1, 0, len(data), 0, 0, 0, 0, len(name.encode("utf-8")) + 1, 0]
        fields[1] = mode
        fields[6] = len(data)
        new[name] = (fields, data)

    def text(name: str) -> str:
        return old[G + name][1].decode("utf-8")

    # 1. Install stripped 5-OS isolated hmos-probe
    probe_stripped = WORK / "hmos-probe.stripped"
    subprocess.run([LLVM_STRIP_BIN, "-s", str(OUT / "hmos-probe"), "-o", str(probe_stripped)], check=True)
    probe_blob = probe_stripped.read_bytes()
    verify_hmos_probe(probe_blob)
    setfile(P + "hmos-probe", probe_blob, 0o100755)

    # 1b. Install upgraded HarmonyOS 7 kernel compat module (SPM, UserId, /dev/dec, /dev/code_sign, /dev/xpm, /dev/dma_reclaim)
    ipc_ko_path = OUT / "hmos-ipc.ko"
    if ipc_ko_path.exists():
        ipc_ko_blob = ipc_ko_path.read_bytes()
        assert b"hmos_compat_devs" in ipc_ko_blob and b"access_token_id" in ipc_ko_blob
        setfile(P + "hmos-ipc.ko", ipc_ko_blob, 0o100644)

    # 2. Install compiled PR #1 + PR #2 display/wake/brightness/input binaries
    composer_blob = (PR12 / "libdisplay_composer_vdi_impl.z.so").read_bytes()
    assert b"PRESENT_FENCE first_fd=" in composer_blob
    setfile(G + "libdisplay_composer_vdi_impl.z.so", composer_blob, 0o100644)
    setfile(G + "libdisplay_buffer_vdi_impl.z.so", (PR12 / "libdisplay_buffer_vdi_impl.z.so").read_bytes(), 0o100644)
    setfile(G + "native_display_wake", (PR12 / "native_display_wake").read_bytes(), 0o100755)
    setfile(G + "native_brightness_launcher", (PR12 / "native_brightness_launcher").read_bytes(), 0o100755)
    setfile(G + "native_input_dispatch", (PR12 / "native_input_dispatch").read_bytes(), 0o100755)
    render_launcher_blob = (PR12 / "native_render_launcher").read_bytes()
    assert b"MESA_SHADER_CACHE_DIR" in render_launcher_blob
    setfile(G + "native_render_launcher", render_launcher_blob, 0o100755)

    # 2b. Install rebuilt native_battery_hdi_publisher_v131 (with PD_PPS real charge adapter)
    bat_pub_blob = (PR12 / "native_battery_hdi_publisher_v131").read_bytes()
    assert b"PD_PPS" in bat_pub_blob and b"quick_charge_type" in bat_pub_blob
    setfile(G + "native_battery_hdi_publisher_v131", bat_pub_blob, 0o100755)

    # 2c. Install Xiaomi PPS fast charging bundle (batterysecret + VNDK33 libbinder + health@1.0 + shim + launcher)
    xc_dir = G + "xiaomi-charging"
    if xc_dir not in new:
        new[xc_dir] = ([max(v[0][0] for v in new.values()) + 1, 0o40755, 0, 0, 2, 0, 0, 0, 0, 0, 0, len(xc_dir.encode()) + 1, 0], b"")
    xc_src = OUT_ROOT / "xiaomi_charging"
    setfile(xc_dir + "/batterysecret", (xc_src / "batterysecret").read_bytes(), 0o100755)
    setfile(xc_dir + "/libbinder.so", (xc_src / "libbinder.so").read_bytes(), 0o100644)
    setfile(xc_dir + "/android.hardware.health@1.0.so", (xc_src / "android.hardware.health@1.0.so").read_bytes(), 0o100644)
    setfile(xc_dir + "/libsheng_batterysecret_process.so", (PR12 / "libsheng_batterysecret_process.so").read_bytes(), 0o100644)
    setfile(xc_dir + "/start-xiaomi-charging.sh", (REPO / "runtime/compat/graphics/start-xiaomi-charging.sh").read_bytes(), 0o100755)

    # Hook start-xiaomi-charging.sh + sensors + cs35l43 wait + PAL retry into start-audio-v116.sh
    audio_start_sh = text("start-audio-v116.sh")
    adsp_boot_anchor = "stage=adsp\necho 1 > /sys/kernel/boot_adsp/boot\n"
    assert audio_start_sh.count(adsp_boot_anchor) == 1, "stage=adsp boot anchor missing in start-audio-v116.sh"
    audio_start_sh = audio_start_sh.replace(
        adsp_boot_anchor,
        "stage=adsp\n"
        "echo enabled > /sys/class/remoteproc/remoteproc0/recovery 2>/dev/null || :\n"
        "if [ ! -d /sys/module/frpc_adsprpc ]; then\n"
        " $B insmod /lib/modules/frpc-adsprpc.ko 2>/dev/null || :\n"
        "fi\n"
        "echo 1 > /sys/kernel/boot_adsp/boot\n",
        1,
    )
    adsp_anchor = '[ "$($B cat /sys/class/remoteproc/remoteproc0/state)" = running ]\n'
    assert audio_start_sh.count(adsp_anchor) == 1, "ADSP running anchor missing in start-audio-v116.sh"
    audio_start_sh = audio_start_sh.replace(
        adsp_anchor,
        adsp_anchor
        + "# ADSP就绪后立刻异步启动原生传感器后端（对齐上游 package_sensors.py 锚点，避免错过 sensor_pd 启动窗口）\n"
        + 'SENSOR_STARTUP_PACKAGE=/sheng-sensors $B setsid $B sh /sheng-sensors/start-sensors.sh >> "$D/sensor-startup-bootstrap.log" 2>&1 </dev/null &\n',
        1,
    )

    old_pal_block = (
        "stage=pal\n"
        '[ -z "$($B grep sheng.pal.pcm /proc/net/unix)" ]\n'
        "A=/compat/audio-runtime\n"
        "U=/compat/audio-supplement-v1\n"
        'LD_LIBRARY_PATH=$A/lib64:$U/lib64:$P/lib64 LD_PRELOAD=$P/libsheng_pal_lifecycle_clean.so:$P/libsheng_audio_paths.so:$P/libsheng_pal_server_v1c.so:$A/lib64/libagm.so $B setsid $A/bin/linker64 $A/bin/agmplay -h > "$D/v116-pal-server.txt" 2>&1 </dev/null &\n'
        'p=$!; echo "$p" > "$D/v116-pal-server.pid"\n'
        "i=0\n"
        'while ! $B grep -q \'^PAL_SERVER_READY=1 \' "$D/v116-pal-server.txt"; do\n'
        ' [ -d /proc/$p ] && [ "$i" -lt 100 ] || exit 26\n'
        " i=$((i+1)); $B sleep 0.1\n"
        "done\n"
    )
    assert audio_start_sh.count(old_pal_block) == 1, "stage=pal block mismatch in start-audio-v116.sh"
    new_pal_block = (
        "stage=pal\n"
        "A=/compat/audio-runtime\n"
        "U=/compat/audio-supplement-v1\n"
        "pal_ready=0\n"
        "for attempt in 1 2 3; do\n"
        ' [ -z "$($B grep sheng.pal.pcm /proc/net/unix)" ] || { pal_ready=1; break; }\n'
        ' if [ -f "$D/v116-pal-server.pid" ]; then\n'
        '  oldp=$($B cat "$D/v116-pal-server.pid" 2>/dev/null || :)\n'
        '  [ -n "$oldp" ] && $B kill -9 "$oldp" 2>/dev/null || :\n'
        " fi\n"
        ' LD_LIBRARY_PATH=$A/lib64:$U/lib64:$P/lib64 LD_PRELOAD=$P/libsheng_pal_lifecycle_clean.so:$P/libsheng_audio_paths.so:$P/libsheng_pal_server_v1c.so:$A/lib64/libagm.so $B setsid $A/bin/linker64 $A/bin/agmplay -h > "$D/v116-pal-server.txt" 2>&1 </dev/null &\n'
        ' p=$!; echo "$p" > "$D/v116-pal-server.pid"\n'
        " i=0\n"
        ' while ! $B grep -q \'^PAL_SERVER_READY=1 \' "$D/v116-pal-server.txt"; do\n'
        '  if [ ! -d /proc/$p ] || [ "$i" -ge 120 ]; then break; fi\n'
        "  i=$((i+1)); $B sleep 0.1\n"
        " done\n"
        ' if $B grep -q \'^PAL_SERVER_READY=1 \' "$D/v116-pal-server.txt"; then\n'
        "  pal_ready=1; break\n"
        " fi\n"
        ' echo "PAL_SERVER_RETRY attempt=$attempt"\n'
        ' $B kill -9 "$p" 2>/dev/null || :\n'
        " cw=0\n"
        " while [ \"$($B dmesg | $B grep -c 'cs35l43 .* Firmware: ' || echo 0)\" -lt 6 ] && [ \"$cw\" -lt 20 ]; do\n"
        "  cw=$((cw+1)); $B sleep 0.25\n"
        " done\n"
        " $B sleep 1\n"
        "done\n"
        '[ "$pal_ready" -eq 1 ] || exit 26\n'
    )
    audio_start_sh = audio_start_sh.replace(old_pal_block, new_pal_block, 1)

    xc_hook = (
        "\n# ADSP/ucsi_glink 启动后会重置 Type-C 角色，重新确保 USB ACM 调试串口在线\n"
        "(echo peripheral > /sys/bus/platform/devices/a600000.ssusb/mode) 2>/dev/null || :\n"
        "(echo device > /sys/class/usb_role/a600000.ssusb-role-switch/role) 2>/dev/null || :\n"
        "(echo device > /sys/class/usb_role/a600000.dwc3-role-switch/role) 2>/dev/null || :\n"
        "if [ -f /config/usb_gadget/hmos_probe/UDC ] && [ -z \"$($B cat /config/usb_gadget/hmos_probe/UDC 2>/dev/null || :)\" ]; then\n"
        " (echo a600000.dwc3 > /config/usb_gadget/hmos_probe/UDC) 2>/dev/null || :\n"
        "fi\n"
        "\n# 音频初始化完成后启动原厂充电认证\n"
        "$B setsid $B sh /graphics/xiaomi-charging/start-xiaomi-charging.sh >/dev/null 2>&1 </dev/null &\n"
    )
    if "start-xiaomi-charging.sh" not in audio_start_sh:
        audio_start_sh += xc_hook
    setfile(G + "start-audio-v116.sh", audio_start_sh, 0o100755)

    # 2d. Install rebuilt sheng_thp_bridge (with post-resume TouchCore recalibration) & update SHA-256
    thp_blob = (PR12 / "sheng_thp_bridge").read_bytes()
    assert b"THP_RESUME_RESET" in thp_blob, "sheng_thp_bridge missing THP_RESUME_RESET"
    setfile(G + "sheng_thp_bridge", thp_blob, 0o100755)
    old_thp_sha = "e2a5487f4bee6f42389762929df0af69e2085de9617320d7b9552d431c5f178c"
    rt_sh = text("apply-runtime-v116.sh")
    assert old_thp_sha in rt_sh, "apply-runtime-v116.sh missing original sheng_thp_bridge sha256"
    rt_sh = rt_sh.replace(old_thp_sha, sha(thp_blob))

    # 2e. Integrate native sheng-sensors (Auto-Rotation via ADSP SSC + sensor HDI 3.1)
    from package_sensors import (
        PACKAGE as SENSOR_PKG,
        READY as SENSOR_READY,
        BINARIES as SENSOR_BINS,
        SCRIPTS as SENSOR_SCRIPTS,
        EXECUTABLES as SENSOR_EXECS,
        patch_sensor_parcel,
        configure_services as configure_sensor_services,
        stage_commands as sensor_stage_commands,
    )
    if SENSOR_PKG not in new:
        new[SENSOR_PKG] = ([max(v[0][0] for v in new.values()) + 1, 0o40755, 0, 0, 2, 0, 0, 0, 0, 0, 0, len(SENSOR_PKG.encode()) + 1, 0], b"")
    sbuild = PR12 / "sensors"
    for sbin in SENSOR_BINS:
        setfile(f"{SENSOR_PKG}/{sbin}", (sbuild / sbin).read_bytes(), 0o100755 if sbin in SENSOR_EXECS else 0o100644)
    for sscr in SENSOR_SCRIPTS:
        sblob = (REPO / "runtime/compat/sensors" / sscr).read_bytes()
        if sscr == "start-sensors.sh":
            stxt = sblob.decode("utf-8")
            rec_anchor = "if [ ! -d /sys/module/frpc_adsprpc ]; then\n"
            assert stxt.count(rec_anchor) == 1, "frpc_adsprpc anchor missing in start-sensors.sh"
            stxt = stxt.replace(
                rec_anchor,
                "echo enabled > /sys/class/remoteproc/remoteproc0/recovery 2>/dev/null || :\n" + rec_anchor,
                1,
            )
            old_dsp = (
                "for name in dsp vendor/dsp vendor/lib/rfsa/adsp; do\n"
                '    "$B" mount --bind /compat/original-firmware/image "$R/$name"\n'
                '    "$B" mount -o remount,bind,ro "$R/$name"\n'
                "done\n"
            )
            assert stxt.count(old_dsp) == 1, "dsp mount anchor missing in start-sensors.sh"
            new_dsp = (
                '"$B" mkdir -m 0755 "$D/dsp_ro"\n'
                '"$B" mount -t ext4 -o ro,noload /dev/block/by-name/dsp_a "$D/dsp_ro"\n'
                "for name in dsp vendor/dsp; do\n"
                '    "$B" mount --bind "$D/dsp_ro" "$R/$name"\n'
                '    "$B" mount -o remount,bind,ro "$R/$name"\n'
                "done\n"
                '"$B" mount --bind "$D/dsp_ro/adsp" "$R/vendor/lib/rfsa/adsp"\n'
                '"$B" mount -o remount,bind,ro "$R/vendor/lib/rfsa/adsp"\n'
            )
            stxt = stxt.replace(old_dsp, new_dsp, 1)
            sblob = stxt.encode("utf-8")
        setfile(f"{SENSOR_PKG}/{sscr}", sblob, 0o100755)
    setfile(f"{SENSOR_PKG}/root.tar.gz", (sbuild / "root.tar.gz").read_bytes(), 0o100644)
    # Stage native_motion_hdi_publisher (IMotionInterface v1.1 backed by ADSP SSC accelerometer)
    motion_pub_blob = (sbuild / "motion_hdi_publisher").read_bytes()
    assert b"motion_interface_service" in motion_pub_blob, "motion_hdi_publisher missing service name"
    setfile(f"{SENSOR_PKG}/motion_hdi_publisher", motion_pub_blob, 0o100755)
    donor_sensors_profile = erofs_cat_130("/system/profile/sensors.json")
    setfile(f"{SENSOR_PKG}/sensors.json", donor_sensors_profile, 0o100644)
    setfile(G + "promax/sensors-vibrator-only.json", donor_sensors_profile, 0o100644)
    donor_sensor_utils = erofs_cat_130("/system/lib64/platformsdk/libsensor_utils.z.so")
    setfile(f"{SENSOR_PKG}/libsensor_utils.z.so", patch_sensor_parcel(donor_sensor_utils), 0o100644)
    # Stage sensor binaries, motion HDI publisher, patched libsensor_utils.z.so, and /system/etc/param DAC BEFORE apply-hardware-v116.sh
    assert rt_sh.count("R=/hmos-root\n") == 1, "R=/hmos-root anchor missing in apply-runtime-v116.sh"
    motion_stage_cmds = (
        f'$B cp /{SENSOR_PKG}/motion_hdi_publisher "$R/compat/bin/native_motion_hdi_publisher"\n'
        '$B chmod 0755 "$R/compat/bin/native_motion_hdi_publisher"\n'
    )
    rt_sh = rt_sh.replace("R=/hmos-root\n", "R=/hmos-root\n" + sensor_stage_commands() + motion_stage_cmds, 1)
    setfile(G + "apply-runtime-v116.sh", rt_sh, 0o100755)

    # 3. Replace PR #2 audio VDI + PAL capture worker binaries and update audio manifest/SHA256SUMS
    audio_prefix = "sheng-audio-v1/"
    audio_repls = {
        "audio/native/lib64/libsheng_audio_vdi.so": (PR12 / "libsheng_audio_vdi.so").read_bytes(),
        "audio-pal-v1/libsheng_pal_server_v1c.so": (PR12 / "libsheng_pal_server.so").read_bytes(),
    }
    amanifest = json.loads(old[audio_prefix + "manifest.json"][1])
    new_hashes = {}
    for rel, blob in audio_repls.items():
        h = sha(blob)
        new_hashes[rel] = h
        amanifest["files"][rel].update(bytes=len(blob), sha256=h)
        setfile(audio_prefix + rel, blob, new[audio_prefix + rel][0][1])
    asums = []
    for line in old[audio_prefix + "SHA256SUMS"][1].decode().splitlines():
        d, rel = line.split("  ", 1)
        asums.append(new_hashes.get(rel, d) + "  " + rel)
    setfile(audio_prefix + "SHA256SUMS", "\n".join(asums) + "\n")
    setfile(audio_prefix + "manifest.json", json.dumps(amanifest, indent=2) + "\n")

    # 4. Stage 17 patched 130(SP12) ELFs + present-fence-export + file-migrate-hook-guard
    # Remove unreferenced zink-private-test.tar.gz to keep vendor_boot payload well under ABL's 64 MiB limit.
    new.pop(G + "zink-private-test.tar.gz", None)

    direct_compat_libs = {
        "libaudio_policy_client.z.so",
        "libcode_sign_utils.z.so",
        "libsensor_client.z.so",
        "libsps_privacy_indicator_service_intf.z.so",
        "libwifi_sdk.z.so",
        "libnet_tether_manager_if.z.so",
    }

    # These two libraries only have 1-3 tiny 4-byte edits; apply them in-RAM via dd to save ~4.95 MiB in vendor_boot.
    inram_recipe_libs = {
        "librender_service_base.z.so",
        "libaudio_policy_service.z.so",
    }

    dir_name = G + "promax"
    if dir_name not in new:
        new[dir_name] = ([max(v[0][0] for v in new.values()) + 1, 0o40755, 0, 0, 2, 0, 0, 0, 0, 0, 0, len(dir_name.encode()) + 1, 0], b"")

    recipes = {}
    for rp in sorted(RECIPES.glob("*.json")):
        rec = json.loads(rp.read_text(encoding="utf-8"))
        vp = rec["path"]
        blob = (PATCHED / vp.lstrip("/")).read_bytes()
        assert sha(blob) == rec["output_sha256"]
        fname = vp.rsplit("/", 1)[1]
        if fname not in direct_compat_libs and fname not in inram_recipe_libs:
            setfile(G + "promax/" + fname + ".gz", gzip.compress(blob, compresslevel=9, mtime=0), 0o100644)
        recipes[vp] = rec
    assert len(recipes) == 17

    def inram_dd_cmd(vp: str, bind: bool = False) -> str:
        rec = recipes[vp]
        name = vp.rsplit("/", 1)[1]
        src = f"/hmos-root{vp}"
        dst = f"/hmos-root/compat/lib64/{name}"
        lines = [
            f'echo "{rec["input_sha256"]}  {src}" | $B sha256sum -c -',
            f'$B cp "{src}" "{dst}"',
        ]
        for ch in rec["changes"]:
            raw = bytes.fromhex(ch["after"])
            esc = "".join(f"\\x{b:02x}" for b in raw)
            lines.append(f'$B printf \'{esc}\' | $B dd of="{dst}" bs=1 seek={ch["offset"]} conv=notrunc 2>/dev/null')
        lines.extend([
            f'$B chown 0:0 "{dst}"',
            f'$B chmod 0644 "{dst}"',
            f'echo "{rec["output_sha256"]}  {dst}" | $B sha256sum -c -',
        ])
        if bind:
            lines.append(f'$B mount --bind "{dst}" "{src}"')
            lines.append(f'$B mount -o remount,bind,ro "{src}"')
        return "\n".join(lines) + "\n"

    # Mandatory paired patch for real PRESENT_FENCE: libdisplay_composer_service_1.5.z.so (130 SP12 verified offsets)
    c15_orig = erofs_cat_130("/vendor/lib64/libdisplay_composer_service_1.5.z.so")
    c15 = bytearray(c15_orig)
    for off, bef_hex, aft_hex in (
        (174872, "26210094", "1f2003d5"),
        (183364, "db180094", "1f2003d5"),
    ):
        assert c15[off : off + 4] == bytes.fromhex(bef_hex), f"c15 mismatch at {off}: {c15[off:off+4].hex()}"
        c15[off : off + 4] = bytes.fromhex(aft_hex)
    setfile(G + "promax/libdisplay_composer_service_1.5.z.so.gz", gzip.compress(bytes(c15), compresslevel=9, mtime=0), 0o100644)

    # file-migrate-hook-guard (130 SP12 verified offsets)
    fm_orig = erofs_cat_130("/system/lib64/init/autorun/libfile_migrate_init.z.so")
    fm = bytearray(fm_orig)
    for off, bef_hex, aft_hex in (
        (14344, "340440f9", "34cc40a9"),
        (14348, "f30301aa", "930300b4"),
        (14516, "730a40f9", "1f2003d5"),
    ):
        assert fm[off : off + 4] == bytes.fromhex(bef_hex), f"fm mismatch at {off}: {fm[off:off+4].hex()}"
        fm[off : off + 4] = bytes.fromhex(aft_hex)
    fm_patched = bytes(fm)
    fm_in_sha, fm_out_sha = sha(fm_orig), sha(fm_patched)
    setfile(G + "promax/libfile_migrate_init.z.so.gz", gzip.compress(fm_patched, compresslevel=9, mtime=0), 0o100644)

    # 130(SP12) switched libuserauthservice.z.so from HDI 4.1 to TEE-only libteec.so,
    # leaving invoker_ == nullptr on Snapdragon sheng. Stage 111(SP12) HDI 4.1 lib.
    ua130_orig = erofs_cat_130("/system/lib64/libuserauthservice.z.so")
    ua111_blob = erofs_cat_111("/system/lib64/libuserauthservice.z.so")
    assert b"user_auth_interface_service" in ua111_blob, "111 libuserauthservice missing HDI 4.1 service string"
    assert b"UserAuthEngineImpl" in ua130_orig, "130 libuserauthservice missing expected UserAuthEngineImpl"
    ua130_in_sha, ua111_out_sha = sha(ua130_orig), sha(ua111_blob)
    setfile(G + "promax/libuserauthservice.z.so.gz", gzip.compress(ua111_blob, compresslevel=9, mtime=0), 0o100644)

    # 130(SP12) libhevc_decoder.z.so caps software HEVC decoding to 1920x1920@30fps,
    # rejecting the default 3120x3120 long_take dynamic wallpaper. Raise to 4096x4096@120fps.
    hevc_orig = erofs_cat_130("/system/lib64/libhevc_decoder.z.so")
    hevc = bytearray(hevc_orig)
    for off, bef_hex, aft_hex in (
        (0xf05c, "80070000", "00100000"),   # width.maxVal: 1920 -> 4096
        (0xf024, "80070000", "00100000"),   # height.maxVal: 1920 -> 4096
        (0xf02c, "1e000000", "78000000"),   # frameRate.maxVal: 30 -> 120
        (0xf034, "00900000", "00000100"),   # blockPerFrame.maxVal: 36864 -> 65536
        (0xf03c, "00000f00", "00007800"),   # blockPerSecond.maxVal: 983040 -> 7864320
        (0x2a908, "04f08052", "04008252"),  # mov w4, #1920 -> mov w4, #4096 in ConfigurelWidthAndHeight
        (0x19e84, "a2c35fb8", "42008052"),  # GetSurfaceCfgFromFmt: mov w2, #2 (normalize NV21->NV12 for Turnip)
        (0x21b28, "81090054", "4c000014"),  # FillFrameBuffer: b 0x22c58 (swscale 10-bit YUV420P10LE -> 8-bit NV12)
        (0x28d90, "41030054", "1a000014"),  # SetSurfaceFormat: b 0x29df8 (allocate 8-bit NV12 format=24 instead of P010 35/36)
    ):
        assert hevc[off : off + 4] == bytes.fromhex(bef_hex), f"hevc mismatch at 0x{off:x}: {hevc[off:off+4].hex()}"
        hevc[off : off + 4] = bytes.fromhex(aft_hex)
    hevc_patched = bytes(hevc)
    hevc_in_sha, hevc_out_sha = sha(hevc_orig), sha(hevc_patched)
    setfile(G + "promax/libhevc_decoder.z.so.gz", gzip.compress(hevc_patched, compresslevel=9, mtime=0), 0o100644)

    # libhevcdec_ohos.z.so initializes DecWidth/DecHeight max to (1920, 1920) from .rodata 0xbb60/0xbb64,
    # failing ResizeMemory on the default 3120x3120 long_take wallpaper. Raise both to 4096.
    hevc_core_orig = erofs_cat_130("/system/lib64/libhevcdec_ohos.z.so")
    hevc_core = bytearray(hevc_core_orig)
    for off, bef_hex, aft_hex in (
        (0xbb60, "80070000", "00100000"),  # max DecWidth: 1920 -> 4096
        (0xbb64, "80070000", "00100000"),  # max DecHeight: 1920 -> 4096
    ):
        assert hevc_core[off : off + 4] == bytes.fromhex(bef_hex), f"hevc_core mismatch at 0x{off:x}: {hevc_core[off:off+4].hex()}"
        hevc_core[off : off + 4] = bytes.fromhex(aft_hex)
    hevc_core_patched = bytes(hevc_core)
    hevc_core_in_sha, hevc_core_out_sha = sha(hevc_core_orig), sha(hevc_core_patched)
    setfile(G + "promax/libhevcdec_ohos.z.so.gz", gzip.compress(hevc_core_patched, compresslevel=9, mtime=0), 0o100644)

    for name in sorted(direct_compat_libs):
        matches = [vp for vp in recipes if vp.endswith("/" + name)]
        assert len(matches) == 1
        setfile(G + name, (PATCHED / matches[0].lstrip("/")).read_bytes())

    def stage_cmd(vp: str, target: str | None = None, bind: bool = False) -> str:
        name = vp.rsplit("/", 1)[1]
        target = target or "/hmos-root/compat/lib64/" + name
        source = "/hmos-root" + vp
        res = f"$B gzip -dc /graphics/promax/{name}.gz > {target}\n$B chmod " + ("0755" if name == "init" else "0644") + f" {target}\n"
        if bind:
            res += f"$B mount --bind {target} {source}\n"
        return res

    head = "#!/busybox sh\nset -eu\nB=/busybox\nR=/hmos-root\n"
    # Stage rebuilt Mesa 25.0.1 Turnip (shader-cache=enabled, 0 SHENG_* logs, deferred BO free)
    # and Zink (shader-cache=enabled, std::__h ABI, static expat drirc)
    turnip_gz_blob = (PR12 / "libvulkan_freedreno.so.gz").read_bytes()
    turnip_raw = gzip.decompress(turnip_gz_blob)
    assert b"SHENG_BIND" not in turnip_raw and b"SHENG_ALLOC" not in turnip_raw
    assert b"MESA_SHADER_CACHE_DIR" in turnip_raw
    setfile(G + "libvulkan_freedreno.so.gz", turnip_gz_blob, 0o100644)

    zink_tgz_blob = (PR12 / "zink-runtime-v126.tar.gz").read_bytes()
    zink_shas: dict[str, str] = {}
    with tarfile.open(fileobj=io.BytesIO(zink_tgz_blob), mode="r:gz") as tf:
        for m in tf.getmembers():
            if m.isfile():
                zink_shas[m.name] = sha(tf.extractfile(m).read())
    assert set(zink_shas) == {
        "libEGL_impl.so",
        "libGLESv1_CM_impl.so.1",
        "libGLESv2_impl.so.2",
        "libgallium-25.0.1.so",
    }, f"unexpected zink tar members: {sorted(zink_shas)}"
    setfile(G + "zink-runtime-v126.tar.gz", zink_tgz_blob, 0o100644)

    orig_compat = text("apply-compat-paths.sh")
    start_idx = orig_compat.index("/busybox gzip -dc /graphics/libvulkan_freedreno.so.gz")
    compat_tail = orig_compat[start_idx:]
    for old_sha, new_sha in (
        ("ce1e10e7164e5abe59435ffa336e66dc6f01fec4d5da43100096120a081ca270", sha(turnip_raw)),
        ("a9c48ef88e950ab1f65e0db955120542cabd9f5fe1c40bd9c82c0a89d0e193d1", sha(zink_tgz_blob)),
        ("4e4f60765599ac9d1f61b48f1aace6ae9b71a9be77069b5429fda5a1f6353ed8", zink_shas["libEGL_impl.so"]),
        ("a9e5c19f128ea64d98afc58b1d1e2197dd95441994ef846815b08f3a72baf12d", zink_shas["libGLESv1_CM_impl.so.1"]),
        ("34c1ae97b9c1d22d75a917864eb492bda6b433a0039febda3cf912129719c65f", zink_shas["libGLESv2_impl.so.2"]),
        ("af831f3bcd8958164447d2fd78e83a80aa04bc2d181da130f522f6f35fb75620", zink_shas["libgallium-25.0.1.so"]),
    ):
        assert compat_tail.count(old_sha) == 1, f"expected 1 match for {old_sha}, got {compat_tail.count(old_sha)}"
        compat_tail = compat_tail.replace(old_sha, new_sha, 1)
    compat = (
        head
        + "$B mkdir -p $R/compat/bin $R/compat/lib64\n"
        + stage_cmd("/system/bin/init", "/hmos-root/compat/bin/init")
        + stage_cmd("/system/lib64/libvulkan.so")
        + compat_tail
        + stage_cmd("/vendor/lib64/libdisplay_composer_service_1.5.z.so", bind=True)
        + f'file_migrate_source="$R/system/lib64/init/autorun/libfile_migrate_init.z.so"\n'
        + 'file_migrate_target="$R/compat/lib64/libfile_migrate_init.z.so"\n'
        + f'echo "{fm_in_sha}  $file_migrate_source" | $B sha256sum -c -\n'
        + '$B gzip -dc /graphics/promax/libfile_migrate_init.z.so.gz > "$file_migrate_target"\n'
        + '$B chown 0:0 "$file_migrate_target"\n'
        + '$B chmod 0644 "$file_migrate_target"\n'
        + f'echo "{fm_out_sha}  $file_migrate_target" | $B sha256sum -c -\n'
        + '$B mount --bind "$file_migrate_target" "$file_migrate_source"\n'
        + '$B mount -o remount,bind,ro "$file_migrate_source"\n'
        + 'echo FILE_MIGRATE_HOOK_GUARD_STAGED\n'
        + 'ua_source="$R/system/lib64/libuserauthservice.z.so"\n'
        + 'ua_target="$R/compat/lib64/libuserauthservice.z.so"\n'
        + f'echo "{ua130_in_sha}  $ua_source" | $B sha256sum -c -\n'
        + '$B gzip -dc /graphics/promax/libuserauthservice.z.so.gz > "$ua_target"\n'
        + '$B chown 0:0 "$ua_target"\n'
        + '$B chmod 0644 "$ua_target"\n'
        + f'echo "{ua111_out_sha}  $ua_target" | $B sha256sum -c -\n'
        + '$B mount --bind "$ua_target" "$ua_source"\n'
        + '$B mount -o remount,bind,ro "$ua_source"\n'
        + 'echo USERAUTH_HDI41_COMPAT_STAGED\n'
        + 'hevc_source="$R/system/lib64/libhevc_decoder.z.so"\n'
        + 'hevc_target="$R/compat/lib64/libhevc_decoder.z.so"\n'
        + f'echo "{hevc_in_sha}  $hevc_source" | $B sha256sum -c -\n'
        + '$B gzip -dc /graphics/promax/libhevc_decoder.z.so.gz > "$hevc_target"\n'
        + '$B chown 0:0 "$hevc_target"\n'
        + '$B chmod 0644 "$hevc_target"\n'
        + f'echo "{hevc_out_sha}  $hevc_target" | $B sha256sum -c -\n'
        + '$B mount --bind "$hevc_target" "$hevc_source"\n'
        + '$B mount -o remount,bind,ro "$hevc_source"\n'
        + 'echo HEVC_4K_SWDEC_COMPAT_STAGED\n'
        + 'hevc_core_source="$R/system/lib64/libhevcdec_ohos.z.so"\n'
        + 'hevc_core_target="$R/compat/lib64/libhevcdec_ohos.z.so"\n'
        + f'echo "{hevc_core_in_sha}  $hevc_core_source" | $B sha256sum -c -\n'
        + '$B gzip -dc /graphics/promax/libhevcdec_ohos.z.so.gz > "$hevc_core_target"\n'
        + '$B chown 0:0 "$hevc_core_target"\n'
        + '$B chmod 0644 "$hevc_core_target"\n'
        + f'echo "{hevc_core_out_sha}  $hevc_core_target" | $B sha256sum -c -\n'
        + '$B mount --bind "$hevc_core_target" "$hevc_core_source"\n'
        + '$B mount -o remount,bind,ro "$hevc_core_source"\n'
        + 'echo HEVC_OHOS_4K_DEC_COMPAT_STAGED\n'
        + 'selinux_source="$R/system/lib64/chipset-sdk-sp/libselinux.z.so"\n'
        + 'selinux_target="$R/compat/lib64/libselinux.z.so"\n'
        + 'echo "0c0043788fae03d78669e6b54f6c0911ef07fbc45faaa0e5bb5971b8a8a8e8ad  $selinux_source" | $B sha256sum -c -\n'
        + '$B cp "$selinux_source" "$selinux_target"\n'
        + "$B printf '\\x00\\x00\\x80\\x52\\xc0\\x03\\x5f\\xd6' | $B dd of=\"$selinux_target\" bs=1 seek=150212 conv=notrunc 2>/dev/null\n"
        + '$B chown 0:0 "$selinux_target"\n'
        + '$B chmod 0644 "$selinux_target"\n'
        + 'echo "3439cad1481fe4602e258d5cf2e1e1d6ec2880a46b00bdafd68fb33f69d630f6  $selinux_target" | $B sha256sum -c -\n'
        + '$B mount --bind "$selinux_target" "$selinux_source"\n'
        + '$B mount -o remount,bind,ro "$selinux_source"\n'
        + 'echo SELINUX_PERMISSIVE_NO_PTRACE_PATCH_STAGED\n'
    )
    setfile(G + "apply-compat-paths.sh", compat, 0o100755)
    setfile(G + "apply-rosen-handle.sh", head + inram_dd_cmd("/system/lib64/librender_service_base.z.so") + "echo PROMAX_ROSEN_PATCH_SET_STAGED\n", 0o100755)
    for name in ("apply-render-usage.sh", "apply-rs-commit-sync-v1.sh"):
        setfile(G + name, head + "echo PROMAX_ROSEN_PATCH_SET_STAGED\n", 0o100755)
    setfile(
        G + "apply-framework-dev.sh",
        head
        + 'cs_src="$R/compat/lib64/libcode_sign_utils.z.so"\n'
        + '$B cp /graphics/libcode_sign_utils.z.so "$cs_src"\n'
        + 'echo "2dd5c0142eccfa189460f602928d1a513b5388efff3d644cc6a01446b119ab73  $cs_src" | $B sha256sum -c -\n'
        + 'for cs_off in 114324 111624 116400 111204 115512 115816 115956 116100 116252; do\n'
        + " $B printf '\\x00\\x00\\x80\\x52\\xc0\\x03\\x5f\\xd6' | $B dd of=\"$cs_src\" bs=1 seek=\"$cs_off\" conv=notrunc 2>/dev/null\n"
        + 'done\n'
        + '$B chown 0:0 "$cs_src"\n'
        + '$B chmod 0644 "$cs_src"\n'
        + 'echo "1ffdb25f4ba89d141d941597b97c75d88022a32d909bf1e078a3f8d5bb137174  $cs_src" | $B sha256sum -c -\n'
        + 'if [ -f "$R/system/lib64/libcode_sign_utils.z.so" ]; then\n'
        + ' $B mount --bind "$cs_src" "$R/system/lib64/libcode_sign_utils.z.so"\n'
        + ' $B mount -o remount,bind,ro "$R/system/lib64/libcode_sign_utils.z.so"\n'
        + 'fi\n'
        + 'erms_src="$R/system/lib64/liberms.z.so"\n'
        + 'erms_dst="$R/compat/lib64/liberms.z.so"\n'
        + 'if [ -f "$erms_src" ]; then\n'
        + ' echo "593a0c7eae55610e6e583ce760b277769cba2efcd88e913798898f7749caf728  $erms_src" | $B sha256sum -c -\n'
        + ' $B cp "$erms_src" "$erms_dst"\n'
        + " $B printf '\\x1f\\x20\\x03\\xd5' | $B dd of=\"$erms_dst\" bs=1 seek=1307756 conv=notrunc 2>/dev/null\n"
        + ' $B chown 0:0 "$erms_dst"\n'
        + ' $B chmod 0644 "$erms_dst"\n'
        + ' echo "bef45781895eb1a4a527dde2c99748395fe9a5c3720c930bd9c3066126b29ec0  $erms_dst" | $B sha256sum -c -\n'
        + ' $B mount --bind "$erms_dst" "$erms_src"\n'
        + ' $B mount -o remount,bind,ro "$erms_src"\n'
        + ' echo ERMS_KEY_NEGOTIATION_BYPASS_STAGED\n'
        + 'fi\n'
        + "echo PROMAX_DEVELOPMENT_CODE_SIGN_COMPAT_STAGED\n",
        0o100755,
    )
    # Augment libaudio_policy_service.z.so recipe in-memory so ProcessVolumeKeyEvents
    # (va=0x1ac4cc, file_off=0x1ab4cc=1750220) ignores stale isScreenOffOrLock_=1.
    ap_vp = "/system/lib64/libaudio_policy_service.z.so"
    ap_orig = erofs_cat_130(ap_vp)
    ap_rec = copy.deepcopy(recipes[ap_vp])
    assert sha(ap_orig) == ap_rec["input_sha256"], "libaudio_policy_service.z.so input sha256 mismatch"
    assert ap_orig[1750220:1750224] == bytes.fromhex("a8000034"), (
        f"Unexpected instruction at 0x1ab4cc: {ap_orig[1750220:1750224].hex()}"
    )
    ap_patched = bytearray(ap_orig)
    ap_rec["changes"].append({"offset": 1750220, "after": "05000014"})
    for ch in ap_rec["changes"]:
        raw = bytes.fromhex(ch["after"])
        ap_patched[ch["offset"] : ch["offset"] + len(raw)] = raw
    ap_rec["output_sha256"] = sha(bytes(ap_patched))
    recipes[ap_vp] = ap_rec

    for script, vp in (
        ("apply-cli-wait-v1.sh", "/system/lib64/platformsdk/libcli_tool_client.z.so"),
        ("apply-msdp-local-v1.sh", "/system/lib64/libdevicestatus_service.z.so"),
        ("apply-audio-wait-v1.sh", "/system/lib64/libaudio_policy_service.z.so"),
        ("apply-time-v1.sh", "/system/lib64/libtime_system_ability.z.so"),
        ("apply-memmgr-v2.sh", "/system/lib64/libmemmgrservice.z.so"),
    ):
        body = head + ("$B sh /graphics/apply-storage-local-v1.sh\n" if script == "apply-msdp-local-v1.sh" else "")
        patch_cmd = inram_dd_cmd(vp, bind=True) if vp.rsplit("/", 1)[1] in inram_recipe_libs else stage_cmd(vp, bind=True)
        body += patch_cmd + "echo PROMAX_GUARDED_" + script.replace("-", "_").replace(".", "_") + "_STAGED\n"
        setfile(G + script, body, 0o100755)

    db = text("apply-db-key-v2.sh").split('S="$R/system/lib64/librelational_store_crypt.z.so"', 1)[0]
    for name in ("librelational_store_crypt.z.so", "libkv_store_crypt.z.so", "libdistributeddatasvcfwk.z.so"):
        db += stage_cmd("/system/lib64/" + name, bind=True)
    db += (
        'dd_src="$R/system/lib64/libdistributeddataservice.z.so"\n'
        'dd_dst="$R/compat/lib64/libdistributeddataservice.z.so"\n'
        'echo "87795695bf6378516dd045bff58bfbed7b04368242846d3fb039549bbda33f3e  $dd_src" | $B sha256sum -c -\n'
        '$B cp "$dd_src" "$dd_dst"\n'
        "$B printf '\\x1f\\x01\\x00\\x71' | $B dd of=\"$dd_dst\" bs=1 seek=184272 conv=notrunc 2>/dev/null\n"
        '$B chown 0:0 "$dd_dst"\n'
        '$B chmod 0644 "$dd_dst"\n'
        'echo "01d79313284da5d0d0fc062ed2458f441de5ce8b07a9f28854c22e683575d9a9  $dd_dst" | $B sha256sum -c -\n'
        '$B mount --bind "$dd_dst" "$dd_src"\n'
        '$B mount -o remount,bind,ro "$dd_src"\n'
        'echo DISTRIBUTEDDATA_FAST_BOOT_PATCH_STAGED\n'
    )
    setfile(G + "apply-db-key-v2.sh", db + "echo PROMAX_DB_KEY_BRIDGE_STAGED\n", 0o100755)

    # 5. Account HMAC
    hmac = text("apply-account-hmac.sh")
    for vp in ("/system/lib64/libaccountmgr.z.so", "/system/lib64/chipset-sdk/libhukssdk.z.so", "/system/lib64/chipset-sdk-sp/libcrypto_openssl.z.so"):
        digest = sha((DONOR_IN / vp.lstrip("/")).read_bytes())
        line = next(l for l in hmac.splitlines() if vp in l and "sha256sum" in l)
        hmac = hmac.replace(re.search(r"\bin ([0-9a-f]{64})", line)[1], digest)
    setfile(G + "apply-account-hmac.sh", hmac, 0o100755)

    # 6. hw_defaults + GEM-W00 identity + 144Hz policy + native_refresh_rate + PC mode defaults
    cap = (DONOR_IN / "sys_prod/etc/param/hw_defaults.para").read_bytes()
    assert cap.count(b"const.nearlink.enable=true") == 1
    assert cap.count(b"const.settings.refresh_rate_seenable=false") == 1
    assert cap.count(b"const.product.model=GEM\n") == 1
    assert cap.count(b"const.software.model=GEM\n") == 1
    newcap = cap.replace(b"const.nearlink.enable=true", b"const.nearlink.enable=false", 1)
    newcap = newcap.replace(b"const.settings.refresh_rate_seenable=false", b"const.settings.refresh_rate_seenable=true", 1)
    newcap = newcap.replace(b"const.product.model=GEM\n", b"const.product.model=GEM-W00\n", 1)
    newcap = newcap.replace(b"const.software.model=GEM\n", b"const.software.model=GEM-W00\n", 1)
    existing_keys = {
        line.split("=", 1)[0].strip()
        for line in newcap.decode("utf-8").splitlines()
        if "=" in line and not line.lstrip().startswith("#")
    }
    gem_w00_extra = (
        "const.product.name=HUAWEI MatePad Pro Max",
        "const.settings.processor_info_display=HUAWEI Kirin T93 Pro",
        "const.build.description=GEM-W00-user 207.0.0 HUAWEIGEM-W00 130SP12-CHN-LGRP3 release-keys",
        "const.distributed_collaboration.productId=R0AK0",
        "const.appsecurityprivacycenter.hookinputevent.permission_enabled=1",
        "const.bluetooth.supports_hitws=true",
        "const.hiwrite.enable_stylus_settings=true",
        "const.privacyindicator.tui_enabled=1",
        "const.telephony.slotCount=0",
        "const.telephony.voice.capable=false",
        "const.theme.facard.enable=false",
        "const.trusted_app_service.digital_shield_enabled=true",
        "persist.bms.supportIsolationMode=true",
        "tips_os_features_usage_reporter_key_ver=GEM-LGRP3-CHN 207.0.0.130(SP12)",
        f"const.product.udid={SHENG_HMOS_UDID}",
        "const.graphic.gl_to_vk_support=true",
        "web.ohos.vulkan=true",
        "debug.graphic.hpae.blur.enabled=0",
        "persist.sys.graphic.hve.blur.enabled=0",
        "const.hdc.secure=0",
        "const.security.developermode.state=true",
        "persist.hdc.daemon.auth_cancel=true",
        "persist.hdc.auth_bypass=true",
        "persist.hdc.mode.usb=disable",
        "persist.hdc.mode.tcp=enable",
        "persist.hdc.mode.uart=disable",
        "persist.hdc.port=8710",
        "persist.hdc.control=true",
        "persist.hdc.control.shell=true",
        "persist.hdc.control.file=true",
        "persist.hdc.control.fport=true",
    )
    extra_lines = [entry for entry in gem_w00_extra if entry.split("=", 1)[0] not in existing_keys]
    if extra_lines:
        if not newcap.endswith(b"\n"):
            newcap += b"\n"
        newcap += ("\n# sheng: official GEM-W00 (HUAWEI MatePad Pro Max) identity parameters\n" + "\n".join(extra_lines) + "\n").encode("utf-8")
    setfile(G + "hw_defaults-v141.para", newcap)

    hgm_orig = (DONOR_IN / "sys_prod/etc/graphic/hgm_policy_config.xml").read_bytes()
    hgm_patched = patch_policy(hgm_orig)
    hgm_ag_old = b'<App name="com.huawei.hmsapp.appgallery" strategy="26"/>'
    hgm_ag_new = b'<App name="com.huawei.hmsapp.appgallery" strategy="15"/>'
    assert hgm_patched.count(hgm_ag_old) >= 1, "AppGallery strategy=26 not found in hgm_policy_config.xml"
    hgm_patched = hgm_patched.replace(hgm_ag_old, hgm_ag_new)
    hgm_idle_old = b'<Setting name="animation_idle_fps" value="60"/>'
    hgm_idle_new = b'<Setting name="animation_idle_fps" value="144"/>'
    assert hgm_patched.count(hgm_idle_old) >= 2, f"Expected >=2 animation_idle_fps=60 in hgm_policy_config.xml, got {hgm_patched.count(hgm_idle_old)}"
    hgm_patched = hgm_patched.replace(hgm_idle_old, hgm_idle_new)
    hgm_s13_old = b'<Strategy name="13" min="60" max="144" dynamicMode="1" pointerMode="1"/>'
    hgm_s13_new = b'<Strategy name="13" min="144" max="144" dynamicMode="0"/>'
    assert hgm_patched.count(hgm_s13_old) == 1, f"Expected 1 Strategy 13 in hgm_policy_config.xml, got {hgm_patched.count(hgm_s13_old)}"
    hgm_patched = hgm_patched.replace(hgm_s13_old, hgm_s13_new)
    # Lock Settings & WeChat to fixed 144Hz (strategy=14) to eliminate 30/45/60/120Hz thrashing
    for app_old, app_new, exp_count in (
        (b'<App name="com.huawei.hmos.settings" strategy="15"/>', b'<App name="com.huawei.hmos.settings" strategy="14"/>', 1),
        (b'<App name="com.huawei.hmos.settings" strategy="27"/>', b'<App name="com.huawei.hmos.settings" strategy="14"/>', 1),
        (b'<App name="com.tencent.wechat" strategy="27"/>', b'<App name="com.tencent.wechat" strategy="14"/>', 2),
        (b'<App name="com.tencent.wechat" strategy="25"/>', b'<App name="com.tencent.wechat" strategy="14"/>', 1),
    ):
        assert hgm_patched.count(app_old) == exp_count, f"Unexpected count for {app_old!r}: {hgm_patched.count(app_old)}"
        hgm_patched = hgm_patched.replace(app_old, app_new)
    import xml.etree.ElementTree as _ET
    _ET.fromstring(hgm_patched)
    setfile(G + "promax/hgm_policy_config.xml", hgm_patched)
    # Stage msdp.json with SA 2902 (devicestatus) + SA 2901 (motion_service for WMSRotation auto-rotation)
    msdp_profile = {
        "process": "msdp",
        "systemability": [
            {
                "name": 2902,
                "libpath": "libdevicestatus_service.z.so",
                "run-on-create": True,
                "distributed": False,
                "dump_level": 1,
                "min_hdi_proxy_version": [],
            },
            {
                "name": 2901,
                "libpath": "libmotion_service.z.so",
                "run-on-create": True,
                "distributed": False,
                "dump_level": 1,
                "min_hdi_proxy_version": [],
            },
        ],
    }
    msdp_profile_bytes = (json.dumps(msdp_profile, indent=2) + "\n").encode("utf-8")
    setfile(G + "promax/msdp.json", msdp_profile_bytes)
    setfile(G + "promax/native_refresh_rate", (PR12 / "native_refresh_rate").read_bytes(), 0o100755)
    pcmode_settings = (REPO / "runtime/compat/graphics/default_settings-pcmode.json").read_bytes()
    assert pcmode_settings.count(b'"name": "settings.display.auto_screen_brightness",\n      "value": "1"') == 1
    pcmode_settings = pcmode_settings.replace(
        b'"name": "settings.display.auto_screen_brightness",\n      "value": "1"',
        b'"name": "settings.display.auto_screen_brightness",\n      "value": "0"',
        1,
    )
    assert pcmode_settings.count(b'"name": "settings.display.screen_off_timeout",\n      "value": "120000"') == 1
    pcmode_settings = pcmode_settings.replace(
        b'"name": "settings.display.screen_off_timeout",\n      "value": "120000"',
        b'"name": "settings.display.screen_off_timeout",\n      "value": "1800000"',
        1,
    )
    json.loads(pcmode_settings.decode("utf-8"))
    setfile(G + "promax/default_settings-pcmode.json", pcmode_settings)

    bw_orig = erofs_cat_130("/system/lib64/libbrightness_wrapper.z.so")
    bw = bytearray(bw_orig)
    for off, bef_hex, aft_hex in (
        (0xbb990, "25000094", "1f2003d5"),  # bl 0xbca24 (GetProxyBySaId 3008 camera_service) -> nop
        (0xbc514, "44fdff97", "1f2003d5"),  # bl 0xbca24 (GetProxyBySaId 3008 camera_service) -> nop
    ):
        assert bw[off : off + 4] == bytes.fromhex(bef_hex), f"bw mismatch at 0x{off:x}: {bw[off:off+4].hex()}"
        bw[off : off + 4] = bytes.fromhex(aft_hex)
    bw_in_sha, bw_out_sha = sha(bw_orig), sha(bytes(bw))

    # Skia fInputAttachmentSupport fix for Turnip (Hm2Qcom verified)
    sk_orig = erofs_cat_130("/system/lib64/libskia_canvaskit.z.so")
    assert sha(sk_orig) == "f046f4575e6f2f798a92c2412e85eead7f857c2e09cfbb20fd72a314a4656251"
    assert sk_orig[0x6E20AC : 0x6E20AC + 4] == bytes.fromhex("08f97892")
    sk_patched = bytearray(sk_orig)
    sk_patched[0x6E20AC : 0x6E20AC + 4] = bytes.fromhex("1f2003d5")
    sk_in_sha, sk_out_sha = sha(sk_orig), sha(bytes(sk_patched))

    # Audio 2.5 ms FAST stream spanSize fix (Hm2Qcom verified)
    au_orig = erofs_cat_130("/system/lib64/libaudio_process_service.z.so")
    assert sha(au_orig) == "24f6e1e48760234172f4c063728946304cdb6ba6f70219d40a567dd7b6a8e588"
    assert au_orig[0x670C8 : 0x670C8 + 4] == bytes.fromhex("290e0837")
    au_patched = bytearray(au_orig)
    au_patched[0x670C8 : 0x670C8 + 4] = bytes.fromhex("71000014")
    au_in_sha, au_out_sha = sha(au_orig), sha(bytes(au_patched))

    # Stage rebuilt libOMX_Core.z.so, trimmed hdf_default.hcb (host 5 = codec_host), and 7 MiB vpu30_4v.mbn.gz
    omx_blob = (PR12 / "libOMX_Core.z.so").read_bytes()
    assert b"OMX_GetHandle" in omx_blob and b"OMX.hisi.video.decoder.avc" in omx_blob
    setfile(G + "promax/libOMX_Core.z.so", omx_blob, 0o100644)
    vpu_gz_blob = (PR12 / "vpu30_4v.mbn.gz").read_bytes()
    assert sha(gzip.decompress(vpu_gz_blob)) == "993ed41dce5e6861bf8d1006be7b9b243fc871005a8cf0df606bc437ba998278"
    setfile(G + "promax/vpu30_4v.mbn.gz", vpu_gz_blob, 0o100644)
    hcb_blob = (PR12 / "hdf_default.hcb").read_bytes()
    assert b"codec_host" in hcb_blob and b"sheng_wpa" in hcb_blob
    setfile(G + "hdf_default.hcb", hcb_blob, 0o100644)
    setfile(P + "hmos-hdf-graphics.hcb", hcb_blob, 0o100644)

    # Stage Phase A security & graphics artifacts (tee_unavailable, pure-SW HUKS 1.2, libdcm_sw, drirc, resolv.conf)
    tee_blob = (PR12 / "tee_unavailable").read_bytes()
    huks_hdi_blob = (PR12 / "libhuks_hdi_service_1.2.z.so").read_bytes()
    huks_core_blob = (PR12 / "libhuks_engine_core_standard.z.so").read_bytes()
    dcm_sw_blob = (PR12 / "libdcm_sw.so").read_bytes()
    assert b"HuksImplGetInstance" in huks_hdi_blob and b"HuksHdiGenerateKey" in huks_core_blob
    assert b"DcmAnonymousAttestKey" in dcm_sw_blob
    setfile(G + "promax/tee_unavailable", tee_blob, 0o100755)
    setfile(G + "promax/libhuks_hdi_service_1.2.z.so", huks_hdi_blob, 0o100644)
    setfile(G + "promax/libhuks_engine_core_standard.z.so", huks_core_blob, 0o100644)
    setfile(G + "promax/libdcm_sw.so", dcm_sw_blob, 0o100644)
    drirc_bytes = (
        b'<?xml version="1.0"?>\n'
        b"<driconf>\n"
        b"    <device>\n"
        b'        <application name="Default">\n'
        b'            <option name="disable_blend_func_extended" value="true" />\n'
        b'            <option name="allow_rgb10_configs" value="true" />\n'
        b"        </application>\n"
        b"    </device>\n"
        b"</driconf>\n"
    )
    resolv_bytes = b"nameserver 223.5.5.5\nnameserver 223.6.6.6\nnameserver 119.29.29.29\n"
    setfile(G + "promax/drirc", drirc_bytes, 0o100644)
    setfile(G + "promax/resolv.conf", resolv_bytes, 0o100644)

    hardware = text("apply-hardware-v116.sh").replace(
        "47e94ce212bf301531e1e0f6480f9b4c566296a557e8fc03b44d958ed81fe8a2", sha(cap)
    ).replace(
        "3fa79d36281510333d96de8ff23844e40229b1d227ada18ca0eff2fbf24a9dc2", sha(newcap)
    )
    hardware += (
        f'\necho "{sha(hgm_orig)}  $R/sys_prod/etc/graphic/hgm_policy_config.xml" | $B sha256sum -c -\n'
        '$B cp /graphics/promax/hgm_policy_config.xml "$R/compat/etc/hgm_policy_config.xml"\n'
        f'echo "{sha(hgm_patched)}  $R/compat/etc/hgm_policy_config.xml" | $B sha256sum -c -\n'
        '$B mount --bind "$R/compat/etc/hgm_policy_config.xml" "$R/sys_prod/etc/graphic/hgm_policy_config.xml"\n'
        '$B cp /graphics/promax/native_refresh_rate "$R/compat/bin/native_refresh_rate"\n'
        '$B chmod 0755 "$R/compat/bin/native_refresh_rate"\n'
        '$B touch "$R/data/local/tmp/sheng-refresh-request.txt" "$R/data/local/tmp/sheng-refresh-result.txt"\n'
        '$B chown 2000:2000 "$R/data/local/tmp/sheng-refresh-request.txt" "$R/data/local/tmp/sheng-refresh-result.txt"\n'
        '$B chmod 0600 "$R/data/local/tmp/sheng-refresh-request.txt" "$R/data/local/tmp/sheng-refresh-result.txt"\n'
        '$B cp /graphics/promax/default_settings-pcmode.json "$R/sys_prod/etc/settings_data/default_settings.json"\n'
        '$B chmod 0644 "$R/sys_prod/etc/settings_data/default_settings.json"\n'
        'bw_src="$R/system/lib64/libbrightness_wrapper.z.so"\n'
        'bw_dst="$R/compat/lib64/libbrightness_wrapper.z.so"\n'
        f'echo "{bw_in_sha}  $bw_src" | $B sha256sum -c -\n'
        '$B cp "$bw_src" "$bw_dst"\n'
        "$B printf '\\x1f\\x20\\x03\\xd5' | $B dd of=\"$bw_dst\" bs=1 seek=768400 conv=notrunc 2>/dev/null\n"
        "$B printf '\\x1f\\x20\\x03\\xd5' | $B dd of=\"$bw_dst\" bs=1 seek=771348 conv=notrunc 2>/dev/null\n"
        '$B chown 0:0 "$bw_dst"\n'
        '$B chmod 0644 "$bw_dst"\n'
        f'echo "{bw_out_sha}  $bw_dst" | $B sha256sum -c -\n'
        '$B mount --bind "$bw_dst" "$bw_src"\n'
        '$B mount -o remount,bind,ro "$bw_src"\n'
        'echo BRIGHTNESS_NO_SA3008_STALL_PATCH_STAGED\n'
        'sc_src="$R/sys_prod/etc/display/brightness_config/scene_config.json"\n'
        'sc_dst="$R/compat/etc/scene_config.json"\n'
        'if [ -f "$sc_src" ]; then\n'
        ' $B sed -e \'s/"enable": true/"enable": false/g\' -e \'s/"cameraBLSceneEnable": true/"cameraBLSceneEnable": false/g\' "$sc_src" > "$sc_dst"\n'
        ' $B chmod 0644 "$sc_dst"\n'
        ' $B mount --bind "$sc_dst" "$sc_src"\n'
        ' $B mount -o remount,bind,ro "$sc_src"\n'
        ' echo BRIGHTNESS_SCENE_CONFIG_DISABLED\n'
        'fi\n'
        # Skia fInputAttachmentSupport patch
        'sk_src="$R/system/lib64/libskia_canvaskit.z.so"\n'
        'sk_dst="$R/compat/lib64/libskia_canvaskit.z.so"\n'
        f'echo "{sk_in_sha}  $sk_src" | $B sha256sum -c -\n'
        '$B cp "$sk_src" "$sk_dst"\n'
        "$B printf '\\x1f\\x20\\x03\\xd5' | $B dd of=\"$sk_dst\" bs=1 seek=7217324 conv=notrunc 2>/dev/null\n"
        '$B chown 0:0 "$sk_dst"\n'
        '$B chmod 0644 "$sk_dst"\n'
        f'echo "{sk_out_sha}  $sk_dst" | $B sha256sum -c -\n'
        '$B mount --bind "$sk_dst" "$sk_src"\n'
        '$B mount -o remount,bind,ro "$sk_src"\n'
        'echo SKIA_INPUT_ATTACHMENT_PATCH_STAGED\n'
        # Audio 2.5 ms FAST stream patch
        'au_src="$R/system/lib64/libaudio_process_service.z.so"\n'
        'au_dst="$R/compat/lib64/libaudio_process_service.z.so"\n'
        f'echo "{au_in_sha}  $au_src" | $B sha256sum -c -\n'
        '$B cp "$au_src" "$au_dst"\n'
        "$B printf '\\x71\\x00\\x00\\x14' | $B dd of=\"$au_dst\" bs=1 seek=422088 conv=notrunc 2>/dev/null\n"
        '$B chown 0:0 "$au_dst"\n'
        '$B chmod 0644 "$au_dst"\n'
        f'echo "{au_out_sha}  $au_dst" | $B sha256sum -c -\n'
        '$B mount --bind "$au_dst" "$au_src"\n'
        '$B mount -o remount,bind,ro "$au_src"\n'
        'echo AUDIO_FAST_2P5MS_PATCH_STAGED\n'
        # Mask Kirin VkLayer_iGraphics implicit Vulkan layer
        '$B mkdir -p "$R/compat/etc/empty-vk-layers"\n'
        'if [ -d "$R/system/etc/vulkan/igraphics/vulkan/implicit_layer.d" ]; then\n'
        ' $B mount --bind "$R/compat/etc/empty-vk-layers" "$R/system/etc/vulkan/igraphics/vulkan/implicit_layer.d"\n'
        ' $B mount -o remount,bind,ro "$R/system/etc/vulkan/igraphics/vulkan/implicit_layer.d"\n'
        ' echo IGRAPHICS_VK_LAYER_MASKED\n'
        'fi\n'
        # Stage tee_unavailable + pure-SW HUKS 1.2
        '$B cp /graphics/promax/tee_unavailable "$R/compat/bin/tee_unavailable"\n'
        '$B chmod 0755 "$R/compat/bin/tee_unavailable"\n'
        '$B cp /graphics/promax/libhuks_engine_core_standard.z.so "$R/compat/lib64/libhuks_engine_core_standard.z.so"\n'
        '$B chmod 0644 "$R/compat/lib64/libhuks_engine_core_standard.z.so"\n'
        '$B cp /graphics/promax/libhuks_hdi_service_1.2.z.so "$R/compat/lib64/libhuks_hdi_service_1.2.z.so"\n'
        '$B chmod 0644 "$R/compat/lib64/libhuks_hdi_service_1.2.z.so"\n'
        'if [ -f "$R/vendor/lib64/passthrough/libhuks_hdi_service_1.2.z.so" ]; then\n'
        ' $B mount --bind "$R/compat/lib64/libhuks_hdi_service_1.2.z.so" "$R/vendor/lib64/passthrough/libhuks_hdi_service_1.2.z.so"\n'
        ' $B mount -o remount,bind,ro "$R/vendor/lib64/passthrough/libhuks_hdi_service_1.2.z.so"\n'
        ' echo HUKS_SW_HDI_12_MOUNTED\n'
        'fi\n'
        # Redirect libhuks_service.z.so DCM dlopen target to /compat/lib64/libdcm_sw.so (async local certChain reply)
        '$B cp /graphics/promax/libdcm_sw.so "$R/compat/lib64/libdcm_sw.so"\n'
        '$B chmod 0644 "$R/compat/lib64/libdcm_sw.so"\n'
        'hs_src="$R/system/lib64/libhuks_service.z.so"\n'
        'hs_dst="$R/compat/lib64/libhuks_service.z.so"\n'
        'if [ -f "$hs_src" ]; then\n'
        ' echo "6e06ae72b9bb81403fe6811cb5e047a5b4ca57023dee5aebe44ee68de585fbf5  $hs_src" | $B sha256sum -c -\n'
        ' $B cp "$hs_src" "$hs_dst"\n'
        " $B printf '/compat/lib64/libdcm_sw.so\\x00' | $B dd of=\"$hs_dst\" bs=1 seek=144458 conv=notrunc 2>/dev/null\n"
        ' $B chown 0:0 "$hs_dst"\n'
        ' $B chmod 0644 "$hs_dst"\n'
        ' echo "935ba2b816db0bf1f09d791ac207e4fb04dc4b9f1805b6498d7eb8f5cf249f7c  $hs_dst" | $B sha256sum -c -\n'
        ' $B mount --bind "$hs_dst" "$hs_src"\n'
        ' $B mount -o remount,bind,ro "$hs_src"\n'
        ' echo HUKS_DCM_SW_SHIM_STAGED\n'
        'fi\n'
        # Allow bm/shell sideloading of HAP/HSP packages in libbms.z.so (IsRdDevice wrapper -> true)
        'bms_src="$R/system/lib64/libbms.z.so"\n'
        'bms_dst="$R/compat/lib64/libbms.z.so"\n'
        'if [ -f "$bms_src" ]; then\n'
        ' echo "a0ceda72a1bb3e078e513335735bc871352c18a52cf32ea3fafa89242a819dfa  $bms_src" | $B sha256sum -c -\n'
        ' $B cp "$bms_src" "$bms_dst"\n'
        " $B printf '\\x33\\x00\\x80\\x52' | $B dd of=\"$bms_dst\" bs=1 seek=4450924 conv=notrunc 2>/dev/null\n"
        ' $B chown 0:0 "$bms_dst"\n'
        ' $B chmod 0644 "$bms_dst"\n'
        ' echo "2a7a53a7756bb6ceaf269c20bfb2ee9d947f0a2f8a0c8698b91e2580b1622cd0  $bms_dst" | $B sha256sum -c -\n'
        ' $B mount --bind "$bms_dst" "$bms_src"\n'
        ' $B mount -o remount,bind,ro "$bms_src"\n'
        ' echo BMS_SHELL_INSTALL_PATCH_STAGED\n'
        'fi\n'
        # Clear CLONE_NEWPID | CLONE_NEWUSER in nwebspawn so ArkWeb render processes launch on SM8550 kernel
        'nw_src="$R/system/bin/nwebspawn"\n'
        'nw_dst="$R/compat/bin/nwebspawn"\n'
        'if [ -f "$nw_src" ]; then\n'
        ' echo "6f9598d018f207c4db8f24b458904ae849e1f73a9cf7518a98edd76db690177f  $nw_src" | $B sha256sum -c -\n'
        ' $B cp "$nw_src" "$nw_dst"\n'
        " $B printf '\\x42\\x74\\x02\\x12' | $B dd of=\"$nw_dst\" bs=1 seek=53180 conv=notrunc 2>/dev/null\n"
        ' $B chown 0:0 "$nw_dst"\n'
        ' $B chmod 0755 "$nw_dst"\n'
        ' echo "32fb9a18b40eaed0fa150ee44e60b1cdfc20f8aae359dc815930230a1113a68b  $nw_dst" | $B sha256sum -c -\n'
        ' $B mount --bind "$nw_dst" "$nw_src"\n'
        ' $B mount -o remount,bind,ro "$nw_src"\n'
        ' echo NWEBSPAWN_CLONE_NS_PATCH_STAGED\n'
        'fi\n'
        # Silence CONCUR open qos node failed hilog storm in libqos.z.so (still returns -1 cleanly)
        'qos_src="$R/system/lib64/libqos.z.so"\n'
        'qos_dst="$R/compat/lib64/libqos.z.so"\n'
        'if [ -f "$qos_src" ]; then\n'
        ' echo "5aa17a1d0fc6dbc8d14ea5fb6adadaab242ed8f45e393c5ff0e5f50906f7603b  $qos_src" | $B sha256sum -c -\n'
        ' $B cp "$qos_src" "$qos_dst"\n'
        " $B printf '\\x1f\\x20\\x03\\xd5' | $B dd of=\"$qos_dst\" bs=1 seek=7008 conv=notrunc 2>/dev/null\n"
        ' $B chown 0:0 "$qos_dst"\n'
        ' $B chmod 0644 "$qos_dst"\n'
        ' echo "913d5e86d99c101296a9dd7a5339c3401bf991f35887c0e5e8c142dbe99fa468  $qos_dst" | $B sha256sum -c -\n'
        ' $B mount --bind "$qos_dst" "$qos_src"\n'
        ' $B mount -o remount,bind,ro "$qos_src"\n'
        ' echo LIBQOS_QUIET_PATCH_STAGED\n'
        'fi\n'
        # Silence ChipsetVsyncClient::InitChipsetVsync (472 errors & 118 sync Binder IPCs/min on render_service/Vsync)
        'cv_src="$R/system/lib64/libchipset_vsync.z.so"\n'
        'cv_dst="$R/compat/lib64/libchipset_vsync.z.so"\n'
        'if [ -f "$cv_src" ]; then\n'
        ' echo "a83e52bb91a432617393279558ebe9ba46da2c121afbc3169d00544b31ed7a25  $cv_src" | $B sha256sum -c -\n'
        ' $B cp "$cv_src" "$cv_dst"\n'
        " $B printf '\\x00\\x00\\x80\\x52\\xc0\\x03\\x5f\\xd6' | $B dd of=\"$cv_dst\" bs=1 seek=19884 conv=notrunc 2>/dev/null\n"
        ' $B chown 0:0 "$cv_dst"\n'
        ' $B chmod 0644 "$cv_dst"\n'
        ' echo "ebe044a86b0e49263ca1757f0efe05a4d5d6527fb0acdf4d87db44bdd31f5b39  $cv_dst" | $B sha256sum -c -\n'
        ' $B mount --bind "$cv_dst" "$cv_src"\n'
        ' $B mount -o remount,bind,ro "$cv_src"\n'
        ' echo CHIPSET_VSYNC_QUIET_PATCH_STAGED\n'
        'fi\n'
        # Stage SM8550 VPU30 firmware, load msm_video.ko, and create /dev/video32 & video33 BEFORE av_codec_service starts
        '$B mkdir -p /compat/firmware\n'
        'if [ -f /graphics/promax/vpu30_4v.mbn.gz ] && [ -f "$R/vendor_dlkm/lib/modules/msm_video.ko" ]; then\n'
        ' $B gzip -dc /graphics/promax/vpu30_4v.mbn.gz > /compat/firmware/vpu30_4v.mbn && $B chmod 0644 /compat/firmware/vpu30_4v.mbn\n'
        ' [ -f "$R/vendor_dlkm/lib/modules/xlogchar.ko" ] && $B insmod "$R/vendor_dlkm/lib/modules/xlogchar.ko" 2>/dev/null || :\n'
        ' $B insmod "$R/vendor_dlkm/lib/modules/msm_video.ko" 2>/dev/null || :\n'
        ' vw=0\n'
        ' while [ ! -f /sys/class/video4linux/video32/dev ] && [ "$vw" -lt 20 ]; do\n'
        '  $B sleep 0.2; vw=$((vw+1))\n'
        ' done\n'
        ' for vn in video32 video33; do\n'
        '  if [ -f "/sys/class/video4linux/$vn/dev" ]; then\n'
        '   devstr=$($B cat "/sys/class/video4linux/$vn/dev")\n'
        '   maj=${devstr%%:*}; min=${devstr#*:}\n'
        '   [ -c "/dev/$vn" ] || $B mknod "/dev/$vn" c "$maj" "$min"\n'
        '   [ -c "$R/dev/$vn" ] || $B mknod "$R/dev/$vn" c "$maj" "$min"\n'
        '   $B chmod 0666 "/dev/$vn" "$R/dev/$vn" 2>/dev/null || :\n'
        '  fi\n'
        ' done\n'
        ' echo VPU30_EARLY_DEV_READY\n'
        'fi\n'
        # Stage SM8550 VPU30 OpenMAX IL Core (libOMX_Core.z.so)
        '$B cp /graphics/promax/libOMX_Core.z.so "$R/compat/lib64/libOMX_Core.z.so"\n'
        '$B chmod 0644 "$R/compat/lib64/libOMX_Core.z.so"\n'
        'if [ -f "$R/vendor/lib64/passthrough/indirect/libOMX_Core.z.so" ]; then\n'
        ' $B mount --bind "$R/compat/lib64/libOMX_Core.z.so" "$R/vendor/lib64/passthrough/indirect/libOMX_Core.z.so"\n'
        ' $B mount -o remount,bind,ro "$R/vendor/lib64/passthrough/indirect/libOMX_Core.z.so"\n'
        ' echo VPU30_OMX_CORE_MOUNTED\n'
        'fi\n'
        # Stage drirc, resolv.conf, and ArkWeb Vulkan web.para override
        '$B cp /graphics/promax/drirc "$R/compat/etc/drirc"\n'
        '$B chmod 0644 "$R/compat/etc/drirc"\n'
        '($B cp /graphics/promax/drirc "$R/system/etc/drirc" && $B chmod 0644 "$R/system/etc/drirc") 2>/dev/null || :\n'
        '$B cp /graphics/promax/resolv.conf "$R/compat/etc/resolv.conf"\n'
        '$B chmod 0644 "$R/compat/etc/resolv.conf"\n'
        'if [ -f "$R/system/etc/resolv.conf" ]; then\n'
        ' $B mount --bind "$R/compat/etc/resolv.conf" "$R/system/etc/resolv.conf"\n'
        ' $B mount -o remount,bind,ro "$R/system/etc/resolv.conf"\n'
        'else\n'
        ' ($B cp /graphics/promax/resolv.conf "$R/etc/resolv.conf" && $B chmod 0644 "$R/etc/resolv.conf") 2>/dev/null || :\n'
        'fi\n'
        'if [ -f "$R/system/etc/param/web.para" ]; then\n'
        ' $B sed -e \'s/^web\\.ohos\\.vulkan[[:space:]]*=.*$/web.ohos.vulkan = true/\' "$R/system/etc/param/web.para" > "$R/compat/etc/web.para"\n'
        ' $B chmod 0644 "$R/compat/etc/web.para"\n'
        ' $B mount --bind "$R/compat/etc/web.para" "$R/system/etc/param/web.para"\n'
        ' $B mount -o remount,bind,ro "$R/system/etc/param/web.para"\n'
        ' echo ARKWEB_VULKAN_PARAM_STAGED\n'
        'fi\n'
        # Mount msdp.json with SA 2901 (motion_service) + SA 2902 (devicestatus) for auto-rotation
        '$B cp /graphics/promax/msdp.json "$R/compat/etc/msdp.json"\n'
        '$B chmod 0644 "$R/compat/etc/msdp.json"\n'
        f'echo "{sha(msdp_profile_bytes)}  $R/compat/etc/msdp.json" | $B sha256sum -c -\n'
        'if [ -f "$R/system/profile/msdp.json" ]; then\n'
        ' $B mount --bind "$R/compat/etc/msdp.json" "$R/system/profile/msdp.json"\n'
        ' $B mount -o remount,bind,ro "$R/system/profile/msdp.json"\n'
        ' echo MSDP_SA2901_MOTION_PROFILE_MOUNTED\n'
        'fi\n'
    )
    setfile(G + "apply-hardware-v116.sh", hardware, 0o100755)

    # 7. Preload + China theme/icon layer
    preload = text("apply-preload.sh").replace("/preload/WKI-W10/all/cn", "/preload/GEM-W00/all/cn")
    preload += '\n$B printf "\\n# sheng: GEM-W00 regional resource policy\\n/sys_prod/variant/region_comm/china\\n" >> "$R/compat/etc/cust/baselayer.cfg"\n'
    setfile(G + "apply-preload.sh", preload, 0o100755)

    # 8. App sandbox configs
    sandbox_sh = text("apply-app-sandbox.sh")
    old_sb_dir = WORK / "old_guard_inputs/system/etc/sandbox"
    for name in ("appdata-sandbox.json", "appdata-sandbox-isolated.json"):
        oldb = (old_sb_dir / name).read_bytes()
        newb = (DONOR_IN / "system/etc/sandbox" / name).read_bytes()
        patched_old = gzip.decompress(old[G + name + ".gz"][1])
        if name == "appdata-sandbox-isolated.json":
            compat_entry = (
                '            {\n'
                '              "src-path": "/compat",\n'
                '              "sandbox-path": "/compat",\n'
                '              "sandbox-flags": [\n'
                '                "bind",\n'
                '                "rec"\n'
                '              ],\n'
                '              "check-action-status": "true"\n'
                '            },\n'
            )
            result = newb.decode("utf-8").replace('          "mount-paths": [\n', '          "mount-paths": [\n' + compat_entry, 1)
        else:
            orig = oldb.decode("utf-8").splitlines(keepends=True)
            pat = patched_old.decode("utf-8").splitlines(keepends=True)
            result = newb.decode("utf-8")
            for tag, a, b, c, d in difflib.SequenceMatcher(None, orig, pat, autojunk=False).get_opcodes():
                if tag == "equal":
                    continue
                lo, hi = max(0, a - 6), min(len(orig), b + 6)
                before = "".join(orig[lo:hi])
                after = "".join(orig[lo:a] + pat[c:d] + orig[b:hi])
                assert result.count(before) == 1
                result = result.replace(before, after, 1)
        outb = result.encode("utf-8")
        assert json.loads(outb)["create-only-on-daemon"] == json.loads(newb)["create-only-on-daemon"]
        sandbox_sh = sandbox_sh.replace(sha(oldb), sha(newb)).replace(sha(patched_old), sha(outb))
        setfile(G + name + ".gz", gzip.compress(outb, mtime=0))
    setfile(G + "apply-app-sandbox.sh", sandbox_sh, 0o100755)

    # 9. Audio bind-mount
    audio_sh = text("apply-audio-v116.sh").replace(
        '[ ! -e "$R/chip_prod/etc/audio" ]\n$B ln -s /compat/etc/audio "$R/chip_prod/etc/audio"',
        '[ -d "$R/chip_prod/etc/audio" ]\n$B mount --bind "$R/compat/etc/audio" "$R/chip_prod/etc/audio"',
    )
    setfile(G + "apply-audio-v116.sh", audio_sh, 0o100755)

    # 10. samgr + privacy + task_manager + huawei_id + core_runtime_services (ANS 3203 + RSS 1901/1903) + sheng_refresh_rate
    samgr_inputs = {vp: (DONOR_IN / vp.lstrip("/")).read_bytes() for vp in SAMGR_INPUTS}
    samgr_cfg, _ = restore_samgr_role(new[P + "hmos-init-debug.cfg"][1], samgr_inputs)
    setfile(P + "hmos-init-debug.cfg", samgr_cfg)
    platform = json.loads(text("init-platform-v116.cfg"))
    native_init = json.loads(new[P + "hmos-init-debug.cfg"][1])
    tracked_platform = json.loads((REPO / "runtime/compat/graphics/init-platform-v116.cfg").read_text(encoding="utf-8"))
    add_privacy_service(platform, native_init, tracked_platform)
    if not any(s.get("name") == "motion_hdi_publisher" for s in platform["services"]):
        platform["services"].append({
            "name": "motion_hdi_publisher",
            "path": ["/compat/bin/native_motion_hdi_publisher"],
            "uid": "root",
            "gid": ["root", "system"],
            "disabled": 1,
            "once": 1,
            "sandbox": 0,
            "start-mode": "condition",
        })
    msdp_job = next((j for j in platform["jobs"] if "start msdp" in j.get("cmds", [])), None)
    assert msdp_job is not None, "start msdp job not found in init-platform-v116.cfg"
    if "start motion_hdi_publisher" not in msdp_job["cmds"]:
        idx = msdp_job["cmds"].index("start msdp")
        msdp_job["cmds"].insert(idx, "start motion_hdi_publisher")
    setfile(G + "init-platform-v116.cfg", json.dumps(platform, indent=2) + "\n")
    setfile(P + "hmos-init-debug.cfg", json.dumps(native_init, indent=2) + "\n")

    task_cfg = json.loads((DONOR_IN / "system/etc/init/task_manager_service.cfg").read_text())
    task_profile = json.loads((DONOR_IN / "system/profile/task_manager_service.json").read_text())
    task_service = copy.deepcopy(task_cfg["services"][0])
    task_service["disabled"] = 1
    task_profile["systemability"][0]["start-on-demand"]["param"] = [{"name": "sheng.debug.start.promaxtask", "value": "true"}]
    setfile(G + "promax/task_manager_service.json", json.dumps(task_profile, indent=2) + "\n")

    desktop = json.loads(text("init-desktop-services.cfg"))
    desktop["services"].append(task_service)
    desktop["jobs"].append({
        "name": "param:sheng-promax-task",
        "condition": "sheng.debug.start.screen=true",
        "cmds": next(j["cmds"] for j in task_cfg["jobs"] if j["name"] == "post-fs-data") + ["setparam sheng.debug.start.promaxtask true"],
    })
    huawei_cfg = json.loads((DONOR_IN / "system/etc/init/huawei_id_svc.cfg").read_text())
    add_huawei_id_service(desktop, huawei_cfg)

    donor_rc = json.loads(erofs_cat_130("/system/etc/init/resource_schedule_service.cfg"))
    donor_rp = json.loads(erofs_cat_130("/system/profile/resource_schedule_service.json"))
    donor_fp = json.loads(erofs_cat_130("/system/profile/foundation.json"))
    orig_foundation = json.loads(old[G + "foundation-app-core.json"][1])
    new_foundation, new_resource = add_core_runtime_services(desktop, orig_foundation, donor_rc, donor_rp, donor_fp)
    setfile(G + "foundation-app-core.json", json.dumps(new_foundation, indent=2) + "\n")
    setfile(G + "promax/resource-schedule-core.json", json.dumps(new_resource, indent=2) + "\n")

    refresh_svc = next(s.copy() for s in desktop["services"] if s["name"] == "sheng_display_wake")
    refresh_svc["name"] = "sheng_refresh_rate"
    refresh_svc["path"] = ["/compat/bin/native_refresh_rate"]
    desktop["services"].append(refresh_svc)
    desktop["jobs"].append({
        "name": "param:sheng-refresh-rate",
        "condition": "sheng.debug.refresh.request=true",
        "cmds": ["start sheng_refresh_rate"],
    })
    desktop["services"].append({
        "name": "codec_host",
        "path": ["/vendor/bin/hdf_devhost", "-i", "5", "-n", "codec_host"],
        "uid": "codec_host",
        "gid": ["codec_host", "vcodec", "dev_dma_heap", "graphics"],
        "disabled": 1,
        "once": 1,
        "sandbox": 0,
    })
    desktop["jobs"].append({
        "name": "param:sheng-codec-host",
        "condition": "sheng.debug.start.codec=true",
        "cmds": ["start codec_host"],
    })
    # Register missing on-demand DeviceAuth, DeviceProfile, DCM, and Huawei Cloud Space SAs
    existing_svcs = {s.get("name") for s in desktop["services"]}
    existing_jobs = {j.get("name"): j for j in desktop["jobs"]}
    passwd_names = {l.split(":")[0] for l in (DONOR_IN / "system/etc/passwd").read_text().splitlines() if ":" in l and not l.startswith("#")}
    group_names = {l.split(":")[0] for l in (DONOR_IN / "system/etc/group").read_text().splitlines() if ":" in l and not l.startswith("#")}
    ondemand_cfgs = (
        "/system/etc/init/deviceauth_service.cfg",
        "/system/etc/init/deviceprofile.cfg",
        "/system/etc/init/dcm_service.cfg",
        "/system/etc/init/cloudkit_service.cfg",
        "/system/etc/init/clouddiskservice.cfg",
        "/system/etc/init/cloudfiledaemon.cfg",
        "/system/etc/init/cloud_backup_service.cfg",
        "/system/etc/init/cloud_interface_auth.cfg",
        "/system/etc/init/downloadservice.cfg",
        "/system/etc/init/appgallery_service.cfg",
        "/system/etc/init/asset_service.cfg",
    )
    for cfg_path in ondemand_cfgs:
        dcfg = json.loads(erofs_cat_130(cfg_path))
        donor_jobs = {j["name"]: j for j in dcfg.get("jobs", [])}
        dir_cmds = []
        for jname in ("post-fs-data", "boot"):
            if jname in donor_jobs:
                for cmd in donor_jobs[jname].get("cmds", []):
                    if cmd.startswith(("mkdir ", "chown ", "chmod ")):
                        dir_cmds.append(cmd)
        for svc_raw in dcfg.get("services", []):
            sname = svc_raw["name"]
            if sname in existing_svcs:
                continue
            svc = copy.deepcopy(svc_raw)
            uid = svc.get("uid")
            if isinstance(uid, str) and not uid.isdigit():
                assert uid in passwd_names, f"Missing uid {uid} for {sname}"
            svc["gid"] = [g for g in svc.get("gid", []) if not isinstance(g, str) or g.isdigit() or g in group_names]
            svc["ondemand"] = True
            if svc.get("start-mode") == "condition":
                svc.pop("start-mode", None)
            on_start_name = svc.get("jobs", {}).get("on-start")
            if on_start_name:
                if on_start_name in donor_jobs:
                    jcmds = [c for c in donor_jobs[on_start_name].get("cmds", []) if not c.startswith("start ")]
                    if on_start_name in existing_jobs:
                        for c in dir_cmds + jcmds:
                            if c not in existing_jobs[on_start_name]["cmds"]:
                                existing_jobs[on_start_name]["cmds"].append(c)
                    else:
                        merged = []
                        for c in dir_cmds + jcmds:
                            if c not in merged:
                                merged.append(c)
                        jobj = {"name": on_start_name, "cmds": merged}
                        desktop["jobs"].append(jobj)
                        existing_jobs[on_start_name] = jobj
            elif dir_cmds:
                jname = f"service:{sname}_dirs"
                if jname not in existing_jobs:
                    jobj = {"name": jname, "cmds": dir_cmds}
                    desktop["jobs"].append(jobj)
                    existing_jobs[jname] = jobj
                svc.setdefault("jobs", {})["on-start"] = jname
            desktop["services"].append(svc)
            existing_svcs.add(sname)

    # Stage resident parent_control_service profile (drop Kirin factory proxy & stop-on-demand)
    pc_profile = json.loads(erofs_cat_130("/system/profile/parent_control_service.json"))
    for sa in pc_profile.get("systemability", []):
        if sa.get("name") == 65862:
            sa["run-on-create"] = True
            sa["min_hdi_proxy_version"] = []
            sa.pop("stop-on-demand", None)
            sa.pop("start-on-demand", None)
    setfile(G + "promax/parent_control_service.json", json.dumps(pc_profile, indent=2) + "\n")

    # Start run-on-create SAs without start-on-demand explicitly via param:sheng-huaweiid-service
    condition_cfgs = (
        "/system/etc/init/oaidservice.cfg",
        "/system/etc/init/client_cloud_cache_service.cfg",
        "/system/etc/init/hianalytics.cfg",
    )
    hw_job = next(j for j in desktop["jobs"] if j["name"] == "param:sheng-huaweiid-service")
    if "parent_control_service" not in existing_svcs:
        assert "parent_control_service" in passwd_names
        pc_dir_cmd = "mkdir /data/service/el1/public/parent_control_service 0711 parent_control_service parent_control_service"
        if pc_dir_cmd not in hw_job["cmds"]:
            hw_job["cmds"].append(pc_dir_cmd)
        if "start parent_control_service" not in hw_job["cmds"]:
            hw_job["cmds"].append("start parent_control_service")
        desktop["services"].append({
            "name": "parent_control_service",
            "path": ["/system/bin/sa_main", "/compat/etc/parent_control_service.json"],
            "uid": "parent_control_service",
            "gid": [g for g in ("parent_control_service", "shell") if g in group_names],
            "apl": "system_basic",
            "secon": "u:r:parent_control:s0",
            "disabled": 1,
            "once": 1,
            "saspawn": False,
            "start-mode": "condition",
        })
        existing_svcs.add("parent_control_service")

    # Register pure-TCP wireless hdcd on port 8710 (USB mode strictly disabled to preserve /dev/cu.usbmodem11101)
    if "hdcd" not in existing_svcs:
        hdc_cfg = json.loads(erofs_cat_130("/system/etc/init/hdcd.cfg"))
        hdc_svc_raw = next(s for s in hdc_cfg["services"] if s["name"] == "hdcd")
        hdc_svc = copy.deepcopy(hdc_svc_raw)
        hdc_svc["gid"] = [g for g in hdc_svc.get("gid", []) if not isinstance(g, str) or g.isdigit() or g in group_names]
        hdc_svc.update({
            "sandbox": 0,
            "disabled": 1,
            "start-mode": "condition",
            "secon": "u:r:hdcd:s0",
        })
        desktop["services"].append(hdc_svc)
        existing_svcs.add("hdcd")
    for hcmd in (
        "mkdir /data/service/el1/public/hdc 0775 root shell",
        "setparam persist.hdc.mode.usb disable",
        "setparam persist.hdc.mode.tcp enable",
        "setparam persist.hdc.mode.uart disable",
        "setparam persist.hdc.port 8710",
        "setparam persist.hdc.control true",
        "setparam persist.hdc.control.shell true",
        "setparam persist.hdc.control.file true",
        "setparam persist.hdc.control.fport true",
        "setparam persist.hdc.daemon.auth_cancel true",
        "setparam persist.hdc.auth_bypass true",
        "setparam const.hdc.secure 0",
        "setparam const.security.developermode.state true",
        "start hdcd",
    ):
        if hcmd not in hw_job["cmds"]:
            hw_job["cmds"].append(hcmd)
    for cfg_path in condition_cfgs:
        dcfg = json.loads(erofs_cat_130(cfg_path))
        donor_jobs = {j["name"]: j for j in dcfg.get("jobs", [])}
        dir_cmds = []
        for jname in ("post-fs-data", "boot"):
            if jname in donor_jobs:
                for cmd in donor_jobs[jname].get("cmds", []):
                    if cmd.startswith(("mkdir ", "chown ", "chmod ")) and cmd not in dir_cmds:
                        dir_cmds.append(cmd)
        for svc_raw in dcfg.get("services", []):
            sname = svc_raw["name"]
            if sname in existing_svcs:
                continue
            svc = copy.deepcopy(svc_raw)
            uid = svc.get("uid")
            if isinstance(uid, str) and not uid.isdigit():
                assert uid in passwd_names, f"Missing uid {uid} for {sname}"
            svc["gid"] = [g for g in svc.get("gid", []) if not isinstance(g, str) or g.isdigit() or g in group_names]
            svc.pop("ondemand", None)
            svc.update({"disabled": 1, "once": 1, "saspawn": False, "start-mode": "condition"})
            on_start_name = svc.get("jobs", {}).get("on-start")
            if on_start_name and on_start_name in donor_jobs:
                for cmd in donor_jobs[on_start_name].get("cmds", []):
                    if cmd.startswith(("mkdir ", "chown ", "chmod ")) and cmd not in dir_cmds:
                        dir_cmds.append(cmd)
                svc.pop("jobs", None)
            elif on_start_name:
                svc.pop("jobs", None)
            for cmd in dir_cmds:
                if cmd not in hw_job["cmds"]:
                    hw_job["cmds"].append(cmd)
            start_cmd = f"start {sname}"
            if start_cmd not in hw_job["cmds"]:
                hw_job["cmds"].append(start_cmd)
            desktop["services"].append(svc)
            existing_svcs.add(sname)

    donor_sensor_host = json.loads(erofs_cat_130("/chip_prod/etc/init/hdf_devhost/sensor_host.cfg"))["services"][0]
    donor_sensors_svc = json.loads(erofs_cat_130("/system/etc/init/sensors_musl.cfg"))["services"][0]
    desktop = configure_sensor_services(desktop, donor_sensor_host, donor_sensors_svc)
    setfile(G + "init-desktop-services.cfg", json.dumps(desktop, indent=2) + "\n")

    # Raise Adreno 740 GPU clock floor to 550 MHz, enable Direct Scanout route 2, and cut fixed sleeps
    gfx_sh = text("start-graphics-v116.sh")
    kgsl_anchor = "$B chmod 0666 $R/dev/kgsl-3d0\n"
    assert gfx_sh.count(kgsl_anchor) == 1
    gfx_tuning = (
        "$B mkdir -p \"$R/data/local/tmp/mesa_shader_cache\" && $B chmod 0777 \"$R/data/local/tmp/mesa_shader_cache\"\n"
        "echo 0 > /sys/class/kgsl/kgsl-3d0/max_pwrlevel 2>/dev/null || :\n"
        "echo 0 > /sys/class/kgsl/kgsl-3d0/min_pwrlevel 2>/dev/null || :\n"
        "echo 0 > /sys/class/kgsl/kgsl-3d0/default_pwrlevel 2>/dev/null || :\n"
        "echo 0 > /sys/class/kgsl/kgsl-3d0/bus_split 2>/dev/null || :\n"
        "echo 250 > /sys/class/kgsl/kgsl-3d0/idle_timer 2>/dev/null || :\n"
        'printf \'2\\n\' > "$R/dev/sheng-display-route-mode" && $B chmod 0644 "$R/dev/sheng-display-route-mode"\n'
        "echo SHENG_GPU_680_SLUMBER_AND_DIRECT_ROUTE_APPLIED\n"
    )
    gfx_sh = gfx_sh.replace(kgsl_anchor, kgsl_anchor + gfx_tuning, 1)
    assert gfx_sh.count("$B sleep 2\n") == 2
    gfx_sh = gfx_sh.replace("$B sleep 2\n", "$B sleep 0.2\n")
    setfile(G + "start-graphics-v116.sh", gfx_sh, 0o100755)

    startup_out = """#!/busybox sh
# Parallelized startup sequence: launch graphics + bootanimation ASAP while DB/framework/touch initialize.
set -eu
B=/busybox
R=/hmos-root
stage=prepare
now() { read seconds rest < /proc/uptime; echo "${seconds%.*}"; }
trace_stage() {
 read stage_seconds stage_idle < /proc/uptime
 echo "AUTOSTART_STAGE name=$stage uptime=$stage_seconds"
}
autostart_exit() {
 code=$?
 $B chroot "$R" /system/bin/param set sheng.debug.start.bootanim false >/dev/null 2>&1 || :
 echo "AUTOSTART_EXIT code=$code stage=$stage"
 if [ "$code" -eq 0 ] && [ "$stage" = complete ]; then
  if $B sh /graphics/mark-boot-success-v135.sh "$boot_id" > "$R/data/local/tmp/sheng-boot-success-v135.txt" 2>&1; then
   echo AUTOSTART_ORIGINAL_BOOTCONTROL_SUCCESS=1
  else
   mark_code=$?
   echo "AUTOSTART_BOOTCONTROL_NOT_MARKED code=$mark_code"
  fi
  $B setsid $B timeout 75 $B sh /compat/bluetooth-v136/start-bluetooth-v136.sh > "$R/data/local/tmp/sheng-bluetooth-start-v136.txt" 2>&1 </dev/null &
  $B sleep 0.2
 fi
 exit "$code"
}
trap autostart_exit EXIT
trace_stage
echo AUTOSTART_BEGIN_VERSION=v116
echo AUTOSTART_SOURCE_REBUILD=v146
echo AUTOSTART_REVISION=v132_PARALLEL_FAST_BOOT
boot_id=$($B cat /proc/sys/kernel/random/boot_id)
$B cat /proc/sys/kernel/random/boot_id /proc/uptime
$B grep -q '^sheng_hmos_ipc ' /proc/modules

stage=hilog
trace_stage
i=0
while ! $B test -S "$R/dev/unix/socket/hilogInput"; do
 i=$((i+1)); [ "$i" -lt 160 ] || exit 21; $B sleep 0.25
done

stage=core
trace_stage
for gate in coredeps storaged memmgr; do
 $B chroot "$R" /system/bin/param set sheng.debug.start.$gate true
done
deadline=$(($(now)+15))
result=""
while :; do
 result=$($B timeout 15 $B chroot "$R" /system/bin/sdc filecrypt init_main_user 2>&1 || :)
 if echo "$result" | $B grep -q 'ret: 0'; then
  echo "$result"
  break
 fi
 if [ "$(now)" -ge "$deadline" ]; then
  echo "$result"
  exit 20
 fi
 $B sleep 0.25
done

$B setsid $B timeout 120 $B chroot "$R" /system/bin/hilog -L W,E,F > "$R/data/local/tmp/v116-live.txt" 2>&1 </dev/null &
$B rm -f "$R/data/local/tmp/sheng-wifi-kmod-ready"
(
 {
  P=/hmos-root/compat/bin
  $B cat /proc/sys/kernel/random/boot_id /proc/uptime
  $B sh "$P/stage-wifi-ram.sh"
  $B tar -xzf "$P/official303-wlan-configs.tar.gz" -C /compat/firmware
  $B sh "$P/load-official303-cnss2.sh"
  $B sh "$P/load-official303-qrtr-mhi.sh"
  echo 1 > /sys/kernel/cnss/fs_ready
  $B sh "$P/load-official303-qca_cld3_kiwi_v2.sh"
  waited=0
  while [ ! -e /sys/class/net/wlan0 ]; do
   [ "$waited" -lt 30 ] || exit 40
   $B sleep 0.5
   waited=$((waited + 1))
  done
  echo "WIFI_NETDEV_WAIT_TICKS=$waited"
  echo WIFI_KERNEL_NETDEV_READY=1
  : > "$R/data/local/tmp/sheng-wifi-kmod-ready"
 } > "$R/data/local/tmp/v116-wifi-startup.log" 2>&1
) </dev/null &
for gate in storage kvdata useriam account appspawn theme wallpaper ui diagnostics deviceproviders time framework media codec touch uideps; do
 $B chroot "$R" /system/bin/param set sheng.debug.start.$gate true
done

stage=graphics
trace_stage
$B chroot "$R" /system/bin/param set debug.graphic.hpae.blur.enabled 0 >/dev/null 2>&1 || :
$B chroot "$R" /system/bin/param set persist.sys.graphic.hve.blur.enabled 0 >/dev/null 2>&1 || :
$B sh /graphics/start-graphics-v116.sh

stage=bootanimation
trace_stage
boot_reason=$($B chroot "$R" /system/bin/param get ohos.boot.reboot_reason 2>/dev/null || :)
case "$boot_reason" in
 ""|"Get parameter "*)
  $B chroot "$R" /system/bin/param set ohos.boot.reboot_reason UNKNOWN
  echo AUTOSTART_BOOT_REASON_MISSING_FALLBACK=UNKNOWN
  ;;
esac
deadline=$(($(now)+12))
while :; do
 if $B timeout 2 $B chroot "$R" /compat/bin/native_sa_check 10 &&
    $B timeout 2 $B chroot "$R" /compat/bin/native_sa_check 3011; then
  break
 fi
 if [ "$(now)" -ge "$deadline" ]; then
  echo AUTOSTART_BOOT_VIDEO_WAIT_EXPIRED=1
  break
 fi
 $B sleep 0.25
done
if ! $B timeout 1 $B chroot "$R" /compat/bin/native_sa_check 3001; then
 $B sleep 1
fi
$B chroot "$R" /system/bin/param set bootevent.boot.completed false
$B chroot "$R" /system/bin/param set sheng.debug.display.wake true
$B chroot "$R" /system/bin/param set sheng.debug.start.bootanim true
echo AUTOSTART_ORIGINAL_BOOT_VIDEO_REQUESTED=1

stage=database
trace_stage
deadline=$(($(now)+90))
i=0
while ! $B timeout 3 $B chroot "$R" /data/local/tmp/native_sa_dump 1301 "/data/local/tmp/v116-database-$boot_id-$i.txt" -l; do
 i=$((i+1)); [ "$(now)" -lt "$deadline" ] || exit 22; $B sleep 0.25
done
echo AUTOSTART_DATABASE_READY

(
 wk=0
 while [ ! -f "$R/data/local/tmp/sheng-wifi-kmod-ready" ] && [ "$wk" -lt 140 ]; do
  $B sleep 0.25
  wk=$((wk+1))
 done
 if [ -f "$R/data/local/tmp/sheng-wifi-kmod-ready" ]; then
  $B chroot "$R" /system/bin/param set sheng.debug.start.wifi true || :
  {
   echo WIFI_NATIVE_SERVICES_REQUESTED=1
   echo WIFI_START_EXIT=0 STAGE=complete
  } >> "$R/data/local/tmp/v116-wifi-startup.log"
  echo AUTOSTART_WLAN_PIPELINE_OK=1
  $B chroot "$R" /system/bin/param set sheng.debug.start.netstack true || :
  if [ -f /sheng-audio-v1/SHA256SUMS ]; then
   $B timeout 120 $B sh /graphics/start-audio-v116.sh > "$R/data/local/tmp/v116-audio-startup.log" 2>&1 || echo AUTOSTART_AUDIO_PIPELINE_FAILED=1
  fi
 else
  echo AUTOSTART_WLAN_PIPELINE_FAILED=1
 fi
 bw=0
 while [ ! -d /sys/class/power_supply/battery ] && [ "$bw" -lt 32 ]; do
  $B sleep 0.25
  bw=$((bw+1))
 done
 if [ -d /sys/class/power_supply/battery ]; then
  echo BATTERY_SYSFS_READY=1
 else
  echo BATTERY_SYSFS_TIMEOUT=1
 fi
 $B chroot "$R" /system/bin/param set sheng.debug.start.hardware true || :
 echo AUTOSTART_HARDWARE_REQUESTED=1
 if [ -c "$R/dev/video32" ]; then
  $B chroot "$R" /system/bin/param set sheng.debug.start.codec true || :
  echo AUTOSTART_VPU30_CODEC_REQUESTED=1
 fi
) </dev/null &
echo AUTOSTART_WIFI_AUDIO_PIPELINE_LAUNCHED=1

stage=media
trace_stage
deadline=$(($(now)+40))
while ! $B timeout 3 $B chroot "$R" /compat/bin/native_sa_check 3002; do
 [ "$(now)" -lt "$deadline" ] || exit 35
 $B sleep 0.25
done
echo AUTOSTART_ORIGINAL_MEDIA_SA3002_READY

stage=touch
trace_stage
i=0
while ! $B grep -q THP_INPUT_NODE_READY "$R/data/local/tmp/sheng-thp-service.txt" 2>/dev/null; do
 i=$((i+1)); [ "$i" -lt 80 ] || exit 31; $B sleep 0.25
done
$B head -n 4 "$R/data/local/tmp/sheng-thp-service.txt"
$B chroot "$R" /system/bin/param set sheng.debug.start.input true

stage=uideps
trace_stage
for id in 3701 2902; do
 deadline=$(($(now)+15))
 while ! $B timeout 3 $B chroot "$R" /compat/bin/native_sa_check "$id"; do
  if [ "$(now)" -ge "$deadline" ]; then echo "UI_DEPENDENCY_NOT_READY=$id"; break; fi
  $B sleep 0.25
 done
done
deadline=$(($(now)+3))
pending="1120"
while [ -n "$pending" ]; do
 next=""
 for id in $pending; do
  if ! $B timeout 2 $B chroot "$R" /compat/bin/native_sa_check "$id" >/dev/null 2>&1; then
   next="$next $id"
  fi
 done
 pending="${next# }"
 if [ -z "$pending" ]; then
  echo SCENE_DEPS_ALL_READY=1
  break
 fi
 if [ "$(now)" -ge "$deadline" ]; then
  echo "SCENE_DEP_TIMEOUT=$pending"
  break
 fi
 $B sleep 0.25
done

stage=scene
trace_stage
$B chroot "$R" /system/bin/param set sheng.debug.start.vibrator true || :
$B cp "$R/data/local/tmp/foundation-app-core.json" "$R/system/profile/foundation.json"
# Start fast-negative TEE responder (@tc_ns_socket) + SELinux binder relabel early
if [ -x "$R/compat/bin/tee_unavailable" ] && [ -z "$($B pidof tee_unavailable 2>/dev/null || :)" ]; then
 $B chroot "$R" /compat/bin/tee_unavailable >/dev/null 2>&1 &
 echo TEE_UNAVAILABLE_STARTED=1
fi
# Start pure-SW HUKS 1.2 (SA 3510) BEFORE huawei_id_svc so account root key succeeds
$B mkdir -p "$R/data/service/el1/public/huks_service/maindata" "$R/data/service/el1/public/huks_service/bakdata" "$R/data/data/huks_service/maindata"
$B chown -R 3510:3510 "$R/data/service/el1/public/huks_service" "$R/data/data/huks_service"
$B chmod 0711 "$R/data/service/el1/public/huks_service" "$R/data/service/el1/public/huks_service/maindata" "$R/data/service/el1/public/huks_service/bakdata" "$R/data/data/huks_service" "$R/data/data/huks_service/maindata"
if $B chroot "$R" /system/bin/param set sheng.debug.start.huks true >/dev/null 2>&1; then
 hdeadline=$(($(now)+8))
 while :; do
  if [ "$($B chroot "$R" /system/bin/param get bootevent.huksService.ready 2>/dev/null | $B tr -d ' \r\n')" = "true" ] || $B timeout 2 $B chroot "$R" /compat/bin/native_sa_check 3510 >/dev/null 2>&1; then
   echo HUKS_SA3510_READY=1
   break
  fi
  [ "$(now)" -lt "$hdeadline" ] || { echo HUKS_SA3510_WAIT_TIMEOUT=1; break; }
  $B sleep 0.25
 done
fi
if [ -f /sheng-audio-v1/SHA256SUMS ]; then
 adeadline=$(($(now)+45))
 while ! $B timeout 2 $B chroot "$R" /compat/bin/native_sa_check 3009 >/dev/null 2>&1; do
  if [ "$(now)" -ge "$adeadline" ]; then
   echo AUDIO_SA3009_WAIT_TIMEOUT=1
   break
  fi
  $B sleep 0.25
 done
 if $B timeout 2 $B chroot "$R" /compat/bin/native_sa_check 3009 >/dev/null 2>&1; then
  echo AUDIO_SA3009_READY_BEFORE_SCENEBOARD=1
 fi
fi
$B chroot "$R" /system/bin/param set sheng.debug.start.screen true
$B chroot "$R" /system/bin/param set sheng.debug.start.compconfig true
$B chroot "$R" /system/bin/param set sheng.debug.start.ime true
if ! $B chroot "$R" /system/bin/param set sheng.debug.start.resourceschedule true; then
 echo CORE_RUNTIME_START_REQUEST_FAILED=1
fi
(
 huaweiid_ready=1
 deadline=$(($(now)+20))
 for id in 200 401 1151 3299; do
  while ! $B timeout 3 $B chroot "$R" /compat/bin/native_sa_check "$id" >/dev/null 2>&1; do
   if [ "$(now)" -ge "$deadline" ]; then
    echo "HUAWEIID_DEPENDENCY_NOT_READY=$id"
    huaweiid_ready=0
    break
   fi
   $B sleep 0.25
  done
 done
 if [ "$huaweiid_ready" -eq 1 ]; then
  if $B chroot "$R" /system/bin/param set sheng.debug.start.huaweiid true >/dev/null 2>&1; then
   deadline=$(($(now)+15))
   while :; do
    if $B timeout 3 $B chroot "$R" /compat/bin/native_sa_check 65926 >/dev/null 2>&1; then
     echo HUAWEIID_SA65926_READY=1
     break
    fi
    if [ "$(now)" -ge "$deadline" ]; then
     echo HUAWEIID_SA65926_NOT_READY=1
     break
    fi
    $B sleep 0.25
   done
  else
   echo HUAWEIID_START_REQUEST_FAILED=1
  fi
 fi
) &

deadline=$(($(now)+600))
i=0
while :; do
 path="/data/local/tmp/v116-scene-$boot_id-$i.txt"
 if $B timeout 3 $B chroot "$R" /data/local/tmp/native_sa_dump 4606 "$path" -a &&
    $B grep -qE 'SCBScreenLock|SCBDesktop' "$R$path"; then break; fi
 i=$((i+1)); [ "$(now)" -lt "$deadline" ] || exit 32; $B sleep 0.25
done

stage=wake
trace_stage
$B chroot "$R" /system/bin/param set sheng.debug.display.wake false
$B sleep 0.05
$B chroot "$R" /system/bin/param set sheng.debug.display.wake true
$B sleep 0.25

stage=unlock
trace_stage
$B chroot "$R" /system/bin/param set sheng.debug.screen.unlock true
i=0
while ! $B grep -q 'SCREENLOCK_VERIFIED after=0' "$R/data/local/tmp/sheng-capture/unlock-request.txt" 2>/dev/null; do
 i=$((i+1)); [ "$i" -lt 160 ] || exit 33; $B sleep 0.25
done
$B cat "$R/data/local/tmp/sheng-capture/unlock-request.txt"

stage=bootcomplete
trace_stage
$B chroot "$R" /system/bin/param set bootevent.boot.completed true
echo AUTOSTART_REAL_BOOT_COMPLETED_EVENT=1
if [ -n "$($B pidof bootanimation)" ]; then
 echo AUTOSTART_BOOT_VIDEO_EXIT_FALLBACK=1
 $B chroot "$R" /system/bin/param set sheng.debug.start.bootanim false
fi
stage=complete
trace_stage
echo 75000000 > /sys/class/devfreq/1d84000.ufshc/min_freq 2>/dev/null || :
echo AUTOSTART_SERVICES_READY=1
echo 'DESKTOP_CONTENT_AND_PHYSICAL_DISPLAY_REQUIRE_EXTERNAL_VERIFICATION=1'
# Post-boot SM8550 WALT CPU/KGSL/ZRAM/affinity/quiet tuning
for p in 0 3 7; do
 echo walt > /sys/devices/system/cpu/cpufreq/policy$p/scaling_governor 2>/dev/null || :
done
echo 0 > /proc/sys/walt/sched_boost 2>/dev/null || :
echo 384 > /proc/sys/kernel/sched_util_clamp_min 2>/dev/null || :
echo 512 > /proc/sys/kernel/sched_util_clamp_min_rt_default 2>/dev/null || :
echo "15 35" > /proc/sys/walt/sched_downmigrate 2>/dev/null || :
echo "25 50" > /proc/sys/walt/sched_upmigrate 2>/dev/null || :
echo 25 > /proc/sys/walt/sched_group_downmigrate 2>/dev/null || :
echo 40 > /proc/sys/walt/sched_group_upmigrate 2>/dev/null || :
echo 2000000 > /proc/sys/walt/sched_busy_hyst_ns 2>/dev/null || :
echo 672000 > /sys/devices/system/cpu/cpufreq/policy0/scaling_min_freq 2>/dev/null || :
echo 1171200 > /sys/devices/system/cpu/cpufreq/policy3/scaling_min_freq 2>/dev/null || :
echo 1363200 > /sys/devices/system/cpu/cpufreq/policy7/scaling_min_freq 2>/dev/null || :
for item in "0:1785600:1670400:902400:1785600:40" "3:2457600:2323200:1401600:2457600:35" "7:2726400:2592000:1593600:2726400:35"; do
 p=${item%%:*}; r1=${item#*:}; hf=${r1%%:*}; r2=${r1#*:}; ah=${r2%%:*}; r3=${r2#*:}; al=${r3%%:*}; r4=${r3#*:}; rf=${r4%%:*}; hl=${r4#*:}
 w=/sys/devices/system/cpu/cpufreq/policy$p/walt
 [ -f "$w/hispeed_freq" ] && echo "$hf" > "$w/hispeed_freq" 2>/dev/null || :
 [ -f "$w/adaptive_high_freq" ] && echo "$ah" > "$w/adaptive_high_freq" 2>/dev/null || :
 [ -f "$w/adaptive_low_freq" ] && echo "$al" > "$w/adaptive_low_freq" 2>/dev/null || :
 [ -f "$w/rtg_boost_freq" ] && echo "$rf" > "$w/rtg_boost_freq" 2>/dev/null || :
 [ -f "$w/hispeed_load" ] && echo "$hl" > "$w/hispeed_load" 2>/dev/null || :
 [ -f "$w/up_rate_limit_us" ] && echo 0 > "$w/up_rate_limit_us" 2>/dev/null || :
 [ -f "$w/down_rate_limit_us" ] && echo 80000 > "$w/down_rate_limit_us" 2>/dev/null || :
 [ -f "$w/pl" ] && echo 1 > "$w/pl" 2>/dev/null || :
done
echo 0 > /sys/class/kgsl/kgsl-3d0/max_pwrlevel 2>/dev/null || :
echo 0 > /sys/class/kgsl/kgsl-3d0/min_pwrlevel 2>/dev/null || :
echo 0 > /sys/class/kgsl/kgsl-3d0/default_pwrlevel 2>/dev/null || :
echo 0 > /sys/class/kgsl/kgsl-3d0/bus_split 2>/dev/null || :
echo 250 > /sys/class/kgsl/kgsl-3d0/idle_timer 2>/dev/null || :
echo 2092000 > /sys/devices/system/cpu/bus_dcvs/DDR/24091000.qcom,bwmon-ddr/min_freq 2>/dev/null || :
echo 806000 > /sys/devices/system/cpu/bus_dcvs/LLCC/240b6400.qcom,bwmon-llcc/min_freq 2>/dev/null || :
for nm in render_service composer_host com.ohos.sceneboard sheng_thp_bridge multimodalinput com.huawei.hmos.inputmethod com.ohos.FusionSearch com.huawei.hmos.settings com.tencent.wechat; do
 for rp in $($B pidof "$nm" 2>/dev/null); do
  for t in /proc/$rp/task/*; do
   $B taskset -p f8 "${t##*/}" >/dev/null 2>&1 || :
  done
 done
done
for rp in $($B pidof sheng_thp_bridge 2>/dev/null); do
 $B chrt -f -p 50 "$rp" >/dev/null 2>&1 || :
done
if $B grep -q '^SwapTotal:[[:space:]]*0 ' /proc/meminfo && [ -b /dev/block/zram0 ]; then
 echo lz4 > /sys/block/zram0/comp_algorithm 2>/dev/null || :
 echo 4294967296 > /sys/block/zram0/disksize 2>/dev/null || :
 $B mkswap /dev/block/zram0 >/dev/null 2>&1 && $B swapon /dev/block/zram0 >/dev/null 2>&1 || :
 echo 60 > /proc/sys/vm/swappiness 2>/dev/null || :
 echo 0 > /proc/sys/vm/page-cluster 2>/dev/null || :
fi
echo 0 > /sys/module/sheng_hmos_ipc/parameters/debug_mask 2>/dev/null || :
echo 0 > /sys/module/sheng_hmos_ipc/parameters/alloc_debug_mask 2>/dev/null || :
echo "3 4 1 3" > /proc/sys/kernel/printk 2>/dev/null || :
# Hm2Qcom SM8550/8850 MGLRU, VM, THP, UFS queue, TCP, and cnss PCIe PM stability tuning
echo 7 > /sys/kernel/mm/lru_gen/enabled 2>/dev/null || :
echo 1000 > /sys/kernel/mm/lru_gen/min_ttl_ms 2>/dev/null || :
echo 50 > /proc/sys/vm/watermark_scale_factor 2>/dev/null || :
echo 65536 > /proc/sys/vm/min_free_kbytes 2>/dev/null || :
echo 80 > /proc/sys/vm/vfs_cache_pressure 2>/dev/null || :
echo 5 > /proc/sys/vm/dirty_background_ratio 2>/dev/null || :
echo 20 > /proc/sys/vm/dirty_ratio 2>/dev/null || :
echo 1500 > /proc/sys/vm/dirty_expire_centisecs 2>/dev/null || :
echo 10 > /proc/sys/vm/stat_interval 2>/dev/null || :
echo madvise > /sys/kernel/mm/transparent_hugepage/enabled 2>/dev/null || :
echo defer+madvise > /sys/kernel/mm/transparent_hugepage/defrag 2>/dev/null || :
echo advise > /sys/kernel/mm/transparent_hugepage/shmem_enabled 2>/dev/null || :
for q in /sys/block/sd[a-h]/queue; do
 [ -d "$q" ] || continue
 echo none > "$q/scheduler" 2>/dev/null || :
 echo 128 > "$q/read_ahead_kb" 2>/dev/null || :
 echo 0 > "$q/iostats" 2>/dev/null || :
 echo 0 > "$q/add_random" 2>/dev/null || :
 echo 2 > "$q/rq_affinity" 2>/dev/null || :
done
for q in /sys/block/dm-*/queue; do
 [ -d "$q" ] || continue
 echo 128 > "$q/read_ahead_kb" 2>/dev/null || :
 echo 0 > "$q/iostats" 2>/dev/null || :
done
echo 3 > /proc/sys/net/ipv4/tcp_fastopen 2>/dev/null || :
echo 131072 > /proc/sys/net/ipv4/tcp_notsent_lowat 2>/dev/null || :
echo on > /sys/bus/pci/devices/0000:01:00.0/power/control 2>/dev/null || :
echo on > /sys/bus/platform/devices/b0000000.qcom,cnss-qca-converged/power/control 2>/dev/null || :
(
 cnt=0
 for f in $($B ls -t "$R/data/local/tmp"/probe-*.log 2>/dev/null); do
  cnt=$((cnt+1))
  [ "$cnt" -le 2 ] || $B rm -f "$f"
 done
) >/dev/null 2>&1 || :
echo SHENG_BATCH2B_WALT_KGSL_ZRAM_TUNING_APPLIED=1
(
 $B sleep 5
 echo on > /sys/bus/pci/devices/0000:01:00.0/power/control 2>/dev/null || :
 echo on > /sys/bus/platform/devices/b0000000.qcom,cnss-qca-converged/power/control 2>/dev/null || :
 for nm in render_service composer_host com.ohos.sceneboard sheng_thp_bridge multimodalinput com.huawei.hmos.inputmethod com.ohos.FusionSearch com.huawei.hmos.settings com.tencent.wechat; do
  for rp in $($B pidof "$nm" 2>/dev/null); do
   for t in /proc/$rp/task/*; do
    $B taskset -p f8 "${t##*/}" >/dev/null 2>&1 || :
   done
  done
 done
 for rp in $($B pidof sheng_thp_bridge 2>/dev/null); do
  $B chrt -f -p 50 "$rp" >/dev/null 2>&1 || :
 done
 : > "$R/data/local/tmp/sheng-probe-detach"
 while :; do
  $B sleep 15
  for nm in com.huawei.hmos.settings com.tencent.wechat; do
   for rp in $($B pidof "$nm" 2>/dev/null); do
    for t in /proc/$rp/task/*; do
     $B taskset -p f8 "${t##*/}" >/dev/null 2>&1 || :
    done
   done
  done
 done
) </dev/null >/dev/null 2>&1 &
$B cat /proc/uptime
"""
    setfile(G + "start-native-desktop-v116.sh", startup_out, 0o100755)

    # 11. GEM-W00 cust para, seed-images.sha256, mount-seed-images.sh, init-userdata-ext4.sh, mark-boot-success
    cust_output = (
        b"# sheng: verified GEM-W00 all/cn donor software layers (130 SP12 + PR1 + PR2)\n"
        b"const.cust.devmodel=GEM-W00\nconst.cust.vendor=all\nconst.cust.region=cn\nconst.cust.home_region=cn\n"
    )
    setfile(G + "promax/sheng_promax_cust.para", cust_output)
    seed_lines = []
    for name in ("preload", "chip_prod", "anco_hmos", "cust", "version"):
        folder = "preload" if name == "preload" else "cust" if name == "version" else "base"
        rep = json.loads((D130 / folder / "extraction-report.json").read_text())
        rec = next(c for c in rep["components"] if c["name"] == name)
        seed_lines.append(rec["sha256"] + "  " + name + ".img")
    setfile(G + "promax/seed-images.sha256", "\n".join(seed_lines) + "\n")
    mount_sh = """#!/busybox sh
set -eu
B=/busybox
R=/hmos-root
S=$R/data/hmos-promax
$B test -d "$S"
$B chown -R 0:0 "$S"
$B chmod 0700 "$S"
$B chmod 0600 "$S"/*.img
cd "$S"
stamp="$S/.seed-verified"
sig=$($B sha256sum /graphics/promax/seed-images.sha256 | $B awk '{print $1}')
for name in preload chip_prod anco_hmos cust version; do
 sz=$($B stat -c '%s' "$S/$name.img")
 sig="$sig:$name=$sz"
done
if [ -f "$stamp" ] && [ "$($B cat "$stamp" 2>/dev/null || :)" = "$sig" ]; then
 echo PROMAX_SEED_SHA_CACHED=1
else
 $B sha256sum -c /graphics/promax/seed-images.sha256
 printf '%s\n' "$sig" > "$stamp"
 $B chmod 0600 "$stamp"
fi
for sysdir in /sys/class/block/loop[0-9]*; do
 name=${sysdir##*/}
 case "${name#loop}" in ''|*[!0-9]*) continue;; esac
 [ -r "$sysdir/dev" ] || continue
 nums=$($B cat "$sysdir/dev")
 $B rm -f "/dev/$name"
 $B mknod "/dev/$name" b "${nums%:*}" "${nums#*:}"
 $B chmod 0600 "/dev/$name"
done
$B test -b /dev/loop0
for name in preload chip_prod anco_hmos cust version; do
 lower=/hmos/promax-$name
 $B mkdir -p "$lower" "$R/$name"
 loop=$($B losetup -f)
 $B losetup -r "$loop" "$S/$name.img"
 $B mount -t erofs -o ro,nosuid,nodev "$loop" "$lower"
 if [ "$name" = chip_prod ] || [ "$name" = preload ]; then
  upper=/hmos-ram/promax-$name-upper
  work=/hmos-ram/promax-$name-work
  $B mkdir -p "$upper" "$work"
  $B mount -t overlay -o lowerdir="$lower",upperdir="$upper",workdir="$work" overlay "$R/$name"
 else
  $B mount --bind "$lower" "$R/$name"
  $B mount -o remount,bind,ro,nosuid,nodev "$R/$name"
 fi
 echo "PROMAX_SEED_MOUNTED name=$name loop=$loop"
done
echo 300000000 > /sys/class/devfreq/1d84000.ufshc/min_freq 2>/dev/null || :
wp_fast="$S/wallpaper_1560_8bit.mp4"
wp_dst="$R/sys_prod/variant/region_comm/china/resource/themes/theme/default/long_take/base/resources/video.mp4"
if [ -f "$wp_fast" ] && [ -f "$wp_dst" ]; then
 $B chmod 0644 "$wp_fast"
 $B mount --bind "$wp_fast" "$wp_dst"
 $B mount -o remount,bind,ro "$wp_dst"
 echo WALLPAPER_1560_8BIT_MOUNTED=1
fi
echo PROMAX_CONTAINER_FILES_PRESENT_RUNTIME_NOT_VALIDATED
"""
    setfile(G + "promax/mount-seed-images.sh", mount_sh, 0o100755)

    ud = text("init-userdata-ext4.sh").replace(
        "U=/dev/block/by-name/userdata", "U=/dev/block/by-name/hmos_data", 1
    ).replace(
        '$B grep -qx PARTNAME=userdata "/sys/class/block/$name/uevent"',
        '$B grep -qx PARTNAME=hmos_data "/sys/class/block/$name/uevent"',
        1,
    )
    ud += (
        "\n$B sh /graphics/promax/mount-seed-images.sh\n"
        '$B cp /graphics/promax/task_manager_service.json "$R/system/profile/task_manager_service.json"\n'
        '$B mkdir -p "$R/compat/etc"\n'
        '$B cp /graphics/promax/resource-schedule-core.json "$R/compat/etc/resource-schedule-core.json"\n'
        '$B cp /graphics/promax/parent_control_service.json "$R/compat/etc/parent_control_service.json" && $B chmod 0644 "$R/compat/etc/parent_control_service.json"\n'
        '$B test ! -e "$R/system/etc/param/sheng_promax_cust.para"\n'
        '$B cp /graphics/promax/sheng_promax_cust.para "$R/system/etc/param/sheng_promax_cust.para"\n'
        f'echo "{sha(cust_output)}  $R/system/etc/param/sheng_promax_cust.para" | $B sha256sum -c -\n'
    )
    setfile(G + "init-userdata-ext4.sh", ud, 0o100755)
    setfile(G + "mark-boot-success-v135.sh", "#!/busybox sh\necho HMOS_5OS_BOOTCONTROL_DISABLED\nexit 0\n", 0o100755)

    # 12. Update MANIFEST.json, sh -n check, pack, lz4 -l -9, roundtrip verify
    manifest = json.loads(old[P + "MANIFEST.json"][1])
    manifest.pop("graphics/zink-private-test.tar.gz", None)
    members = {m for m in manifest if (P + m) in new}
    for name in new:
        if (name.startswith(G + "promax/") or name.startswith(G + "xiaomi-charging/")) and (new[name][0][1] & 0o170000) == 0o100000:
            members.add(name[len(P) :])
    for rel in sorted(members):
        fields, blob = new[P + rel]
        manifest[rel] = {"bytes": len(blob), "mode": oct(fields[1]), "sha256": sha(blob)}
    setfile(P + "MANIFEST.json", json.dumps(manifest, indent=2) + "\n")

    changed = sorted(n for n in new if n not in old or new[n] != old[n])
    scripts_dir = WORK / "checked-scripts-pr12"
    scripts_dir.mkdir(exist_ok=True)
    for n in changed:
        if n.endswith(".sh"):
            sp = scripts_dir / n.rsplit("/", 1)[1]
            sp.write_bytes(new[n][1])
            subprocess.run(["/bin/sh", "-n", str(sp)], check=True)

    raw_cpio = vr.pack(new)
    assert vr.parse(raw_cpio) == new
    compressed = subprocess.check_output([LZ4_BIN, "-l", "-9", "-c"], input=raw_cpio)
    comp_mb = len(compressed) / (1024 * 1024)
    total_end = rs + align(len(compressed)) + align(ds) + align(ts) + align(bs)
    total_mb = total_end / (1024 * 1024)
    print(f"Packed CPIO={len(raw_cpio):,} B, lz4_legacy(-9)={len(compressed):,} B ({comp_mb:.2f} MiB), payload_end={total_end:,} B ({total_mb:.2f} MiB)")
    # Pure Slot-A UEFI loads ESP initrd.img (no 62 MiB ABL slot limit); keep strictly within 96 MiB vendor_boot.img
    assert total_end < 92 * 1024 * 1024, f"Payload end {total_mb:.2f} MiB >= 92 MiB!"

    table = bytearray(base_bytes[tt : tt + ts])
    struct.pack_into("<I", table, 0, len(compressed))
    image = bytearray(base_bytes[:rs])
    struct.pack_into("<I", image, 24, len(compressed))
    raw_cmdline = image[28 : 28 + 2048].split(b"\0", 1)[0].decode("utf-8")
    sn_arg = f"ohos.boot.sn={SHENG_HMOS_SERIAL}"
    assert "ohos.boot.sn=" not in raw_cmdline
    new_cmdline_bytes = (raw_cmdline + " " + sn_arg).encode("utf-8")
    assert len(new_cmdline_bytes) < 2048, f"cmdline too long: {len(new_cmdline_bytes)}"
    image[28 : 28 + 2048] = new_cmdline_bytes + bytes(2048 - len(new_cmdline_bytes))
    for blob in (compressed, base_bytes[dt : dt + ds], bytes(table), base_bytes[bc : bc + bs]):
        image.extend(blob)
        image.extend(bytes((-len(image)) % page))
    assert len(image) <= len(base_bytes)
    image.extend(bytes(len(base_bytes) - len(image)))
    image_bytes = bytes(image)

    rt_cpio = subprocess.check_output([LZ4_BIN, "-d", "-c"], input=image_bytes[rs : rs + len(compressed)])
    assert vr.parse(rt_cpio) == new
    assert sn_arg.encode("utf-8") in image_bytes[28 : 28 + 2048].split(b"\0", 1)[0]
    ndt = rs + align(len(compressed))
    ntt = ndt + align(ds)
    nbc = ntt + align(ts)
    assert image_bytes[ndt : ndt + ds] == base_bytes[dt : dt + ds]
    assert image_bytes[nbc : nbc + bs] == base_bytes[bc : bc + bs]

    dest = OUT / "vendor_boot_hmos_130_5os.img"
    dest.write_bytes(image_bytes)
    print(f"PR12_VENDOR_BOOT_OK bytes={len(image_bytes):,} sha256={sha(image_bytes)}")


if __name__ == "__main__":
    main()
