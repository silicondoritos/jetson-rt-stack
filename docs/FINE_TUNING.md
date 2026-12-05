---
title: Fine-Tuning
layout: default
description: "Cross-component coordination: power.conf, storage.conf, CPU affinity map, per-device CMA strategy, and axrun configuration."
nav_order: 18
---

# Fine-Tuning, Cross-Component Coordination

**Purpose:** coordinate the cross-component knobs that let Metis, ZED X, NVMe, GPU, and CPU coexist without contending on deadlines, memory bandwidth, or power budget. For the kernel side, see [Kernel Patches]({{ '/KERNEL_PATCHES' | relative_url }}) (source changes), [Kernel options]({{ '/KERNEL_OPTIMIZATIONS' | relative_url }}) (defconfig knobs), and [RT Tuning]({{ '/RT_KERNEL_OPTIMIZATION' | relative_url }}) (runtime latency loop). For per-component tuning, see [Platform Resilience]({{ '/UAV_RESILIENCE' | relative_url }}) and [Drivers]({{ '/DRIVERS' | relative_url }}).

This page assumes the verified base platform: a PREEMPT_RT kernel (`uname -v` shows `SMP PREEMPT_RT`, `/sys/kernel/realtime` reads `1`), the Metis NPU bound on PCIe at `0004:01:00.0`, an NVMe root on `/dev/nvme0n1p1`, and MAXN_SUPER power mode with 8 cores online at up to ~1.98 GHz.

Which config files exist depends on which phases are installed. Installers write a file only if it is absent, so operator edits survive a re-run:

| Config file | Written by | Layer |
|---|---|---|
| `/etc/jetson-av/power.conf` | Baked by `03_bake_rootfs.sh` from the build config; Phase 7 (`install_uav_resilience.sh`) writes a fuller default only if missing | **Baseline**: read by `jetson_rt_tune.sh` |
| `/etc/jetson-av/storage.conf` | Phase 7 (`install_uav_resilience.sh`) | **Baseline-useful** |
| `/etc/jetson-av/expectations.conf` | Nobody: optional, create it by hand | **Baseline-useful**: read by `verify_tuning.sh` |
| `/etc/jetson-av/brownout.conf` | Phase 7 (`install_uav_phase7.sh`) | Vision-stack: PCIe ID and poll interval; an `AXELERA_POWER_LIMIT_W` set here overrides `power.conf` for the Metis cap (commented out by default) |
| `/etc/jetson-av/blackbox.conf` | Phase 7 (`install_blackbox.sh`) | AV-specific |

Defaults target a 7-8 kg multirotor. For a bench inference workload, only `power.conf` and `storage.conf` are relevant.

---

## 1. Coordinated power budget, `/etc/jetson-av/power.conf` *(baseline)*

Read by **both** `jetson_rt_tune.sh` (baseline, every boot) and
`axelera_brownout_guard.sh` (Phase 7). Total power = Jetson + Metis must
stay below your sustained DC-DC rail capacity. The keys and their
`jetson_rt_tune.sh` defaults:

```sh
# 0=MAXN_SUPER | 1=10W | 2=15W | 3=25W | 4=40W (SUPER nvpmodel table on Orin NX 16GB)
NVPMODEL_MODE=0
# empty = HW max; a cap (e.g. 800000000) protects EMC bandwidth for the Metis
GPU_MAX_FREQ_HZ=
# empty = HW max
EMC_FREQ_HZ=
# ondemand | schedutil | conservative | performance
LOCK_CPU_GOV=performance
# 0-255
FAN_PWM=255
# Metis cap in W (read by the brownout guard); datasheet peak ~23 W; 0 = no cap
METIS_POWER_CAP_W=18
```

The baked file contains only `NVPMODEL_MODE` (from `CONFIG_NVPMODEL_*`, default MAXN_SUPER) and `METIS_POWER_CAP_W` (from `CONFIG_METIS_POWER_CAP_W`); add the other keys as needed. If the file is missing, `install_uav_resilience.sh` writes all of the keys above with these values.

The brownout guard takes the Metis cap from the first of these that is set:

1. `AXELERA_POWER_LIMIT_W` in `/etc/jetson-av/brownout.conf` (a per-unit override; the Phase 7 installer writes it commented out),
2. `METIS_POWER_CAP_W` in `power.conf` (the baked value),
3. `AXELERA_POWER_LIMIT_W` in `power.conf` (legacy key, still honored),
4. 18 W.

