---
title: Kernel Options
layout: default
description: "Every CONFIG_* kernel flag this build sets beyond the NVIDIA stock defconfig, and the rationale behind each choice: PREEMPT_RT, DMABUF, CMA, Wi-Fi, RTC, PCIe, and hardening."
nav_order: 14
---

# Kernel Optimizations

This document records every `CONFIG_*` flag this build sets beyond the NVIDIA stock
defconfig, grouped by domain, with the rationale and the cost/benefit on this hardware
(Jetson Orin NX 16GB, p3767-0000 module on a p3768 carrier, L4T R36.4.3 / JetPack 6.2).

Who sets what, in Phase 1 (`make extract`):

1. [`scripts/01_extract_and_patch.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/01_extract_and_patch.sh)
   appends the core `# AV KERNEL` blocks to `arch/arm64/configs/defconfig`.
2. The plugin `post_defconfig` hooks then append the vendor flags:
   [`plugins/zedx/plugin.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/plugins/zedx/plugin.sh)
   adds the ZED X driver, deserializer, IMU, and DMABUF symbols;
   [`plugins/axelera/plugin.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/plugins/axelera/plugin.sh)
   adds `CONFIG_AXELERA_METIS`.
3. NVIDIA's `generic_rt_build.sh "enable"` turns on `CONFIG_PREEMPT_RT` (it owns that
   symbol; the AV block deliberately does not set it), and a follow-up `scripts/config
   --disable EMBEDDED` restores stock parity (see domain 19).

Several blocks are conditional on the build configuration (`make menuconfig`, defaults in
the repo-root `defconfig`): the CPU-isolation flags need `CONFIG_LOW_JITTER=y` with the
PREEMPT_RT kernel, the ZED X and DMABUF flags are skipped with `CONFIG_CAMERA_NONE=y`, and
the deserializer choice follows `CONFIG_CAMERA_ZEDX_MONO` / `CONFIG_CAMERA_ZEDX_DUO`. The
blocks below show the default full-stack profile.

The configuration is split into nineteen domains. Each domain below states its purpose and
the specific reasoning for the flags it sets.

Related pages: [Kernel Patches]({{ '/KERNEL_PATCHES' | relative_url }}) documents the
source-tree patches these flags ride on, [RT Tuning]({{ '/RT_KERNEL_OPTIMIZATION' | relative_url }})
covers the runtime latency tuning loop, and [Fine-Tuning]({{ '/FINE_TUNING' | relative_url }})
covers the per-boot service knobs.

## 1. Real-Time Core (foundational)

```
CONFIG_PREEMPT_RT=y                  # set by generic_rt_build.sh, not the AV block
CONFIG_NO_HZ_FULL=y                  # \
CONFIG_CPU_ISOLATION=y               #  | CONFIG_LOW_JITTER=y + PREEMPT_RT only
CONFIG_RCU_NOCB_CPU=y                #  |
CONFIG_IRQ_FORCED_THREADING=y        # /
CONFIG_HZ_1000=y
# CONFIG_HZ_250 is not set
CONFIG_CPU_FREQ_DEFAULT_GOV_PERFORMANCE=y
# CONFIG_CPU_FREQ_DEFAULT_GOV_SCHEDUTIL is not set
```

- **PREEMPT_RT**: makes spinlocks sleepable and threads IRQ handlers. This is the
  foundation for low-jitter scheduling on the isolated cores 1-5. With the non-RT
  `CONFIG_KERNEL_PREEMPT_DYNAMIC` choice the block injects `CONFIG_PREEMPT_DYNAMIC=y`
  instead (in place of the RT-depth pin below; kept only if the arm64 5.15 tree
  provides `HAVE_PREEMPT_DYNAMIC`, so check the built `.config`).
- **NO_HZ_FULL**: tickless operation on isolated cores; the scheduler timer interrupt does
  not fire on cores 1-5 while a single runnable task occupies the core.
- **HZ_1000**: 1 ms timer base.
- **CPU_ISOLATION**: kernel-level enforcement that the scheduler skips isolated cores.
- **RCU_NOCB_CPU**: RCU callback offload, which keeps RCU grace-period work off the RT
  cores.
