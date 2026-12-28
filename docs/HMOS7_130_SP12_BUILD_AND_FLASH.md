# HarmonyOS 7 (`GEM-W00 7.0.0.130(SP12)`) Build & 5-OS ESP Flash Guide

本文档说明如何在**已自行持有设备原厂固件及供体系统镜像**的前提下，从本仓库源码完整构建、打包并刷入小米平板 6S Pro (`sheng`, SM8550) 的 HarmonyOS 7 兼容层（含 144Hz 直显、Turnip/Zink 着色器缓存与微信兼容修复、VPU30 硬解 OMX 组件、纯软件 HUKS 1.2 / DCM / TEE 快速否定、ADSP SSC 传感器 + Motion HDI v1.1 自动旋转、控制中心音频时序与设置/微信大核绑核）。

> **声明 / Notice**：本仓库不包含任何系统包、OTA 链接、闭源固件、供体动态库、预编译二进制产物或真实设备标识（序列号/UDID）。所有外部输入须由构建者自行合法准备。

---

## 1. 外部输入准备（需自行提供）

- **主机工具**：Python 3.10+（需安装 `pyelftools`）、`erofs-utils` (`dump.erofs`)、`lz4`、`meson`/`ninja`、AArch64 Linux GCC (`aarch64-linux-gnu-gcc`)、`llvm-strip`、OpenSSL 3.x 头文件。
- **HarmonyOS Native SDK**：如 `6.0.0.47`（包含 `llvm/bin/clang`, `llvm/bin/clang++`, `llvm/bin/llvm-strip`, `sysroot`）。
- **上游源码**：
  - Mesa (`ea74a6339917390657db153cb9792f9ccac9f5ae`) —— 分别准备两份干净源码树用于 Turnip 与 Gallium/Zink。
  - OpenHarmony `security_huks`（`5.0.0`）与 `bounds_checking_function` —— 用于纯软件 RKC `libhuks_engine_core_standard.z.so`。
  - [external/upstream-sources.json](../external/upstream-sources.json) 中列出的 `drivers_hdf_core`、`commonlibrary_c_utils`、`communication_ipc`、`hiviewdfx_hilog` 等接口头。
- **原厂与供体镜像（严禁分发）**：
  - 小米平板 6S Pro (`sheng`) 匹配的 `vendor_dlkm.img`、基础 `vendor_boot.img`、`boot_hmos.img`、`init_boot_hmos.img`、`bootconfig`、GKI 5.15.178 内核源码/配置，以及原厂传感器/充电/VPU30 固件资源。
  - 已解包的供体镜像目录：`GEM-W00 7.0.0.111(SP12)` 与 `GEM-W00 7.0.0.130(SP12)` 的 `base/{system,sys_prod,chip_prod,vendor,preload,cust,version,anco_hmos}.img` 及 `extraction-report.json`。

---

## 2. 从源码构建各组件

### 2.1 核心兼容库、触控、VPU30 硬解与纯软件安全组件

```sh
python3 tools/build_current.py --list
python3 tools/build_current.py \
  bootstrap init-entry \
  composer allocator display-wake display-mode \
  touch touch-launcher input-dispatch \
  audio-vdi audio-loader audio-manager audio-hdi audio-launcher audio-check \
  pal-server pal-lifecycle pd-mapper batterysecret-process \
  codec-omx tee-unavailable dcm-sw huks-hdi-sw \
  native_render_launcher native_brightness_launcher native_bundle_cli \
  --default-display-route 2 \
  --out "$BUILD_ROOT/pr12_build"
```

- `touch` 会自动先编译 [NvtTouchCore.c](../compat/touch/NvtTouchCore.c) 并链接到 `sheng_thp_bridge`。
- `codec-omx` 基于 [compat/codec/](../compat/codec/opd2404_omx_core.cpp) 构建 `libOMX_Core.z.so`（对接 VPU30 `/dev/video32`/`video33`）。
- `tee-unavailable`、`dcm-sw`、`huks-hdi-sw` 位于 [compat/security/](../compat/security/huks_hdi_service_sw.c)。

### 2.2 纯软件 HUKS 核心 (`libhuks_engine_core_standard.z.so`)

