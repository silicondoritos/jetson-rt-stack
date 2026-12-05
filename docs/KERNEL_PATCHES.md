---
title: Kernel Patches
layout: default
description: "All patches applied to the L4T R36.4.3 kernel source: PCIe retries, MAX9296 deserializer, ZED X overlay, Metis in-tree promotion."
nav_order: 13
---

# Kernel Patches and Source Modifications

This page documents every modification this build makes to the stock L4T R36.4.3 kernel source. Read it when you need to know exactly what changes in NVIDIA's tree and why. [`scripts/01_extract_and_patch.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/01_extract_and_patch.sh) and the plugin `post_extract` / `post_defconfig` hooks it calls apply the source-tree patches (Phase 1); [`scripts/02_build_kernel.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/02_build_kernel.sh) applies the build-time steps that depend on a compiled tree, such as the ZED X overlay (Phase 2). Every operation is idempotent and safe to re-run on an existing workspace.

Related pages: [Kernel Options]({{ '/KERNEL_OPTIMIZATIONS' | relative_url }}) catalogues the defconfig knobs these patches enable, [RT Tuning]({{ '/RT_KERNEL_OPTIMIZATION' | relative_url }}) covers the runtime latency tuning loop, and [Fine-Tuning]({{ '/FINE_TUNING' | relative_url }}) covers the per-boot service knobs.

The vendor driver trees and the Voyager SDK are proprietary and not part of this repository: the Stereolabs ZED X tree is NDA-gated, while the Axelera Metis driver and Voyager SDK need only an Axelera customer-portal account (no NDA). See [Drivers]({{ '/DRIVERS' | relative_url }}) for acquisition steps. The plugin glue that injects them lives in [`plugins/axelera/plugin.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/plugins/axelera/plugin.sh) and [`plugins/zedx/plugin.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/plugins/zedx/plugin.sh).

All paths below are relative to `latest_jetson/Linux_for_Tegra/` (the build workspace, created by Phase 1 and gitignored); kernel paths are under `source/kernel/kernel-jammy-src/`.

---

## 1. PCIe Link-Training Patience Patch (critical)

**File**: `drivers/pci/controller/dwc/pcie-designware.h` (in the kernel tree)

```c
// Stock NVIDIA: 10 retries (~0.9 s), too short for a slow PCIe endpoint
#define LINK_WAIT_MAX_RETRIES  10

// This build: 200 retries (~18 s)
#define LINK_WAIT_MAX_RETRIES  200
```

The retry count governs how long the DesignWare PCIe core waits for an endpoint to train its link. The longer ceiling is for Axelera Metis cold-boot enumeration. Metis trains quickly on the bench, but the project's field report ([Full Tutorial]({{ '/COMMUNITY_POST' | relative_url }}) §1.6) saw it missing from `lspci` on cold boots off a flight battery at -10 °C even at Axelera's 50; 200 is the value verified on device (2026-06-10): the Metis enumerates at `1f9d:1100` on lanes 4-7 and `metis.ko` loads.

It is not a Wi-Fi fix. An earlier plugin comment credited 200 to the M.2 Key-E card's PCIe side powering up late; the evidence does not support that. On the reference board the Key-E slot (C1) has a board-side fault: the RTL8822CE never trained at 10, 50, 100, or 200 retries ([WiFi Evidence]({{ '/WIFI_EVIDENCE' | relative_url }}), experiment 1), and the current Intel AX210 fails the same way ([Troubleshooting F-14]({{ '/TROUBLESHOOTING' | relative_url }}#f-14-intel-ax210-wi-fi-bring-up-iwlwifi-m2-key-e--pcie-c1)).