So **change the Metis cap with `CONFIG_METIS_POWER_CAP_W` (rebake) or `METIS_POWER_CAP_W` in `power.conf`**. A `brownout.conf` written by an older Phase 7 installer has an active `AXELERA_POWER_LIMIT_W=18` line that still takes precedence; comment it out to let `power.conf` apply. The guard logs the chosen value and its source at start (`journalctl -u jetson-brownout-guard`).

Reference budgets:

| Profile | NVPMODEL | Metis cap | GPU | Total typical | Total peak |
|---|---|---|---|---|---|
| **Default** | 0 (MAXN_SUPER) | 18 W | uncapped | ~45 W | ~65 W |
| Conservative (smaller PSU) | 2 (15 W) | 15 W | 800 MHz cap | ~22 W | ~33 W |
| Bench / wall-powered | 3 (25 W) | none (`0`; peak ~23 W) | uncapped | ~38 W | ~55 W |

If `cuVSLAM` saturates LPDDR5 and Metis inference latency degrades, set
`GPU_MAX_FREQ_HZ=800000000` to leave EMC bandwidth headroom for the NPU.

## 2. NVMe write cache, `/etc/jetson-av/storage.conf`

```sh
NVME_VWC=off             # off=durable | on=fast | skip=device default
```

`off` disables the NVMe Volatile Write Cache via `nvme set-feature -f 6 -v 0`.
This roughly halves sequential write throughput in exchange for data durability
across a sudden power cut. Black-box mode requires this set to `off`.

A udev rule (installed with Phase 7) applies the policy on every NVMe
enumeration so it survives reboots. Verify with
`nvme get-feature /dev/nvme0 -f 6 -H`.

## 3. CPU affinity map, what runs on which core

**Baseline cores** (set by `jetson_rt_tune.sh` on every boot, Phases 1-4):

| Core | Owner | Mechanism |
|---|---|---|
| 0 | OS, NVMe IRQs | `irqaffinity=0` boot arg + NVMe IRQ pin |
| 1 | Metis IRQs + inference process | `jetson_rt_tune.sh` IRQ pin + `axrun` (default) |

**RT vision extension cores** (set by `launch_av_mission.sh`, Phase 5;
installed and verified live on the reference device 2026-06-11, see
[AV Stack]({{ '/AV_STACK' | relative_url }})):

| Core | Owner | Mechanism |
|---|---|---|
| 1 | Metis detect node (`detect_metis.py`) | `launch_av_mission.sh` `AllowedCPUs=1` |
| 2-3 | ZED X camera (`zed_wrapper`); CSI/VI IRQs on core 2 | `launch_av_mission.sh` `AllowedCPUs=2-3` + `jetson_rt_tune.sh` IRQ pin |
| 4-5 | cuVSLAM | `launch_av_mission.sh` `AllowedCPUs=4-5`; `axrun --slam` for ad-hoc runs |
| 6 | nvblox 3D mapping + Nav2 | `launch_av_mission.sh` `AllowedCPUs=6` |
| 7 | MAVROS | `launch_av_mission.sh` `AllowedCPUs=7` |
| 0, 6, 7 | Management, unpinned services | Default scheduler placement (non-isolated cores) |

Isolation is enforced by `isolcpus=1-5 nohz_full=1-5 rcu_nocbs=1-5` boot
args. `jetson_rt_tune.sh` pins Metis IRQs (`axelera|metis|1f9d`) to core 1,
CSI/VI IRQs (`tegra-csi`, `tegra-capture-vi`, `vi-notif`) to core 2, and NVMe
IRQs to core 0. A broad sweep then moves `host1x`, `nvenc`, `nvdec`,
`isp[0-9]?`, `mipi-cal`, `vic`, `nvgpu`, `nvjpg`, `nvgr`, `tegra-vi`, and
`t234-cbb` to mask `0xC1` (cores 0, 6, 7), and `/proc/irq/default_smp_affinity`
is set to `0xC1` so any IRQ registered later also stays off cores 1-5.

### `axrun`: pinned execution wrapper for ad-hoc runs

```bash
# default: core 1 (Metis), no RT priority, OOM-shielded
axrun /opt/av-env/bin/python /opt/jetson-av/detect_metis.py

# SLAM profile: cores 4-5
axrun --slam ros2 launch isaac_ros_visual_slam isaac_ros_visual_slam.launch.py

# Real-time priority for hard-deadline loops
axrun --rt --cpu 1 ./hard_realtime_loop

# No OOM shield (e.g. debug runs)
axrun --no-oom-shield python -i interactive_debug.py
```

