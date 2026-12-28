#!/usr/bin/env python3
"""Standalone cross-build of OpenHarmony 5.0.0 pure-SW RKC libhuks_engine_core_standard.z.so."""
from __future__ import annotations

import argparse
import concurrent.futures
import os
import shutil
import subprocess
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WORK = Path()
HUKS = Path()
BCF = Path()
CLANG = ""
STRIP = ""
NM = ""
READELF = ""
CRYPTO_DIR = Path()
OPENSSL_INC = Path()
STUB_C = ROOT / "compat/security/huks_core_stubs.c"
OBJ_DIR = Path()
OUT_SO = Path()
STUB_INC = Path()
HUKS_UDID = "00000000000000000000000000000000"
SOURCES: list[Path] = []
INCLUDES: list[Path] = []
CFLAGS: list[str] = []


def configure(args: argparse.Namespace) -> None:
    global WORK, HUKS, BCF, CLANG, STRIP, NM, READELF, CRYPTO_DIR, OPENSSL_INC
    global OBJ_DIR, OUT_SO, STUB_INC, HUKS_UDID, SOURCES, INCLUDES, CFLAGS
    WORK = args.work_dir.resolve()
    HUKS = args.huks_src.resolve()
    BCF = args.bcf_src.resolve()
    llvm = args.sdk.resolve() / "llvm/bin"
    CLANG = str(llvm / "clang")
    STRIP = str(llvm / "llvm-strip")
    NM = str(llvm / "llvm-nm")
    READELF = str(llvm / "llvm-readelf")
    CRYPTO_DIR = args.crypto_dir.resolve()
    OPENSSL_INC = args.openssl_include.resolve()
    OBJ_DIR = WORK / "huks_core_objs"
    OUT_SO = args.out.resolve()
    STUB_INC = WORK / "huks_stub_inc"
    HUKS_UDID = args.udid

    (STUB_INC / "hilog").mkdir(parents=True, exist_ok=True)
    (STUB_INC / "hilog/log.h").write_text(
        """#ifndef STUB_HILOG_LOG_H
#define STUB_HILOG_LOG_H
#define LOG_CORE 0
#define LOG_DEBUG 3
#define LOG_INFO 4
#define LOG_WARN 5
#define LOG_ERROR 6
#define LOG_FATAL 7
int HiLogPrint(int type, int level, unsigned int domain, const char *tag, const char *fmt, ...);
#define HILOG_DEBUG(t, ...) ((void)0)
#define HILOG_INFO(t, ...) ((void)0)
#define HILOG_WARN(t, ...) HiLogPrint(t, LOG_WARN, 0xD002F06, "HUKS_CORE", __VA_ARGS__)
#define HILOG_ERROR(t, ...) HiLogPrint(t, LOG_ERROR, 0xD002F06, "HUKS_CORE", __VA_ARGS__)
#define HILOG_FATAL(t, ...) HiLogPrint(t, LOG_FATAL, 0xD002F06, "HUKS_CORE", __VA_ARGS__)
#define HiLogIsLoggable(d, t, l) (0)
#endif
""",
        encoding="utf-8",
    )

    SOURCES = [
    # bounds_checking_function (only core memory/string/snprintf functions needed by HUKS)
    BCF / "src/memcpy_s.c",
    BCF / "src/memmove_s.c",
    BCF / "src/memset_s.c",
    BCF / "src/strcpy_s.c",
    BCF / "src/strncpy_s.c",
    BCF / "src/strcat_s.c",
    BCF / "src/strncat_s.c",
    BCF / "src/snprintf_s.c",
    BCF / "src/vsnprintf_s.c",
    BCF / "src/sprintf_s.c",
    BCF / "src/vsprintf_s.c",
    BCF / "src/sscanf_s.c",
    BCF / "src/vsscanf_s.c",
    BCF / "src/strtok_s.c",
    BCF / "src/securecutil.c",
    BCF / "src/secureprintoutput_a.c",
    BCF / "src/secureinput_a.c",
    # stubs
    STUB_C,
    # core engine
    HUKS / "services/huks_standard/huks_engine/main/core/src/hks_auth.c",
    HUKS / "services/huks_standard/huks_engine/main/core/src/hks_chipset_platform_decrypt.c",
    HUKS / "services/huks_standard/huks_engine/main/core/src/hks_core_interfaces.c",
    HUKS / "services/huks_standard/huks_engine/main/core/src/hks_core_service.c",
    HUKS / "services/huks_standard/huks_engine/main/core/src/hks_core_service_three_stage.c",
    HUKS / "services/huks_standard/huks_engine/main/core/src/hks_keyblob.c",
    HUKS / "services/huks_standard/huks_engine/main/core/src/hks_keynode.c",
    HUKS / "services/huks_standard/huks_engine/main/core/src/hks_secure_access.c",
    HUKS / "services/huks_standard/huks_engine/main/core/src/hks_sm_import_wrap_key.c",
    HUKS / "services/huks_standard/huks_engine/main/core/src/hks_upgrade_key.c",
    # core dependency (skip hks_core_useriam_wrap.cpp; stubbed)
    HUKS / "services/huks_standard/huks_engine/main/core_dependency/src/hks_chipset_platform_key_hardcoded.c",
    # device_cert_manager
    HUKS / "services/huks_standard/huks_engine/main/device_cert_manager/src/dcm_asn1.c",
    HUKS / "services/huks_standard/huks_engine/main/device_cert_manager/src/dcm_attest.c",
    HUKS / "services/huks_standard/huks_engine/main/device_cert_manager/src/dcm_attest_utils.c",
    # common
    HUKS / "frameworks/huks_standard/main/common/src/hks_ability.c",
    HUKS / "frameworks/huks_standard/main/common/src/hks_base_check.c",
    HUKS / "frameworks/huks_standard/main/common/src/hks_check_paramset.c",
    HUKS / "frameworks/huks_standard/main/common/src/hks_common_check.c",
    HUKS / "frameworks/huks_standard/main/common/src/hks_crypto_adapter.c",
    HUKS / "frameworks/huks_standard/main/common/src/hks_param.c",
    HUKS / "frameworks/huks_standard/main/common/src/hks_tags_type_manager.c",
    # os_dependency
    HUKS / "frameworks/huks_standard/main/os_dependency/posix/hks_mem.c",
    HUKS / "frameworks/huks_standard/main/os_dependency/posix/hks_util.c",
    # crypto_engine openssl
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_ability.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_aes.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_bn.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_common.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_curve25519.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_dh.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_dsa.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_ecc.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_ed25519tox25519.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_engine.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_get_main_key.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_hash.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_hmac.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_kdf.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_rsa.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_sm2.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_sm3.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/src/hks_openssl_sm4.c",
    # RKC (pure-SW root key component) + storage deps
    HUKS / "frameworks/huks_standard/main/crypto_engine/rkc/src/hks_rkc.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/rkc/src/hks_rkc_rw.c",
    HUKS / "frameworks/huks_standard/main/crypto_engine/rkc/src/hks_rkc_v1.c",
    HUKS / "services/huks_standard/huks_service/main/core/src/hks_lock.c",
    HUKS / "services/huks_standard/huks_service/main/core/src/hks_storage.c",
    HUKS / "services/huks_standard/huks_service/main/core/src/hks_storage_file_lock.c",
    HUKS / "services/huks_standard/huks_service/main/core/src/hks_storage_manager.c",
    HUKS / "services/huks_standard/huks_service/main/core/src/hks_storage_utils.c",
    HUKS / "services/huks_standard/huks_service/main/os_dependency/posix/hks_rwlock.c",
    # utils
    HUKS / "utils/crypto_adapter/hks_client_service_adapter.c",
    HUKS / "utils/crypto_adapter/hks_client_service_adapter_common.c",
    HUKS / "utils/file_operator/hks_file_operator.c",
    HUKS / "utils/list/hks_double_list.c",
    HUKS / "utils/mutex/hks_mutex.c",
    ]

    INCLUDES = [
    STUB_INC,
    OPENSSL_INC,
    BCF / "include",
    BCF / "src",
    HUKS / "interfaces/inner_api/huks_standard/main/include",
    HUKS / "frameworks/huks_standard/main/common/include",
    HUKS / "frameworks/huks_standard/main/os_dependency/include",
    HUKS / "frameworks/huks_standard/main/os_dependency/ipc/include",
    HUKS / "frameworks/huks_standard/main/os_dependency/sysinfo/include",
    HUKS / "frameworks/huks_standard/main/crypto_engine/openssl/include",
    HUKS / "frameworks/huks_standard/main/crypto_engine/rkc/include",
    HUKS / "services/huks_standard/huks_engine/main/core/include",
    HUKS / "services/huks_standard/huks_engine/main/core_dependency/include",
    HUKS / "services/huks_standard/huks_engine/main/device_cert_manager/include",
    HUKS / "services/huks_standard/huks_service/main/core/include",
    HUKS / "services/huks_standard/huks_service/main/os_dependency/posix",
    HUKS / "services/huks_standard/huks_service/main/os_dependency/include",
    HUKS / "utils/crypto_adapter",
    HUKS / "utils/file_operator",
    HUKS / "utils/list",
    HUKS / "utils/mutex",
    ]

    CFLAGS = [
    "--target=aarch64-linux-ohos",
    "-fPIC",
    "-O2",
    "-std=gnu11",
    "-D__MUSL__",
    "-D__OHOS__",
    "-DL2_STANDARD",
    "-DHKS_KEY_VERSION=3",
    f'-DSHENG_HUKS_UDID="{HUKS_UDID}"',
    '-DHKS_CONFIG_KEY_STORE_PATH="/data/service/el1/public/huks_service"',
    '-DHKS_CONFIG_RKC_STORE_PATH="/data/data/huks_service"',
    "-DHKS_USE_RKC_IN_STANDARD",
    "-DHKS_ENABLE_CLEAN_FILE",
    "-DSUPPORT_STORAGE_BACKUP",
    "-DHKS_ENABLE_UPGRADE_KEY",
    "-DHKS_CHANGE_DERIVE_KEY_ALG_TO_HKDF",
    "-DHKS_ENABLE_UPGRADE_RKC_DERIVE_ALG",
    "-DOPENSSL_SUPPRESS_DEPRECATED",
    "-DSECUREC_HAVE_STDINT_H=1",
    "-Wno-unused-parameter",
    "-Wno-deprecated-declarations",
    "-Wno-implicit-function-declaration",
    "-Wno-int-conversion",
    "-Wno-incompatible-pointer-types",
    ] + [f"-I{inc}" for inc in INCLUDES]


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--work-dir", type=Path, required=True, help="Scratch directory for objects and stub headers")
    parser.add_argument("--sdk", type=Path, required=True, help="OHOS native SDK directory (contains llvm/bin)")
    parser.add_argument("--huks-src", type=Path, required=True, help="OpenHarmony security_huks checkout")
    parser.add_argument("--bcf-src", type=Path, required=True, help="OpenHarmony bounds_checking_function checkout")
    parser.add_argument("--crypto-dir", type=Path, required=True, help="Donor dir containing libcrypto_openssl.z.so")
    parser.add_argument("--openssl-include", type=Path, required=True, help="OpenSSL 3.x headers directory")
    parser.add_argument("--out", type=Path, required=True, help="Output path for libhuks_engine_core_standard.z.so")
    parser.add_argument("--udid", default=os.environ.get("SHENG_HUKS_UDID", "00000000000000000000000000000000"), help="Synthetic 32-char UDID (default placeholder)")
    args = parser.parse_args()
    configure(args)
    OUT_SO.parent.mkdir(parents=True, exist_ok=True)
    # Filter to existing files and report any missing
    missing = [str(s) for s in SOURCES if not s.is_file()]
    if missing:
        print("MISSING SOURCES:", missing)
        # Check alternative log file location
        for p in sorted((HUKS / "frameworks/huks_standard/main/os_dependency").rglob("*.c")):
            print("  os_dep:", p)
        raise SystemExit(1)

    OBJ_DIR.mkdir(parents=True, exist_ok=True)
    # Clean stale objects
    for o in OBJ_DIR.glob("*.o"):
        o.unlink()

    def compile_one(idx_src):
        idx, src = idx_src
        obj = OBJ_DIR / f"{idx:03d}_{src.stem}.o"
        cmd = [CLANG, *CFLAGS, "-c", str(src), "-o", str(obj)]
        r = subprocess.run(cmd, capture_output=True, text=True)
        return src, obj, r.returncode, r.stderr

    objs = []
    errors = []
    with concurrent.futures.ThreadPoolExecutor(max_workers=os.cpu_count() or 8) as ex:
        for src, obj, rc, err in ex.map(compile_one, enumerate(SOURCES)):
            if rc != 0:
                errors.append((src.name, err))
            else:
                objs.append(str(obj))

    if errors:
        print(f"COMPILE ERRORS ({len(errors)}/{len(SOURCES)}):")
        for name, err in errors[:15]:
            print(f"--- {name} ---")
            print(err[:1000])
        raise SystemExit(1)

    raw_so = OBJ_DIR / "libhuks_engine_core_standard.z.so"
    link_cmd = [
        CLANG,
        "--target=aarch64-linux-ohos",
        "-shared",
        "-fuse-ld=lld",
        f"-L{CRYPTO_DIR}",
        "-Wl,-soname,libhuks_engine_core_standard.z.so",
        "-Wl,--no-undefined",
        "-o",
        str(raw_so),
        *objs,
        "-l:libcrypto_openssl.z.so",
    ]
    r = subprocess.run(link_cmd, capture_output=True, text=True)
    if r.returncode != 0:
        print("LINK ERROR:")
        print(r.stderr[:4000])
        raise SystemExit(1)

    subprocess.run([STRIP, "-s", str(raw_so), "-o", str(OUT_SO)], check=True)
    print(f"BUILT {OUT_SO} ({OUT_SO.stat().st_size:,} B)")
    print("DT_NEEDED:")
    re = subprocess.check_output([READELF, "-d", str(OUT_SO)], text=True)
    for l in re.splitlines():
        if "NEEDED" in l or "SONAME" in l:
            print(" ", l.strip())
    syms = subprocess.check_output([NM, "-D", "--defined-only", str(OUT_SO)], text=True)
    hdi = [l.split()[-1] for l in syms.splitlines() if "HuksHdi" in l]
    print(f"HuksHdi exports ({len(hdi)}):", sorted(hdi))


if __name__ == "__main__":
    main()