```sh
python3 tools/build_huks_core.py \
  --work-dir "$BUILD_ROOT/work" \
  --sdk "$SHENG_SDK" \
  --huks-src "$HUKS_SRC" \
  --bcf-src "$BCF_SRC" \
  --crypto-dir "$BUILD_ROOT/donor_inputs/system/lib64/chipset-sdk-sp" \
  --openssl-include "$OPENSSL_INC" \
  --udid "<32-char-synthetic-hex>" \
  --out "$BUILD_ROOT/pr12_build/libhuks_engine_core_standard.z.so"
```

如不传 `--udid`，默认使用全零占位符（也可通过环境变量 `SHENG_HUKS_UDID` 指定，源码定义在 [huks_core_stubs.c](../compat/security/huks_core_stubs.c)）。

### 2.3 传感器与自动旋转 Motion HDI v1.1

```sh
python3 tools/build_sensors.py \
  --sdk "$SHENG_SDK" \
  --generated "$SENSOR_GENERATED_INC" \
  --hdf "$HDF_INNER_API" \
  --public-headers "$OHOS_PUBLIC_INC" \
  --ipc-headers "$IPC_INC" \
  --registry-headers "$REG_INC" \
  --donor-libs "$DONOR_LIBS" \
  --system-libs "$SYSTEM_LIBS" \
  --begetutil "$LIBBEGETUTIL" \
  --output "$BUILD_ROOT/pr12_build/sensors"
```

该命令会同时生成 `libssc_backend.a`、`libsensor_interface_service_3.1.z.so`、`sensor_hdi_publisher`、**`motion_hdi_publisher`**（源自 [motion_hdi_publisher.cpp](../compat/sensors/motion_hdi_publisher.cpp)，调用原厂 `libmotion_stub_1.1.z.so` + `HDI::ObjectCollector` 避免 `IPCObjectStub` 虚表 ABI 差异）及 `native_sensorspd_launcher`。

### 2.4 Mesa Turnip 与 Gallium/Zink 补丁

```sh
python3 compat/graphics/apply_mesa.py --source "$MESA_TURNIP_SRC" --profile turnip
python3 compat/graphics/apply_mesa.py --source "$MESA_ZINK_SRC" --profile gallium-egl
```

两份补丁 [mesa-turnip.patch](../compat/graphics/mesa-turnip.patch) 与 [mesa-gallium-egl.patch](../compat/graphics/mesa-gallium-egl.patch) 均基于 Mesa `ea74a6339917390657db153cb9792f9ccac9f5ae` 生成并通过 `git apply --check`。请按各自 Meson 配置编译出 `libvulkan_freedreno.so`（Turnip）和 Zink EGL 运行时，分别打包为 `libvulkan_freedreno.so.gz` 与 `zink-runtime-v126.tar.gz` 放入 `$BUILD_ROOT/pr12_build/`。

### 2.5 内核兼容模块 (`hmos-ipc.ko`)

在匹配的 `sheng` GKI 5.15.178 内核源码树中应用 [compat/ipc/Makefile](../compat/ipc/Makefile) 编译 `hmos-ipc.ko`（包含 `hmos_compat_devs.c` 提供的 `/dev/dec`、`/dev/code_sign`、`/dev/xpm`、`/dev/dma_reclaim` 及 `access_tokenid` 更新），输出至 `$BUILD_ROOT/out/hmos-ipc.ko`。

---

## 3. 提取供体依赖并应用受保护补丁配方

```sh
python3 tools/prepare_130_patches.py \
  --d111 "$D111_EXTRACTED/base" \
  --d130 "$D130_EXTRACTED/base" \
  --out "$BUILD_ROOT"
```

验证完成的 17 份 `GEM-W00 7.0.0.130(SP12)` ELF 补丁配方已收录在 [patches/donor/gem-w00-130-sp12/](../patches/donor/gem-w00-130-sp12/)，每份配方均带全文件输入/输出 SHA-256 与逐段 `before`/`after` 校验。

---

## 4. 构建 `super`、`vendor_boot` 与 5-OS ESP 启动包

### 4.1 构建 11 GiB 原始 `super` 镜像

```sh
python3 tools/build_raw_super_lp.py \
  --d130 "$D130_EXTRACTED/base" \
  --vendor-dlkm "$VENDOR_DLKM_IMG" \
  --work "$BUILD_ROOT/work" \
  --out "$BUILD_ROOT/out"
```

脚本会生成 `$BUILD_ROOT/out/super_hmos_130.img` 并用 [android_sparse.py](../tools/android_sparse.py) 执行完整回读哈希校验。