A slot whose card trains early links up early; the longer ceiling only lengthens boot for a slot whose link never trains. That cost is real: each such controller burns retries x ~100 ms per wait window, about 40 s per boot for the dead Key-E slot on the reference board (see [Troubleshooting F-9]({{ '/TROUBLESHOOTING' | relative_url }}#f-9-rtl8822ce-wi-fi-pcie-link-never-trains-no-wlan0) for how to reclaim it).

The value is applied in two steps by `_axelera_pcie_patch` in [`plugins/axelera/plugin.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/plugins/axelera/plugin.sh) during Phase 1:

1. If `voyager-sdk/axl-jetson.patch` is present, it is applied first (it sets the macro to an intermediate value).
2. A `sed` then forces the macro to `CONFIG_PCIE_LINK_WAIT_MAX_RETRIES` (200 by default), regardless of whether the vendor patch ran.

The `sed` consumes all whitespace and the full value (`([[:space:]]+[0-9]+)+`) because L4T aligns the macro with multiple tabs. A narrower pattern matched only the first tab and left a stray second value on the line, which is a compile error. The substitution is idempotent: re-running collapses any prior result back to a single value.

{: .note }
One value, resolved by `scripts/lib/config.sh`: the `PCIE_LINK_WAIT_MAX_RETRIES` option of the repo-root `Kconfig` (as saved in `.config` by `make menuconfig` / `make defconfig`) wins; the [`versions.env`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/versions.env) pin `PCIE_LINK_WAIT_MAX_RETRIES=200` is the fallback when `.config` does not set it. Both default to 200, and `config.sh` prints a note when they differ. An older `.config` created when the Kconfig default was 100 still says 100: re-run `make defconfig` (or set it in `make menuconfig`).

> The resolved value (200 by default) is checked before flashing by [`scripts/pre_flash_audit.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/pre_flash_audit.sh) (`make audit`, and the `ignite`, `flash-one`, `flash-batch`, and release paths), which compares the header against `CONFIG_PCIE_LINK_WAIT_MAX_RETRIES` and fails on a mismatch.

---

## 2. ZED X MAX9296 Deserializer Fix (critical, frame integrity)

The ZED Link Mono adapter uses a **MAX9296** GMSL2 deserializer. The stock Stereolabs build selects the MAX96712, a different chip. The wrong driver produces silently corrupted frames with no error visible to userspace.

**R36.4.3 structure** (Kconfig-driven, no top-level `stereolabs/Makefile`). Two changes are required.

**1. Kernel defconfig** (`arch/arm64/configs/defconfig` in the kernel tree):

```
CONFIG_SL_DESER_MAX9296=m
# CONFIG_SL_DESER_MAX96712 is not set
```

Appended by `zedx_post_defconfig` in [`plugins/zedx/plugin.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/plugins/zedx/plugin.sh) when `CONFIG_CAMERA_ZEDX_MONO=y` (see Section 7).

**2. Compiler flag** (`source/stereolabs/drivers/Makefile`):

```makefile
# before
subdir-ccflags-y += -DCONFIG_SL_DESER_MAX96712
# after
subdir-ccflags-y += -DCONFIG_SL_DESER_MAX9296
```

Applied with `sed` in Phase 1 by `zedx_post_extract` in [`plugins/zedx/plugin.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/plugins/zedx/plugin.sh). The substitution direction follows the camera selection: `CONFIG_CAMERA_ZEDX_MONO` swaps MAX96712 to MAX9296; `CONFIG_CAMERA_ZEDX_DUO` does the reverse.

> **Note**: In L4T R35.x and earlier, the fix lived in a top-level `stereolabs/Makefile` (`export CONFIG_SL_DESER_MAX96712=m` changed to `MAX9296`). That file does not exist in R36.4.3; the selection moved to Kconfig. Older docs or scripts that reference `stereolabs/Makefile` do not apply to this build.

---

## 3. ZED X R36.4 Kernel Patches

**Source**: `zedx-driver/nvidia_kernel/kernel_patches/R36.4/0*.patch` (the branch directory is derived from `L4T_VERSION`; override with `ZEDX_PATCH_BRANCH`).

Applied with `patch -p2 -N` (the `-N` skips already-applied patches). The `zedbox` variants are excluded; this build targets **ZED Link Mono** only. The patches integrate the ZED X driver sources and Makefiles into the NVIDIA kernel out-of-tree (OOT) build layout.

The `*compilation_makefile*` patch creates `source/stereolabs/Makefile` and `Makefile-dkms` from `/dev/null`, which `patch -p2` cannot map onto our `source/stereolabs/` copy. Phase 1 materializes those two files directly at the correct path with an `awk` extraction. See [`plugins/zedx/plugin.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/plugins/zedx/plugin.sh).

---

## 4. ZED X Driver Injection

**Source directory** to **destination in the kernel tree**:

| Source | Destination |
|--------|-------------|
| `zedx-driver/src/kernel/stereolabs/` | `source/stereolabs/` |
| `zedx-driver/src/hardware/stereolabs/` | `source/hardware/stereolabs/` |
| `zedx-driver/src/hardware/stereolabs/overlay/*.dts` | `source/hardware/nvidia/t23x/nv-public/` |
| `zedx-driver/src/hardware/stereolabs/overlay/*.dtsi` | `source/hardware/nvidia/t23x/nv-public/` |
| `zedx-driver/src/hardware/stereolabs/Utils/` | `source/hardware/nvidia/t23x/nv-public/Utils/` |

The overlay DTS files are relocated into `nv-public/` directly to avoid recursion limits in NVIDIA's OOT DTS build system. The overlays `#include "Utils/camera-clks.dtsi"` and `"Utils/<sensor>-sl-modes.dtsi"` relative to their own location, so the `Utils/` tree must sit beside them in `nv-public/`. A missing `Utils/` makes the overlay build fail with a bare "No such file" deep inside the preprocessor.

---

## 5. nv-public Makefile dtbo-y Correction

**File**: `source/hardware/nvidia/t23x/nv-public/Makefile`

The ZED X R36.4 patches register overlay targets as `dtbo-y += $(makefile-path)/...`. The `nv-public/Makefile` also runs an `addprefix $(makefile-path)/` block unconditionally, producing a double-prefix path (`t23x/nv-public/t23x/nv-public/...`) that the build system cannot resolve, so the DTBO silently builds nothing.

Phase 1 applies a `sed` correction after patching:

```bash
# Strip the pre-set $(makefile-path)/ from dtbo-y entries so the
# addprefix block adds it exactly once.
sed -i 's|dtbo-y += \$(makefile-path)/\(.*-sl-overlay\.dtbo\)|dtbo-y += \1|g' \
    Linux_for_Tegra/source/hardware/nvidia/t23x/nv-public/Makefile
```

> **Note**: Even with the corrected path, the NVIDIA `kernel-devicetree` build system never compiles `dtbo-y` targets. Section 8 explains the direct `dtc` workaround.

---

## 6. Axelera Metis Driver: In-Tree Promotion

**Source**: `axelera-driver/` synced into `source/axelera/axelera-driver/`.

The vendor source is rsynced into `source/axelera/axelera-driver/` and then promoted to in-tree by writing a Kconfig and Kbuild stub under `drivers/misc/axelera/` in the kernel tree (skipped if `CONFIG_AXELERA_PROMOTE_INTREE=n`):

```
drivers/misc/axelera/
├── Kconfig                   defines CONFIG_AXELERA_METIS
├── Makefile                  obj-$(CONFIG_AXELERA_METIS) += metis-wrapper/
├── metis-src                 symlink to source/axelera/axelera-driver/
└── metis-wrapper/
    └── Makefile              sub-make: $(MAKE) -C $(srctree) M=$(VENDOR_DIR) modules
```

The wrapper sub-makes into the vendor Makefile under our `CROSS_COMPILE`, `ARCH`, and `LOCALVERSION`, so the resulting `metis.ko` shares an identical vermagic with the kernel: no DKMS, no toolchain drift. See [Vermagic Strategy]({{ '/VERMAGIC_STRATEGY' | relative_url }}) and the build path note in Section 6b.

`drivers/misc/Kconfig` and `drivers/misc/Makefile` are wired by Phase 1 with `sed` and `tee`:

```
# drivers/misc/Kconfig (insert before the final endmenu)
source "drivers/misc/axelera/Kconfig"

# drivers/misc/Makefile (append)
obj-$(CONFIG_AXELERA_METIS) += axelera/
```

Defconfig flag: `CONFIG_AXELERA_METIS=m`, appended by `axelera_post_defconfig` (Section 7). The udev rules (`72-axelera.rules`) are staged into `rootfs/etc/udev/rules.d/` during Phase 1, and again at bake (Phase 3) by `axelera_pre_bake`.

---

## 6b. ZED X Driver: In-Tree Promotion

Same strategy as Metis. Phase 1 generates:

```
drivers/media/i2c/zedx/
├── Kconfig                   VIDEO_ZEDX, VIDEO_ZEDX_AR0234, VIDEO_ZEDX_IMX678,
│                             SL_DESER_MAX9296, SL_DESER_MAX96712 (default n),
│                             SL_IMU_BMI088
├── Makefile                  obj-$(CONFIG_VIDEO_ZEDX) += zedx-wrapper/
├── zedx-src                  symlink to source/stereolabs/
└── zedx-wrapper/
    └── Makefile              sub-make: $(MAKE) -C $(srctree) M=$(VENDOR_DIR) modules
```

Wired into `drivers/media/i2c/Kconfig` and `drivers/media/i2c/Makefile`. Defconfig flags: `CONFIG_VIDEO_ZEDX=m`, `CONFIG_VIDEO_ZEDX_AR0234=m`, `CONFIG_VIDEO_ZEDX_IMX678=m`, `CONFIG_SL_IMU_BMI088=m` (the BMI088 IMU and SPSC modules ZED SDK 5.x needs to open the camera). The MAX9296 / MAX96712 selection is Kconfig-controlled, with MAX96712 default-off.

`sl_zedx.ko` and the deserializer module inherit the kernel's vermagic. The out-of-tree path under `source/stereolabs/` is preserved as the canonical source via the `zedx-src` symlink, so vendor patches still apply where the upstream Stereolabs build expects them.

> **Build path note**: the in-tree `metis-wrapper/` and `zedx-wrapper/` use a custom `modules:` target that Kbuild's `obj-m` subdir descent never invokes. Both vendor modules are therefore built as external (`M=`) modules against the just-built kernel in Phase 2, which still guarantees the kernel's exact vermagic. The in-tree shim exists so the Kconfig symbols and source layout are part of the tree.

---

## 7. AV Kernel Config Injection

**File**: `arch/arm64/configs/defconfig` (in the kernel tree)

`01_extract_and_patch.sh` appends the `# AV KERNEL` blocks once; it skips the append if the file already contains `CONFIG_PREEMPT_RT=y` or an `# AV KERNEL` marker. The plugin `post_defconfig` hooks then append the vendor blocks, each guarded by its own symbol check. Key additions:

| Config | Value | Set by | Reason |
|--------|-------|--------|--------|
| `CONFIG_SL_DESER_MAX9296` | m | zedx plugin | ZED Link Mono MAX9296 deserializer (see Section 2) |
| `CONFIG_SL_DESER_MAX96712` | not set | zedx plugin | Wrong deserializer; corrupts frames silently |
| `CONFIG_VIDEO_ZEDX`, `_AR0234`, `_IMX678`, `CONFIG_SL_IMU_BMI088` | m | zedx plugin | ZED X driver, sensors, IMU/SPSC (Section 6b) |
| `CONFIG_DMABUF_HEAPS` | y | zedx plugin | Zero-copy DMA framework (`CONFIG_DMABUF_ZEROCOPY=y`) |
| `CONFIG_DMABUF_HEAPS_CMA` | y | zedx plugin | CMA heap for the camera-to-NPU path |
| `CONFIG_AXELERA_METIS` | m | axelera plugin | Metis in-tree driver (Section 6) |
| `CONFIG_PREEMPT_RT` | y | `generic_rt_build.sh` | Real-time preemption (runs after the injection; the AV block deliberately does not set it) |
| `CONFIG_NO_HZ_FULL` | y | AV block | Tickless on cores 1-5 |
| `CONFIG_HZ_1000` | y | AV block | 1 ms timer resolution |
| `CONFIG_CPU_ISOLATION` | y | AV block | Kernel enforcement of isolcpus |
| `CONFIG_RCU_NOCB_CPU` | y | AV block | RCU callbacks off isolated cores |
| `CONFIG_IRQ_FORCED_THREADING` | y | AV block | All IRQ handlers threaded |
| `CONFIG_CMA_SIZE_MBYTES` | 2048 | AV block | Defconfig fallback raised from the stock 32. On the flashed device the device tree `linux,cma` node governs instead and reserves a 256 MB pool (CmaTotal 262144 kB, verified on device 2026-06-10 with the GPU healthy and no `cma=` boot argument) |
| `CONFIG_HUGETLB_PAGE` | y | AV block | HugePages for AI and vision buffers |
| `CONFIG_PCIEASPM` | y | AV block | Stock parity; ASPM is disabled at runtime by the `pcie_aspm=off` boot arg instead |
| `CONFIG_PCIEAER` | y | AV block | PCIe Advanced Error Reporting |
| `CONFIG_IWLWIFI`, `CONFIG_IWLMVM` | m | AV block | Intel AX210 Wi-Fi (the deployed M.2 Key-E card), see [Kernel Options]({{ '/KERNEL_OPTIMIZATIONS' | relative_url }}) section 11 |
| `CONFIG_RTW88_8822CE` | m | AV block | Realtek RTL8822CE Wi-Fi driver (earlier Key-E card); kept out of boot autoload by default |
| `CONFIG_RTC_HCTOSYS_DEVICE` | `"rtc1"` | AV block | Keeps the late PMIC RTC from resetting the clock to 1970, which left the Metis dead (`axl IRQ MSI timeout`); see [Troubleshooting H-13]({{ '/TROUBLESHOOTING' | relative_url }}#h-13-metis-enumerates-in-lspci-but-axl-irq-msi-timeout-floods-dmesg) |
| `CONFIG_EDAC_TEGRA` | y | AV block | ECC memory monitoring |
| `CONFIG_PSTORE_RAM` | y | AV block | Black-box crash logging |
| `CONFIG_SECURITY_APPARMOR` | y | AV block | Default LSM; snapd requires it |
| `CONFIG_KASAN` | not set | AV block | Strip debug overhead and jitter |
| `CONFIG_DYNAMIC_FTRACE` | not set | AV block | Strip debug overhead and jitter |

The NVMe root chain (`CONFIG_BLK_DEV_NVME`, `CONFIG_NVME_CORE`, `CONFIG_PCIE_TEGRA194`, `CONFIG_PCIE_TEGRA194_HOST`, `CONFIG_PHY_TEGRA194_P2U`) is built in (`=y`), not as modules. The rootfs lives on NVMe over PCIe, so building these in takes the initrd module-load step out of the root-mount path entirely, and with it the vermagic-matching fragility for boot-critical modules. See [Troubleshooting F-6]({{ '/TROUBLESHOOTING' | relative_url }}#f-6-custom-rt-kernel-hangs-in-early-boot-but-the-stock-kernel-boots-fine).

PREEMPT_RT is then formally enabled with NVIDIA's `generic_rt_build.sh "enable"`, followed by `scripts/config --disable EMBEDDED` for stock parity.

> **Full catalogue**: see [Kernel Options]({{ '/KERNEL_OPTIMIZATIONS' | relative_url }}). The flags are organized there into nineteen domains (RT core, ZED X deserializer, DMABUF, Armv8.5, aerospace hardening, RT depth, memory and cache, cgroups v2, networking, I/O, Wi-Fi and module discipline, hardening, in-tree drivers, PCIe and AER, debug strip, filesystems, platform resilience and LSMs, RTC hctosys, stock-parity pins).

### Non-defconfig source edits in Phase 1

`01_extract_and_patch.sh` also makes two small edits outside the kernel config:

- **NVMe `root=` in `p3767.conf.common`**: appends `root=/dev/nvme0n1p1` (from `TARGET_STORAGE_DEV`) to `CMDLINE_ADD`, so the recovery `boot.img` path does not inherit the eMMC default and hang in `rootwait`. See [Troubleshooting F-4]({{ '/TROUBLESHOOTING' | relative_url }}#f-4-frozen-right-after-the-nvidia-logo-kernel-waits-forever-for-root).
- **C1 slot power in `tegra234-p3768-0000.dtsi`**: adds `vpcie3v3-supply = <&vdd_3v3_pcie>` to the M.2 Key-E (C1, `pcie@14100000`) node, which stock leaves without a 3.3 V supply. On the reference board the slot's link still never trains, a board-side fault (see [Troubleshooting F-14]({{ '/TROUBLESHOOTING' | relative_url }}#f-14-intel-ax210-wi-fi-bring-up-iwlwifi-m2-key-e--pcie-c1)).

---

## 8. ZED X Overlay DTBO: Direct dtc Compilation (Phase 2)

The NVIDIA `kernel-devicetree` build system cannot produce this overlay, for three compounding reasons:

1. `kernel-devicetree/scripts/Makefile.lib` adds `dtb-y` to `always-y` but never adds `dtbo-y`. Overlay targets in `dtbo-y` are registered but never built.
2. The ZED X overlay DTS uses `#ifdef BUILDOVERLAY` to conditionally emit `/dts-v1/; /plugin/;`. Without `-DBUILDOVERLAY`, the output is a malformed empty blob.
3. DTC 1.5.x (the Ubuntu 20.04 host `dtc`) reports `duplicate_label` errors on overlay DTS files. These are false positives: the same label appears in both the fragment overlay body and a base-tree cross-reference, which is valid in overlay context. The kernel-built `dtc` handles this without error; the host `dtc` requires `-f` to force output.

**Solution** in [`scripts/02_build_kernel.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/02_build_kernel.sh): after `make dtbs`, the build compiles the DTBO directly with the kernel's own `dtc` (`scripts/dtc/dtc` in the kernel tree). The DTBO name comes from `CONFIG_ZEDX_DTBO_NAME`.

```bash
cpp -E -DBUILDOVERLAY -DLINUX_VERSION=600 -DTEGRA_HOST1X_DT_VERSION=2 \
    -x assembler-with-cpp -nostdinc \
    -I<hw-nvidia>/t23x/nv-public \
    -I<hw-nvidia>/t23x/nv-public/include/kernel \
    -I<hw-nvidia>/t23x/nv-public/include/nvidia-oot \
    -I<hw-nvidia>/t23x/nv-public/include/platforms \
    -I<hw-nvidia>/tegra/nv-public \
    -I<kernel-src>/include \
    -o /tmp/zedlink-mono.dts.tmp \
    <hw-nvidia>/t23x/nv-public/tegra234-p3768-camera-zedlink-mono-sl-overlay.dts

$DTC_BIN -@ -f -I dts -O dtb \
    -o Linux_for_Tegra/kernel/dtb/tegra234-p3768-camera-zedlink-mono-sl-overlay.dtbo \
    /tmp/zedlink-mono.dts.tmp
```

`-@` enables the `__symbols__` node required for overlay label resolution at boot. `-f` suppresses the `duplicate_label` false positives.

---

## 9. Vermagic Discipline (module loadability gate)

A kernel patched this heavily ships a vermagic string that is incompatible with **any** stock NVIDIA, Stereolabs, or Axelera pre-built module. The pipeline enforces vermagic alignment at three checkpoints:

1. **End of Phase 2**: `02_build_kernel.sh` captures the vermagic of a freshly built `.ko` into `latest_jetson/Linux_for_Tegra/EXPECTED_VERMAGIC`, then runs [`scripts/verify_vermagic.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/verify_vermagic.sh) `--build-tree`, which walks every `.ko` produced by the build (kernel plus ZED X plus Metis) and aborts Phase 2 on any drift.
2. **[`scripts/pre_flash_audit.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/pre_flash_audit.sh)**: re-runs the gate (`verify_vermagic.sh --rootfs`) against `$ROOTFS/lib/modules/` and exits non-zero on any mismatch, which stops the audited flash paths.
3. **Live target ([`scripts/verify_tuning.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/verify_tuning.sh))**: checks that `sl_zedx`, `metis`, and `max9296` are loaded, and walks every `.ko` under `/lib/modules/$(uname -r)` to catch partial drift.

A vermagic-aligned `linux-headers-5.15.x-tegra_*.deb` is also produced by Phase 2 (`make bindeb-pkg`), staged at `Linux_for_Tegra/staging/kernel-headers/`, baked into `/opt/kernel-headers/` in Phase 3, and `dpkg -i`'d at first boot. This is the only way ZED SDK and Voyager DKMS-based installers can build against this kernel.

See [Vermagic Strategy]({{ '/VERMAGIC_STRATEGY' | relative_url }}) for the full strategy.

---

## Verification

After Phase 2 completes, confirm every patch is active before flashing.

```bash
# PCIe patience (matches CONFIG_PCIE_LINK_WAIT_MAX_RETRIES; default 200)
grep LINK_WAIT_MAX_RETRIES \
  latest_jetson/Linux_for_Tegra/source/kernel/kernel-jammy-src/drivers/pci/controller/dwc/pcie-designware.h
# expect: 200

# Correct deserializer (defconfig is the home for this in R36.4.3)
grep "CONFIG_SL_DESER_MAX9296" \
  latest_jetson/Linux_for_Tegra/source/kernel/kernel-jammy-src/arch/arm64/configs/defconfig
# expect: CONFIG_SL_DESER_MAX9296=m

# CMA reservation (defconfig fallback; the flashed DT linux,cma node
# governs at runtime and reserves 256 MB on this device)
grep CMA_SIZE_MBYTES \
  latest_jetson/Linux_for_Tegra/source/kernel/kernel-jammy-src/arch/arm64/configs/defconfig
# expect: CONFIG_CMA_SIZE_MBYTES=2048

# RTC hctosys pointed at the early Tegra RTC
grep RTC_HCTOSYS_DEVICE \
  latest_jetson/Linux_for_Tegra/source/kernel/kernel-jammy-src/arch/arm64/configs/defconfig
# expect: CONFIG_RTC_HCTOSYS_DEVICE="rtc1"

# In-tree integrations
grep -E "CONFIG_(AXELERA_METIS|VIDEO_ZEDX)" \
  latest_jetson/Linux_for_Tegra/source/kernel/kernel-jammy-src/arch/arm64/configs/defconfig
# expect: CONFIG_AXELERA_METIS=m, CONFIG_VIDEO_ZEDX=m, ...

# Vermagic captured
cat latest_jetson/Linux_for_Tegra/EXPECTED_VERMAGIC
# expect: 5.15.x-tegra SMP preempt_rt mod_unload aarch64

# Headers .deb produced
ls -lh latest_jetson/Linux_for_Tegra/staging/kernel-headers/linux-headers-*.deb

# ZED X DTBO present
ls -lh latest_jetson/Linux_for_Tegra/kernel/dtb/tegra234-p3768-camera-zedlink-mono-sl-overlay.dtbo
# expect: ~79K (a 0-byte or missing file means the DTBO did not compile)

# Vermagic gate (build tree)
./scripts/verify_vermagic.sh --build-tree

# Full pre-flash audit
./scripts/pre_flash_audit.sh
# expect: all-green banner, exit 0
```