`axrun` (baked at `/usr/local/bin/axrun`) wraps the command in `taskset`
(plus `chrt -f 50` with `--rt`) and sets `oom_score_adj=-1000` unless
`--no-oom-shield`. `launch_av_mission.sh` already pins its nodes as transient
units via `systemd-run --property=AllowedCPUs=…`; `axrun` is for shell / debug /
one-off invocations so the inference process can't accidentally land on a
non-isolated core.

Note: the inference and SLAM examples above also require the `/opt/av-env`
Python environment (Voyager SDK, PyTorch) and the Phase 5 ROS 2 stack, both
installed and verified live on the reference device (Voyager `inference.py`
at 49.2 FPS; see [AV Stack]({{ '/AV_STACK' | relative_url }})). On a fresh
flash whose first boot ran offline, the first-boot service re-runs on each
boot and completes `/opt/av-env` provisioning once the device has internet
access; until then `axrun` still works as a pinning wrapper, but these
example workloads cannot run.

## 4. Mission expectations, `/etc/jetson-av/expectations.conf`

Different airframes carry different drivers. The expectations file lets
the verifier loud-fail when something **expected** is missing, while
silently passing when an intentionally-absent component reports as
unloaded.

```sh
EXPECT_METIS=1           # Axelera Metis M.2 expected
EXPECT_ZED_X=1           # Stereolabs ZED X expected
EXPECT_MAX9296=1         # GMSL2 deserializer (implied by ZED_X=1)
```

Default = expect all three (the full-payload configuration). No installer
writes this file: create `/etc/jetson-av/expectations.conf` on the device (or
in the rootfs before flashing) when an airframe omits a component. On a
botany-only airframe with the MicaSense Altum-PT (no ZED X), set
`EXPECT_ZED_X=0`. Read by `verify_tuning.sh` post-boot.

## 5. PCIe AER (Advanced Error Reporting)

Enabled at the kernel level (`CONFIG_PCIEPORTBUS=y`, `CONFIG_PCIEAER=y`,
`CONFIG_PCIE_DPC=y`, `CONFIG_PCIEAER_INJECT=m`). The Phase 7
`jetson-av-pcie-aer-monitor.service` (installed and exercised live on the
reference device; see [Platform Resilience]({{ '/UAV_RESILIENCE' | relative_url }})) polls
`/sys/bus/pci/devices/*/aer_dev_{correctable,fatal,nonfatal}` every 5 s
(`AER_POLL_INTERVAL`) and emits a black-box event (`src: "pcie_aer"`) on any
counter increase, with the device, `vendor:device`, delta, and total.

| Event kind | What it means | Severity |
|---|---|---|
| `aer_correctable` | Bit-flip on the link, recovered by retry | Low, log + monitor trend |
| `aer_nonfatal` | Transaction lost but device still functional | Medium, likely PCIe retrain visible in dmesg |
| `aer_fatal` | Link down or device removal | High, Metis/NVMe likely gone too |

Correlate with brownout-guard `metis_lost` events in the per-flight
`events.jsonl` to distinguish "Metis disappeared due to electrical sag"
from "Metis disappeared due to driver fault".

## 6. Vermagic-on-every-loaded-`.ko`

`verify_tuning.sh` walks the entire `/lib/modules/$(uname -r)/` tree,
not just the three mission-critical modules. This catches partial drift:
for example, if an operator runs `apt install` for a sidecar driver and the
resulting `.ko` mismatches the kernel's PREEMPT_RT vermagic, the gate fails loud.

## 7. Per-device CMA (deferred, single global pool today)

Today there is a single 256 MB `/dev/dma_heap/linux,cma` pool (DT
`linux,cma` reserved-memory node, `CmaTotal` 262144 kB, verified on device
2026-06-10; no `cma=` boot argument). Metis inference buffers and ZED X
capture buffers both pull from it (capture is live-verified: 29.5 FPS
stereo plus CUDA depth). Under sustained 4K stereo plus inference load,
fragmentation can occur (visible as `CmaFree` falling faster than
`CmaTotal-CmaUsed` would suggest).

**The fix when needed**: per-device CMA regions in the device tree.
Tegra DT supports `memory-region` properties pointing at reserved-memory
nodes per device. Sample overlay sketch (not yet auto-applied; the sizes
are illustrative and exceed today's 256 MB pool, so the reserved-memory
budget would have to grow with them):