### 4.2 装配 `vendor_boot_hmos_130_5os.img`

```sh
python3 tools/integrate_130_5os_ramdisk.py \
  --d111 "$D111_EXTRACTED" \
  --d130 "$D130_EXTRACTED" \
  --build-root "$BUILD_ROOT" \
  --base-vendor-boot "$BASE_VENDOR_BOOT" \
  --serial "<16-char-synthetic-serial>" \
  --udid "<64-hex-synthetic-udid>"
```

- `--serial`（或环境变量 `SHENG_HMOS_SERIAL`）与 `--udid`（或环境变量 `SHENG_HMOS_UDID`）默认均为全零占位符；建议自行生成非冲突的合成标识，**勿使用真实设备序列号**。
- 该脚本已内置：
  - `remoteproc0/recovery=enabled`、`frpc-adsprpc.ko` 预加载及 ADSP 就绪后立即拉起 `sensor_pd`；
  - 在 `init-platform-v116.cfg` 中于 `start msdp` 之前启动 `motion_hdi_publisher`，并只读挂载含 `SA 2901` + `SA 2902` 的 `msdp.json`；
  - `PAL_SERVER_RETRY` 等待上限 `12s`，并在 `sheng.debug.start.screen true` 之前等待 `SA 3009` 就绪（上限 `45s`）；
  - `hgm_policy_config.xml` 将 `com.huawei.hmos.settings` 与 `com.tencent.wechat` 固定为 `strategy="14"`（144Hz），并在启动后将其绑核至 `f8`（中/大核）；
  - `codec_host`（VPU30）、纯软件 HUKS 1.2 + DCM + `tee_unavailable` 与可选 TCP `hdcd`（USB 模式保持禁用以保留调试串口）。

### 4.3 打包 ESP `\EFI\HarmonyOS\` 产物

```sh
python3 tools/pack_hmos_esp.py \
  --boot "$BUILD_ROOT/out/boot_hmos.img" \
  --vendor-boot "$BUILD_ROOT/out/vendor_boot_hmos_130_5os.img" \
  --init-boot "$BUILD_ROOT/out/init_boot_hmos.img" \
  --bootconfig "$LIVE_BOOTCONFIG" \
  --out-dir "$BUILD_ROOT/out/esp_harmonyos"
```

如需同时生成 `hmos.dtb`，传入 `--fdt <stock-abl.dtb>`；若仅更新 ramdisk，省略 `--fdt` 并只替换 ESP 中的 `initrd.img`，保持已有 `Image` 与 `hmos.dtb` 不变。

---

## 5. 刷入与 5 系统 UEFI 直启说明

1. **备份**：刷写前请先备份原机 `boot`、`vendor_boot`、`init_boot` 及 ESP 中的 `sharky-boot.cfg`、`Image`、`hmos.dtb`、`initrd.img`。
2. **分区隔离**：5 系统模式下仅使用独立 `hmos_super`、`hmos_data` 分区及 Slot A UEFI 直启；**不要改动 Slot B（如 Debian 14）及无关分区**。
3. **部署 ESP 文件**：将 `Image`、`initrd.img`、`hmos.dtb` 复制到 ESP 的 `\EFI\HarmonyOS\` 目录并核对 `SHA256SUMS`。
4. **一次性启动验证**：在 ESP 根目录的 `sharky-boot.cfg` 末尾临时追加 `once = harmonyos` 重启验证，确认稳定后再按需调整默认启动项。
5. **只更新 ramdisk 时的快速流程**：仅替换 `\EFI\HarmonyOS\initrd.img` 并校验 SHA-256，无需重刷 `Image`、`hmos.dtb` 或 `super`。

---

## 6. 当前状态与已知限制

- **已真机冷启动验证通过**：144Hz 直显、桌面与设置/微信流畅度、微信渲染与消息同步、自动旋转（四向）、控制中心音量条与实体音量键、Wi-Fi、VPU30 组件注册、传感器（`SA 3601`）与 Motion 服务（`SA 2901` / `SA 2902`）、纯软件 HUKS 1.2（`SA 3510`）。
- **尚未移植 / 已知待完善**：`dsoftbus`（`SA 4700`）未移植，因此 `device_manager`（`SA 4802`）保持未就绪；依赖硬件级 TEE/麒麟安全根的功能不在支持范围内。