- **IRQ_FORCED_THREADING**: every interrupt becomes a kernel thread that the stack can
  prioritise and pin.
- **Default governor performance**: the AV block changes only the boot default; it does not
  remove any governor. `jetson_rt_tune.sh` then applies `LOCK_CPU_GOV` (default
  `performance`, overridable in `/etc/jetson-av/power.conf`) at every boot.

The live kernel confirms this domain: `uname -v` reports `SMP PREEMPT_RT` and
`/sys/kernel/realtime` reads `1`.

## 2. ZED X Deserializer

```
CONFIG_SL_DESER_MAX9296=m
# CONFIG_SL_DESER_MAX96712 is not set
```

ZED Link Mono uses the MAX9296 GMSL2 deserializer. Selecting MAX96712 (a different chip)
produces silently corrupted frames with no error visible to userspace. The zedx plugin
writes these two lines from `CONFIG_CAMERA_ZEDX_MONO`; a ZED Link Duo build
(`CONFIG_CAMERA_ZEDX_DUO`) inverts them. See [Drivers]({{ '/DRIVERS' | relative_url }})
section 1 and [Kernel Patches]({{ '/KERNEL_PATCHES' | relative_url }}) section 2.

## 3. DMABUF Zero-Copy Pipeline

```
# zedx plugin, when CONFIG_DMABUF_ZEROCOPY=y (default)
CONFIG_SYNC_FILE=y
CONFIG_SW_SYNC=y
CONFIG_DMABUF_HEAPS=y
CONFIG_DMABUF_SYSFS_STATS=y
CONFIG_DMABUF_HEAPS_SYSTEM=y
CONFIG_DMABUF_HEAPS_CMA=y

# 01_extract_and_patch.sh (value from CONFIG_CMA_SIZE_MBYTES, default 2048)
CONFIG_CMA_SIZE_MBYTES=2048
```

The end-to-end byte path (ZED X to ISP to Metis NPU) is DMA-only by design. The
capture end is verified live (2026-06-11: 29.5 FPS stereo via pyzed, plus live
camera-to-Metis inference at 29.6 FPS); the zero-copy property itself (no CPU
memcpy on the hot path) still lacks a published dma_buf trace and remains a
design goal, not a verified claim.

`/dev/dma_heap/linux,cma` is the user-facing handle. `CONFIG_CMA_SIZE_MBYTES=2048` is a
kernel-config default only: on Orin the device-tree `linux,cma` node overrides it, so the
runtime pool is the DT-sized 256 MB pool (NVIDIA-sized, stock-proven), not 2 GB.