```dts
/ {
    reserved-memory {
        zedx_cma: zedx_cma {
            compatible = "shared-dma-pool";
            reusable;
            size = <0x0 0x48000000>;   // 1.2 GB for camera capture
            alignment = <0x0 0x10000>;
            linux,cma-default;
        };
        metis_cma: metis_cma {
            compatible = "shared-dma-pool";
            reusable;
            size = <0x0 0x32000000>;   // 0.8 GB for Metis inference
            alignment = <0x0 0x10000>;
        };
    };

    // Reference from ZED X node:
    // zedx@x { memory-region = <&zedx_cma>; };
    // Reference from Metis (if its driver supports DT memory-region):
    // axelera@1f9d,1100 { memory-region = <&metis_cma>; };
};
```

**When to flip the switch**:

```bash
# Sustained 4K@30 + Metis @ ≥80% utilization for >5 min
watch -n1 'grep -E "Cma(Total|Free)" /proc/meminfo'
# If CmaFree drops to <100 MB under sustained load → fragmentation,
# enable per-device pools.
```

Until you observe that fragmentation, keep the global pool: it is simpler.

## 8. Post-flash power + thermal validation

`05_post_flash_validate.sh` (run by `make verify`) now confirms:

- `nvpmodel -q` reports the configured mode active.
- No `/sys/class/thermal/cooling_device*/cur_state > 0` at idle (would
  mean we're already throttling before any inference load).

If either fails, the operator gets a loud `[FAIL]` before the flash is
declared mission-ready.

## 9. Summary of audit gates that now coexist

| Gate | What it checks | Where |
|---|---|---|
| Pre-flash audit | RT kernel, PCIe retries, CMA, DTBO, vermagic | `make audit` |
| Build-tree vermagic | All `.ko` produced by Phase 2 share one vermagic | end of Phase 2 |
| Rootfs vermagic | All `.ko` in `$ROOTFS/lib/modules/` share vermagic | `pre_flash_audit.sh` |
| Doctor preflight | Tarballs, vendor trees, host packages, board target | `make doctor` |
| Post-flash gauntlet | RT kernel active, isolated cores, CMA, MAXN_SUPER, thermal, vermagic of every loaded `.ko`, mission-critical drivers loaded | `make verify` |
| Black-box AER | Live PCIe error counters → forensic trail | `jetson-av-pcie-aer-monitor.service` |
| Brownout guard | Metis on PCIe + power cap | `jetson-brownout-guard.service` |
| BTRFS scrub | NVMe bit-rot detection | `jetson-av-btrfs-scrub.timer` |

The black-box AER, brownout guard, and BTRFS scrub gates are Phase 7
services; they stay inactive on a baseline flash until Phase 7 is
installed. On the reference device Phase 7 is installed and exercised live
(see [Platform Resilience]({{ '/UAV_RESILIENCE' | relative_url }})). Also note that
`make verify` includes a venv-import step against `/opt/av-env`; that
step fails until first-boot provisioning completes with internet access
(an offline first boot defers provisioning; the first-boot service retries
on each boot once the device has a network).

## 10. The "no concerns" checklist

After running `make ignite`, the device passes if:

```bash
ssh j@av-XX 'sudo /home/j/verify_tuning.sh'   # exit 0 == green gauntlet
ssh j@av-XX 'systemctl --no-pager --type=service \
              list-unit-files "jetson-*.service"'   # Phase 5/7 units enabled
ssh j@av-XX 'cat /run/jetson-av-link-state'   # "ok"
ssh j@av-XX 'btrfs scrub status /var/log/jetson-av/data | head'
ssh j@av-XX 'jetson-av-version'   # build matches what you flashed
ssh j@av-XX 'date'                # >= 2020, or the Metis will not come up
```

This checklist assumes the Phase 5 and Phase 7 stacks are installed. On a
baseline flash (Phases 1-4 only), only the first, `jetson-av-version`, and
`date` commands apply; the Phase 5/7 services, link-state file (which also
needs the telemetry services started and a GCS heartbeat), and BTRFS scrub do
not exist until those phases run, and the verifier's venv-import step stays
red until `/opt/av-env` provisioning completes online.

Every one of these maps back to a fine-tuning lever documented above.
If any is red, follow the pointer in the script's output to the relevant
`/etc/jetson-av/*.conf` knob.