Do not pass a `cma=` boot argument. Live-verified on this hardware (2026-06-10):
`cma=2048M` on the kernel command line failed to reserve ("cma: Failed to reserve 2048
MiB"), and because a cmdline `cma=` bypasses the device-tree `linux,cma` pool, the system
ran with zero CMA. nvgpu requires a 64 MB physically contiguous comptag allocation at GPU
power-on (`ga10b_cbc_alloc_comptags`); with zero CMA that allocation fails ("DMA alloc
FAILED: [sysmem] size=64225280 ... PHYSICALLY_ADDRESSED"), cascading into "Unable to
recover GR falcon", FECS context switch init errors, no CUDA, no GPU devfreq, and nvpmodel
unable to set any power mode (it reads the GPU frequency table). With no `cma=` argument
the DT pool takes over and the GPU is fully healthy (see [Flash]({{ '/FLASH' | relative_url }}) and
`scripts/03_bake_rootfs.sh`). Whether 256 MB is sufficient for the dual-stereo pipeline is
unverified; if a larger pool is ever needed, resize the device-tree `linux,cma` node, never
the command line. Confirm the reservation landed at runtime:

```bash
grep CmaTotal /proc/meminfo    # expect: CmaTotal 262144 kB
```

See [DMABUF Zero-Copy]({{ '/DMABUF_ZEROCOPY' | relative_url }}) for the full pipeline.

## 4. ARMv8.5-A Silicon Features

```
CONFIG_ARM64_PTR_AUTH=y
CONFIG_ARM64_BTI=y
CONFIG_ARM64_BTI_KERNEL=y
CONFIG_CRYPTO_AES_ARM64_CE=y
CONFIG_CRYPTO_SHA512_ARM64=y
CONFIG_KERNEL_MODE_NEON=y
```

Enables Pointer Authentication, Branch Target Identification, and hardware-accelerated
AES/SHA. These are low-cost hardening and acceleration features on the Cortex-A78AE cores.

## 5. Aerospace Hardening and Resiliency

```
CONFIG_EDAC=y
CONFIG_EDAC_TEGRA=y
CONFIG_PSTORE=y
CONFIG_PSTORE_RAM=y
CONFIG_SOFT_WATCHDOG=y
CONFIG_HARDLOCKUP_DETECTOR=y
```

ECC reporting, persistent crash logs that survive a reboot, and watchdogs. These are
essential for an aerial deployment where you cannot power-cycle the board to attach a
debugger.

## 6. RT Depth

```
CONFIG_HIGH_RES_TIMERS=y
CONFIG_HZ=1000
CONFIG_RCU_BOOST=y
CONFIG_RCU_BOOST_DELAY=500
# CONFIG_PREEMPT_DYNAMIC is not set
# CONFIG_NO_HZ_IDLE is not set
# CONFIG_NUMA_BALANCING is not set
# CONFIG_SCHED_AUTOGROUP is not set
# CONFIG_LATENCYTOP is not set
```

- **RCU_BOOST**: priority-inherits RCU readers when a higher-priority writer is starving.
  Without it, a low-priority task holding RCU can be preempted indefinitely, which produces
  multi-millisecond latency stalls.
- **PREEMPT_DYNAMIC off**: fixes the preemption model to PREEMPT_RT with no runtime
  switching. This pin is emitted for every model except the non-RT
  `CONFIG_KERNEL_PREEMPT_DYNAMIC` choice, which gets `CONFIG_PREEMPT_DYNAMIC=y` here
  instead (the kernel's `PREEMPT_DYNAMIC` depends on `!PREEMPT_RT`, so it is never
  combined with RT).
- **NUMA_BALANCING off**: Orin NX is single-NUMA, so balancing only wastes cycles.
- **SCHED_AUTOGROUP off**: it interferes with the explicit cpuset and pinning policy.
- **LATENCYTOP off**: per-task latency tracking adds measurable overhead.

## 7. Memory and Cache

```
CONFIG_HUGETLB_PAGE=y
CONFIG_USERFAULTFD=y
CONFIG_PAGE_REPORTING=y
# CONFIG_ZSWAP is not set
# CONFIG_ZRAM is not set
```

- **HUGETLB_PAGE**: explicit HugePages for AI and vision buffers.
- **USERFAULTFD**: required for advanced UVM and live-migration patterns.
- **ZSWAP/ZRAM off**: compression in the swap path introduces latency that is not acceptable
  under RT.
- **No Transparent HugePages.** `CONFIG_TRANSPARENT_HUGEPAGE` is Kconfig-blocked under
  PREEMPT_RT on 5.15 (`depends on ... && !PREEMPT_RT`), so any THP line in the defconfig
  would be a silent no-op and none is set. `jetson_rt_tune.sh` still writes the THP sysfs
  knobs, but only best-effort: they are absent on this kernel.

## 8. cgroups v2

```
CONFIG_CGROUPS=y
CONFIG_CGROUP_SCHED=y
CONFIG_CGROUP_CPUACCT=y
CONFIG_CPUSETS=y
CONFIG_CGROUP_DEVICE=y
CONFIG_CGROUP_FREEZER=y
CONFIG_CGROUP_PIDS=y
CONFIG_CGROUP_BPF=y
CONFIG_MEMCG=y
CONFIG_MEMCG_SWAP=y
```

Required for the `systemd-run --scope -p AllowedCPUs=4-5 ...` style pinning that the AV
stack scripts use for cuVSLAM (cores 4-5) and the Metis runtime (core 1). The AV stack
itself (ROS 2, Isaac ROS) is installed and verified live on the reference device (2026-06-11);
see [AV Stack]({{ '/AV_STACK' | relative_url }}).

## 9. Networking

```
CONFIG_NET_SCH_FQ=m
CONFIG_NET_SCH_FQ_CODEL=m
CONFIG_TCP_CONG_BBR=m
CONFIG_DEFAULT_TCP_CONG="bbr"
CONFIG_NET_FOU=m
CONFIG_BPF_JIT=y
CONFIG_BPF_JIT_ALWAYS_ON=y
CONFIG_XDP_SOCKETS=y
```

- **FQ / FQ_CODEL**: fair-queue schedulers; `jetson_rt_tune.sh` switches the primary NIC
  (the default-route interface) to `fq` so DDS multicast does not starve.
- **BBR**: congestion control tuned for telemetry tunneling.
- **BPF_JIT** and **XDP_SOCKETS**: zero-copy packet I/O for future use, for example
  AF_XDP-based LiDAR ingest.
- **No RX busy-poll.** `CONFIG_NET_RX_BUSY_POLL` is promptless and forced off by PREEMPT_RT
  (`default y if !PREEMPT_RT`), so busy-poll is unavailable on this kernel and the build
  does not set it.

## 10. I/O

```
# NVMe root chain, built in (=y)
CONFIG_PCIE_TEGRA194=y
CONFIG_PCIE_TEGRA194_HOST=y
CONFIG_PHY_TEGRA194_P2U=y
CONFIG_NVME_CORE=y
CONFIG_BLK_DEV_NVME=y

CONFIG_BLK_MQ_PCI=y
CONFIG_NVME_MULTIPATH=y
CONFIG_NVME_HWMON=y
CONFIG_IO_URING=y
CONFIG_USB_ANNOUNCE_NEW_DEVICES=y
CONFIG_USB_SERIAL_FTDI_SIO=m
CONFIG_USB_SERIAL_CP210X=m
CONFIG_USB_ACM=m
CONFIG_USB_USBNET=m
CONFIG_USB_NET_RNDIS_HOST=m
CONFIG_USB_NET_CDCETHER=m
```

- **NVMe root chain built in**: the rootfs lives on NVMe over PCIe, so building the NVMe,
  Tegra PCIe host, and PCIe PHY drivers in (`=y`) takes the initrd module-load step, and
  its vermagic fragility, out of the root-mount path. On the PREEMPT_RT kernel this was the
  difference between an early-boot hang and a clean mount. See
  [Kernel Patches]({{ '/KERNEL_PATCHES' | relative_url }}) and
  [Troubleshooting F-6]({{ '/TROUBLESHOOTING' | relative_url }}#f-6-custom-rt-kernel-hangs-in-early-boot-but-the-stock-kernel-boots-fine).
- **NVME_HWMON**: NVMe temperature monitoring for thermal-throttling decisions.
- **IO_URING**: asynchronous I/O for Isaac ROS bag recording.
- **CP210X / FTDI_SIO / ACM**: USB-serial bridges for the flight controller and modem
  peripherals.
- **USBNET / RNDIS_HOST / CDCETHER**: USB network adapters and modems.

## 11. Wi-Fi and Module Discipline

```
CONFIG_WLAN=y
CONFIG_CFG80211=m
CONFIG_MAC80211=m

# Intel AX210 (the deployed M.2 Key-E card)
CONFIG_WLAN_VENDOR_INTEL=y
CONFIG_IWLWIFI=m
CONFIG_IWLMVM=m
CONFIG_IWLWIFI_LEDS=y

# Realtek RTL8822CE (earlier Key-E card, still built)
CONFIG_WLAN_VENDOR_REALTEK=y
CONFIG_RTW88=m
CONFIG_RTW88_CORE=m
CONFIG_RTW88_PCI=m
CONFIG_RTW88_8822C=m
CONFIG_RTW88_8822CE=m

CONFIG_MODVERSIONS=y
CONFIG_MODULE_SRCVERSION_ALL=y
# CONFIG_MODULE_FORCE_LOAD is not set
```

- **IWLWIFI / IWLMVM**: in-kernel driver for the Intel AX210 (Wi-Fi `8086:2725` on PCIe C1,
  Bluetooth over USB). `iwlwifi` modalias-autoloads; its firmware
  (`iwlwifi-ty-a0-gf-a0-*.ucode` + `.pnvm`) is not in-kernel and is staged into the rootfs
  at bake. C1 must stay enabled in the DTB.
- **RTW88 / RTW88_8822CE**: the Realtek RTL8822CE support, kept from the earlier card. The
  bake stage blacklists the in-kernel `rtw88` driver. This repo does not build or stage a
  vendor `rtl8822ce` module; if you install one separately, the bake's blacklist keeps it
  out of boot autoload by default (set `WIFI_AUTOLOAD=1` at bake to drop that line), and
  `sudo modprobe rtl8822ce` loads it by hand for supervised bring-up.
- **NetworkManager profile**: staged only when `SEED_WIFI_SSID` (and `SEED_WIFI_PSK`) are
  set at bake time; no credentials are baked by default. Verify with `nmcli device status`
  and `iw dev`.
- **MODVERSIONS** and **SRCVERSION_ALL**: per-symbol CRC checks, stricter than vermagic
  alone. See [Vermagic Strategy]({{ '/VERMAGIC_STRATEGY' | relative_url }}).
- **MODULE_FORCE_LOAD off**: removes the `insmod --force` escape hatch.

{: .note }
On the reference board, no Key-E card (two RTL8822CE cards, then the AX210) has ever
trained its PCIe link on C1, including under the stock NVIDIA kernel: it is a board-side
fault in that slot, not a kernel-config problem. The driver support above is what a
healthy board needs. See
[Troubleshooting F-14]({{ '/TROUBLESHOOTING' | relative_url }}#f-14-intel-ax210-wi-fi-bring-up-iwlwifi-m2-key-e--pcie-c1)
(AX210) and [F-9]({{ '/TROUBLESHOOTING' | relative_url }}#f-9-rtl8822ce-wi-fi-pcie-link-never-trains-no-wlan0)
(RTL8822CE investigation and the boot-time cost of a dead C1).

## 12. Hardening (no RT cost)

```
CONFIG_HARDENED_USERCOPY=y
CONFIG_FORTIFY_SOURCE=y
CONFIG_STACKPROTECTOR_STRONG=y
CONFIG_RANDOMIZE_BASE=y
CONFIG_RANDOMIZE_MODULE_REGION_FULL=y
CONFIG_INIT_STACK_ALL_ZERO=y
# CONFIG_DEVMEM is not set
# CONFIG_LEGACY_PTYS is not set
```

KASLR, fortify-source, hardened user-copy, and stack zeroing. `/dev/mem` is disabled: it
has no legitimate use on a sealed AV platform and is a privilege-escalation primitive.
(`/dev/kmem` needs no flag: `CONFIG_DEVKMEM` was removed from the kernel before 5.15.)
The LSM, kdump, and TPM flags are in domain 17.

## 13. Driver In-Tree Promotions

```
CONFIG_AXELERA_METIS=m
CONFIG_VIDEO_ZEDX=m
CONFIG_VIDEO_ZEDX_AR0234=m
CONFIG_VIDEO_ZEDX_IMX678=m
CONFIG_SL_IMU_BMI088=m
```

These flip on the in-tree Kconfig stubs that the Axelera and ZED X plugins generate under
`drivers/misc/axelera/` and `drivers/media/i2c/zedx/` during Phase 1. The modules
themselves are built as external (`M=`) modules against the just-built kernel in Phase 2
(see [Kernel Patches]({{ '/KERNEL_PATCHES' | relative_url }}) section 6b).
`CONFIG_SL_IMU_BMI088` builds the BMI088 IMU and SPSC modules (`bmi088.ko`, `bmi_spsc.ko`)
that ZED SDK 5.x needs to open the camera.

The Metis driver is verified live: the NPU enumerates on PCIe (`0004:01:00.0`) bound to
the `metis` driver. The ZED X driver builds and the device-tree overlay is staged;
end-to-end capture is verified live (2026-06-11: 29.5 FPS stereo + CUDA depth via pyzed),
and the measured camera-plus-NPU throughput matrix is in
[Benchmarks]({{ '/BENCHMARKS' | relative_url }}). The ZED SDK userspace is a separate
on-device install (see [Drivers]({{ '/DRIVERS' | relative_url }}) sections 1.5 and 2). See
[Vermagic Strategy]({{ '/VERMAGIC_STRATEGY' | relative_url }}) for why these must share
the kernel's PREEMPT_RT vermagic.

## 14. PCIe Power Management and AER

```
CONFIG_PCIEASPM=y
CONFIG_PCIEASPM_DEFAULT=y

CONFIG_PCIEPORTBUS=y
CONFIG_PCIEAER=y
CONFIG_PCIE_DPC=y
CONFIG_PCIEAER_INJECT=m
```

- **ASPM stays compiled in (stock parity).** The Axelera Metis cannot wake from L1 sleep
  without 10 to 50 µs of latency, which matters when inference runs every frame, so ASPM
  is disabled at runtime instead: `pcie_aspm=off` on the kernel command line (from
  `RT_BOOT_ARGS` in `versions.env`, injected by the bake), plus `jetson_rt_tune.sh` forcing
  every `/sys/bus/pci/devices/*/power/control` to `on`.
- **AER / DPC**: PCIe Advanced Error Reporting and Downstream Port Containment, so link
  errors on the Metis and NVMe links are reported rather than silent. `PCIEAER_INJECT`
  allows error-injection testing. See
  [Fine-Tuning]({{ '/FINE_TUNING' | relative_url }}#5-pcie-aer-advanced-error-reporting).

## 15. Debug Strip (no jitter sources)

```
# CONFIG_KASAN is not set
# CONFIG_PROVE_LOCKING is not set
# CONFIG_DEBUG_LOCKDEP is not set
# CONFIG_SLUB_DEBUG is not set
# CONFIG_KMEMLEAK is not set
# CONFIG_FUNCTION_GRAPH_TRACER is not set
# CONFIG_DYNAMIC_FTRACE is not set
# CONFIG_SCHED_DEBUG is not set
# CONFIG_FUNCTION_TRACER is not set
# CONFIG_DEBUG_PREEMPT is not set
# CONFIG_DEBUG_RT_MUTEXES is not set
# CONFIG_PROVE_RCU is not set
# CONFIG_TIMER_STATS is not set
# CONFIG_DEBUG_VM is not set
# CONFIG_DEBUG_BUGVERBOSE is not set
```

Each of these adds 1 to 10 µs of measurable jitter through tracing hooks, locking
instrumentation, or memory-allocation poisoning. None are worth that cost on a deployed
system. Rebuild with them on only when chasing a specific bug. (The DMABUF trace
script skips its `function_graph` part on this kernel and arms event tracing only; the
`dma_buf_*` call graph needs a measurement build with the function tracers re-enabled.)

## 16. Filesystem Extras

```
CONFIG_FUSE_FS=m
CONFIG_VFAT_FS=y
CONFIG_NTFS_FS=m
```

For mounting external SD and USB storage written by Windows-based ground control. `FUSE_FS`
covers any user-space filesystem plumbing.

## 17. Platform Resilience and Security Modules

```
CONFIG_KEXEC=y
CONFIG_KEXEC_FILE=y
CONFIG_CRASH_DUMP=y
CONFIG_PROC_VMCORE=y

CONFIG_SECURITY=y
CONFIG_SECURITY_YAMA=y
CONFIG_SECURITY_LOCKDOWN_LSM=y
CONFIG_AUDIT=y
CONFIG_SECURITY_APPARMOR=y
CONFIG_SECURITY_APPARMOR_HASH=y
CONFIG_SECURITY_APPARMOR_HASH_DEFAULT=y
CONFIG_DEFAULT_SECURITY_APPARMOR=y
# CONFIG_DEFAULT_SECURITY_SELINUX is not set
CONFIG_LSM="lockdown,yama,integrity,apparmor"

CONFIG_TCG_TPM=y
CONFIG_TCG_TIS=y
CONFIG_HW_RANDOM_TPM=y
```

- **KEXEC / CRASH_DUMP / PROC_VMCORE**: kdump support, so a kernel crash can be captured
  for post-flight analysis.
- **AppArmor as the default LSM**: snapd and every snap (Chromium and others) require an
  active AppArmor LSM. Leaving `apparmor` out of `CONFIG_LSM` silently dropped
  `CONFIG_SECURITY_APPARMOR` from the build and broke every snap. SELinux stays built
  (stock parity) but must not be the default.
- **YAMA / LOCKDOWN**: ptrace scoping and kernel lockdown.
- **TPM**: TPM support and the TPM hardware RNG.

## 18. RTC hctosys (battery-less carrier)

```
CONFIG_RTC_HCTOSYS_DEVICE="rtc1"
```

The carrier has no RTC backup cell, so every cold boot starts at 1970. The stock hctosys
device, the PMIC RTC (rtc0), registers about 30 s into boot, and the kernel sets the system
clock from the hctosys RTC unconditionally at registration, so its late probe stomped the
clock back to 1970 after early userspace had already set it. The Axelera runtime then
brought up the Metis at 1970 and failed its date checks, leaving the NPU dead with
`axl IRQ MSI timeout` in dmesg: a software clock bug, not a PCIe or hardware fault.
Pointing hctosys at the early-probing Tegra SoC RTC (rtc1) means the late rtc0 never
overwrites the clock; the baked clock-floor guard and chrony then own it. Canonical
write-up:
[Troubleshooting H-13]({{ '/TROUBLESHOOTING' | relative_url }}#h-13-metis-enumerates-in-lspci-but-axl-irq-msi-timeout-floods-dmesg).

## 19. Stock-Parity Pins

```
CONFIG_EXPERT=y
CONFIG_FRAMEBUFFER_CONSOLE=y
CONFIG_FRAMEBUFFER_CONSOLE_DETECT_PRIMARY=y
CONFIG_VT_HW_CONSOLE_BINDING=y
CONFIG_CPU_IDLE_GOV_MENU=y
CONFIG_DEBUG_MEMORY_INIT=y
CONFIG_RFKILL_INPUT=y
CONFIG_MEDIA_SUPPORT_FILTER=y
CONFIG_MEDIA_SUBDRV_AUTOSELECT=y
CONFIG_HID_A4TECH=y
CONFIG_HID_APPLE=y
CONFIG_HID_BELKIN=y
CONFIG_HID_CHERRY=y
CONFIG_HID_CHICONY=y
CONFIG_HID_CYPRESS=y
CONFIG_HID_EZKEY=y
CONFIG_HID_ITE=y
CONFIG_HID_KENSINGTON=y
CONFIG_HID_LOGITECH=y
CONFIG_HID_MICROSOFT=y
CONFIG_HID_MONTEREY=y
CONFIG_HID_REDRAGON=y

# applied after generic_rt_build.sh, via scripts/config
# CONFIG_EMBEDDED is not set
```

PREEMPT_RT requires `CONFIG_EXPERT=y`, which silently flips every `default !EXPERT`
symbol. These pins put them back so the only deltas from stock are the deliberate ones
above: the HDMI boot console (fbcon), the menu cpuidle governor, rfkill-input, media
autoselect (which removes about 149 unneeded DVB/tuner modules), and basic HID. NVIDIA's RT
recipe also sets `EMBEDDED`, whose only Kconfig effect is selecting `EXPERT` (pinned
directly here) but which also disables `SECRETMEM`, so Phase 1 disables it again.

---

## Verification

After Phase 2, the audit gate (`scripts/pre_flash_audit.sh`, run by `make audit`) checks the
most critical of these flags end to end. To inspect a specific flag manually:

```bash
# Inspect the staged defconfig
grep CONFIG_RCU_BOOST \
    latest_jetson/Linux_for_Tegra/source/kernel/kernel-jammy-src/arch/arm64/configs/defconfig

# Confirm the built kernel image was produced (post-build; Image is uncompressed)
strings latest_jetson/Linux_for_Tegra/kernel/Image | grep -m1 "Linux version"
```

On the running Jetson:

```bash
uname -v                                          # expect: SMP PREEMPT_RT
cat /sys/kernel/realtime                          # expect: 1
zcat /proc/config.gz | grep CONFIG_PREEMPT_RT
zcat /proc/config.gz | grep CONFIG_CMA_SIZE_MBYTES  # kernel-config default only; the DT linux,cma pool wins
zcat /proc/config.gz | grep CONFIG_RTC_HCTOSYS_DEVICE  # expect: "rtc1"
```

`/proc/config.gz` is available because `CONFIG_IKCONFIG=y` and `CONFIG_IKCONFIG_PROC=y`.
