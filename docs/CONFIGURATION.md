---
title: Configuration
layout: default
description: "The four configuration layers (versions.env pins, .config via menuconfig, bake-time env vars, on-device /etc/jetson-av/*.conf), the full Kconfig option reference, and the plugin system."
nav_order: 9
---

# Configuration

How to configure the build, for anyone customizing an image. Configuration lives in four layers; this page explains that model, then documents layer 2 (the build feature flags) and the plugin system in full.

## The four configuration layers

Every knob in the stack lives in one of four layers, ordered from "never touch" to "tune at runtime":

| Layer | What it holds | Documented |
|---|---|---|
| 1. `versions.env` (repo root) | Version pins: every version number, URL, tarball name, and hardware ID. Single source of truth; CI fails if any doc or script disagrees. | [Compatibility]({{ '/COMPATIBILITY' | relative_url }}) |
| 2. `.config` via `make menuconfig` | Feature flags (`CONFIG_*`): kernel options, camera profile, Metis, power profile, plugins. The committed profile is `defconfig`. | this page |
| 3. Bake/flash-time environment variables | Passed on the command line, consumed once. At bake: `SEED_WIFI_SSID`/`SEED_WIFI_PSK` (NetworkManager profile), `WIFI_AUTOLOAD=1` (drop the `rtl8822ce` blacklist line; only matters if a vendor `rtl8822ce` module was installed separately, as this repo does not build one). At flash: `SEED_USER`/`SEED_PASS`/`SEED_HOSTNAME`/`SEED_AUTOLOGIN` (headless login seed), `POWER_MODE_DEFAULT` (default nvpmodel mode), `APX_TIMEOUT` (recovery-device wait), `STOCK_BASELINE=1` (diagnostic stock-kernel flash). At build: `SOURCE_DATE_EPOCH`, `TARBALL_DIR`. | [Flash]({{ '/FLASH' | relative_url }}), [Build]({{ '/BUILD' | relative_url }}), [Quickstart]({{ '/QUICKSTART' | relative_url }}) |
| 4. On-device `/etc/jetson-av/*.conf` | Read by the services at every boot, edit and reboot with no reflash: `power.conf` (baked with `NVPMODEL_MODE` and `METIS_POWER_CAP_W`; also accepts clock clamps), `fcu.conf` (baked with `FCU_MAVROS`/`FCU_TTY`/`FCU_BAUD`; read by the Phase 5 and telemetry-failover installers when they first write `mission.conf` / `telemetry-failover.conf`), `storage.conf` (written by the Phase 7 installer), `expectations.conf` (optional; what `make verify` demands be alive). | [Fine-Tuning]({{ '/FINE_TUNING' | relative_url }}) |

The rest of this page is layer 2. The build uses [kconfiglib](https://github.com/ulfalizer/Kconfiglib), the Python reimplementation of the Linux kernel's Kconfig system, to manage build options. It brings the `menuconfig` TUI familiar from kernel builds to the firmware stack: one set of feature flags drives the kernel defconfig, the boot args, the plugins, and the rootfs staging.

## Quick start

```bash
pip install kconfiglib          # one-time, on host

make defconfig                  # apply committed defaults
make menuconfig                 # interactive TUI, change options, save
make savedefconfig              # write .config back to defconfig (commit this)
```

Then build normally:

```bash
make all
```

## How it works

`make menuconfig` writes `.config` to the repo root. Every script sources [`scripts/lib/config.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/lib/config.sh), which loads `versions.env` (version pins) then `.config` (feature flags). Both are then available as shell variables:

```bash
# In any script, after sourcing config.sh:
if [ "${CONFIG_AXELERA_METIS:-y}" = "y" ]; then
    # Axelera integration enabled
fi
```

`.config` is gitignored: it is user-specific. If it is missing, `config.sh` prints a note and every script falls back to defaults that match the committed `defconfig`. The committed `defconfig` lists the full-stack values explicitly (they all equal the Kconfig defaults). Share build profiles by sharing `defconfig` files.

A bool you turn off appears in `.config` as `# CONFIG_FOO is not set`; `config.sh` loads that as `CONFIG_FOO=n`, so it overrides the `${CONFIG_FOO:-y}` fallback in the scripts (switching the preemption model, camera profile, or nvpmodel choice in `make menuconfig` takes effect).

`CONFIG_PCIE_LINK_WAIT_MAX_RETRIES` follows the same rule: the `.config` value wins, and the `versions.env` pin `PCIE_LINK_WAIT_MAX_RETRIES` is only the fallback when `.config` does not set it. Both default to 200; when they differ, `config.sh` prints a note naming the value in use.

## Options

These are the build flags exposed by [`Kconfig`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/Kconfig) and the plugin Kconfig files it sources ([`plugins/zedx/Kconfig`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/plugins/zedx/Kconfig), [`plugins/axelera/Kconfig`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/plugins/axelera/Kconfig)). Defaults below match the committed `defconfig`; change them with `make menuconfig`. The `CONFIG_` prefix is how each flag appears in `.config` and in the scripts.

### Kernel

| Option | Default | Notes |
|---|---|---|
| `CONFIG_KERNEL_PREEMPT_RT` | y | Full PREEMPT_RT. Required for sub-100µs jitter. Phase 1 runs NVIDIA's `generic_rt_build.sh enable`. |
| `CONFIG_KERNEL_PREEMPT` | n | Stock L4T preemption (alternative in the same choice). No explicit injection; no latency guarantees. |
| `CONFIG_KERNEL_PREEMPT_DYNAMIC` | n | Alternative in the same choice (a non-RT build). Phase 1 injects `CONFIG_PREEMPT_DYNAMIC=y` in place of the `# CONFIG_PREEMPT_DYNAMIC is not set` pin it emits for the other models. The kernel only keeps it if the arm64 5.15 tree provides `HAVE_PREEMPT_DYNAMIC` (olddefconfig drops it silently otherwise), so check the built `.config`; untested on hardware. It cannot be combined with PREEMPT_RT (the kernel's `PREEMPT_DYNAMIC` depends on `!PREEMPT_RT`; Phase 1 warns and ignores it). |
| `CONFIG_LOW_JITTER` | y | NO_HZ_FULL + isolcpus + RCU NOCB + `irqaffinity=0`. Depends on PREEMPT_RT. |
| `CONFIG_ISOLATED_CORE_RANGE` | `"1-5"` | Injected into extlinux.conf boot args as `nohz_full`/`isolcpus`/`rcu_nocbs` at bake; checked by `make audit`. |
| `CONFIG_CMA_SIZE_MBYTES` | 2048 | Kernel defconfig value only; the build passes NO `cma=` boot arg. On the Orin NX, `cma=2048M` fails to reserve ("cma: Failed to reserve 2048 MiB") and any cmdline `cma=` bypasses the device tree `linux,cma` pool, leaving zero CMA. nvgpu then fails its 64MB contiguous comptag allocation at GPU poweron and the GPU collapses ("Unable to recover GR falcon", no CUDA, nvpmodel cannot set any mode). With no `cma=` arg, the DT pool (256MB, stock-proven) takes over; live-verified CmaTotal=262144 kB with a fully healthy GPU. |

### Camera

| Option | Default | Notes |
|---|---|---|
| `CONFIG_CAMERA_ZEDX_MONO` | y | ZED Link Mono, MAX9296 deserializer. Requires `zedx-driver`. |
| `CONFIG_CAMERA_ZEDX_DUO` | n | ZED Link Duo, MAX96712 deserializer. Requires `zedx-driver`. |
| `CONFIG_CAMERA_NONE` | n | No camera. Disables all ZED X plugin hooks. |
| `CONFIG_DMABUF_ZEROCOPY` | y | Zero-copy pipeline kernel options (zedx plugin `post_defconfig`). Requires a ZED X camera option. |
| `CONFIG_ZEDX_SDK_AUTO_INSTALL` | y | (zedx plugin) Stage the `ZED_SDK_Tegra_*.run` from `zed-sdk/` into `/opt/zed-sdk` at bake; first boot installs it in runtime-only mode. If no `.run` is present, the SDK install is skipped. |
| `CONFIG_ZEDX_DTBO_NAME` | `tegra234-p3768-camera-zedlink-mono-sl-overlay.dtbo` | (zedx plugin) Overlay compiled in Phase 2, staged into `/boot`, and registered in extlinux.conf. |

Status (2026-06-11): the ZED X stack is verified end to end on the device: pyzed opens the camera at HD1200@30, 29.5 FPS stereo with CUDA depth maps. The SPSC/daemon/ISP pieces are automated by `scripts/install_zedx_daemons.sh` ([Drivers]({{ '/DRIVERS' | relative_url }}) §1.4-1.5).

### AI Accelerator

| Option | Default | Notes |
|---|---|---|
| `CONFIG_AXELERA_METIS` | y | Axelera Metis M.2. Requires `axelera-driver`. |
| `CONFIG_METIS_POWER_CAP_W` | 18 | Brownout guard cap (range 5-23), written to `/etc/jetson-av/power.conf`. A carrier power-budget ceiling, not the Metis draw (Kconfig help: Axelera rates the M.2 module at 3.5-9 W typical). |
| `CONFIG_PCIE_LINK_WAIT_MAX_RETRIES` | 200 | PCIe link-training patience, patched into `pcie-designware.h` and checked by `make audit`. Stock L4T is 10. The `.config` value wins; the `versions.env` pin `PCIE_LINK_WAIT_MAX_RETRIES` (also 200) is the fallback when `.config` lacks it. The headroom is for Metis cold-boot enumeration; it does not fix the reference board's dead Key-E slot (C1), see [Kernel Patches]({{ '/KERNEL_PATCHES' | relative_url }}) §1. |
| `CONFIG_VOYAGER_SDK` | y | Stage the Voyager SDK tree into `/home/j/voyager-sdk` at bake. Requires `voyager-sdk`. The runtime wheels are installed into `/opt/av-env` by the first-boot service, from the baked `/opt/av-wheels` wheelhouse if present, otherwise from the online indexes (internet required); until that completes, `make verify`'s venv-import step fails. |
| `CONFIG_AXELERA_PROMOTE_INTREE` | y | (axelera plugin) Create the `drivers/misc/axelera/` in-tree shim. Disable only if you manage the out-of-tree build yourself. |
| `CONFIG_AXELERA_UDEV_RULES` | y | (axelera plugin) Stage `72-axelera.rules` into `/etc/udev/rules.d/` at extract and bake. |

### Power

| Option | Default | Notes |
|---|---|---|
| `CONFIG_NVPMODEL_MAXN_SUPER` | y | mode 0, 157 TOPS. Live-verified: "NV Power Mode: MAXN_SUPER", CPU at 1.98GHz on all cores, EMC locked at max. Validate the carrier HV rail first: [Field Confirm Results]({{ '/FIELD_CONFIRM_RESULTS' | relative_url }}) §3.6. |
| `CONFIG_NVPMODEL_MAXN` | n | mode 3, 25W. Safe on any P3509-class carrier. |
| `CONFIG_NVPMODEL_15W` / `10W` | n | Reduced power modes (mode 2 = 15W, mode 1 = 10W). |

The flash installs the SUPER nvpmodel conf as the default table. Live-verified mode IDs on the device: 0 = MAXN_SUPER, 1 = 10W, 2 = 15W, 3 = 25W, 4 = 40W. The selected mode is written to `/etc/jetson-av/power.conf` as `NVPMODEL_MODE` at bake and applied by `jetson-rt-tune.service` on every boot (default 0).

### Application Stack

| Option | Default | Notes |
|---|---|---|
| `CONFIG_ISAAC_ROS_SOURCE` | y | Reserved (not consumed yet). Build Isaac ROS from source. ~45 min per device. |
| `CONFIG_ISAAC_ROS_APT` | n | Reserved (not consumed yet). APT binary packages. Confirm apt coverage first: [Field Confirm Results]({{ '/FIELD_CONFIRM_RESULTS' | relative_url }}) §3.4. |
| `CONFIG_ISAAC_ROS_NONE` | n | Reserved (not consumed yet). Skip Isaac ROS entirely. |

{: .note }
The `ISAAC_ROS_*` choice is reserved: no script reads it yet (the Kconfig prompt says so). `install_av_stack.sh` always tries the NVIDIA apt repo first and falls back to a source build. The choice is recorded in `.config` only.

Status (2026-06-11): the application stack (ROS 2 Humble, Isaac ROS 3.2 from NVIDIA apt, Nav2, MAVROS) is installed and verified on the reference device; the mission dry-run spawns all 6 nodes with correct core pinning. See [Runbook]({{ '/RUNBOOK' | relative_url }}) R18.

### Flight Controller

| Option | Default | Notes |
|---|---|---|
| `CONFIG_FCU_MAVROS` | y | Enable MAVLink / MAVROS integration. With `n`, the Phase 5 installer writes `ENABLE_MAVROS=0` into a new `mission.conf`. |
| `CONFIG_FCU_TTY` | `/dev/ttyTHS1` | Serial port. Do NOT use `/dev/ttyTHS0` (debug console). |
| `CONFIG_FCU_BAUD` | 921600 | Must match Pixhawk TELEM2 baud rate. |

{: .note }
Phase 3 bakes these flags into `/etc/jetson-av/fcu.conf` (`FCU_MAVROS`, `FCU_TTY`, `FCU_BAUD`; when `.config` lacks them, the `versions.env` `FCU_TTY_DEFAULT`/`FCU_BAUD_DEFAULT` are used). Two on-device installers read it, and neither overwrites a config they have already written (edit those directly on a provisioned unit):

- `install_av_phase5.sh`, when it first writes `/etc/jetson-av/mission.conf`: `FCU_URL=<tty>:<baud>`, and `ENABLE_MAVROS=0` when `FCU_MAVROS=n`.
- `install_telemetry_failover.sh`, when it first writes `/etc/jetson-av/telemetry-failover.conf`: `FCU_TTY`/`FCU_BAUD`, in the order environment, then `fcu.conf`, then `CONFIG_FCU_*`, then the `versions.env` defaults, then `/dev/ttyTHS1` at 921600.

### Plugins

| Option | Default | Notes |
|---|---|---|
| `CONFIG_PLUGIN_CUSTOM_PATH` | `""` | Absolute path to a directory with a `plugin.sh` to load after the built-in plugins. See [Custom plugin](#custom-plugin). |

## Named profiles

Save a profile with `make savedefconfig` and commit `defconfig`. To ship multiple profiles, save each one under a stable name in a directory you create (the repo does not ship a `defconfigs/` directory):

```bash
mkdir -p defconfigs
cp defconfig defconfigs/layer1-only.defconfig     # no camera, no ROS
cp defconfig defconfigs/full-stack.defconfig      # everything
```

To load a profile, copy it to `defconfig`, then apply it:

```bash
cp defconfigs/layer1-only.defconfig defconfig
make defconfig
```

`make defconfig` always reads the `defconfig` file at the repo root, so swapping that file is how you switch profiles.

## Building without camera (Layer 1 only)

```bash
make menuconfig
# set Camera → CAMERA_NONE
# set AI Accelerator → keep AXELERA_METIS=y
make savedefconfig
make clean && make all    # clean: camera is a kernel-side option
```

`make doctor` will not require `zedx-driver` or `zed-sdk` when `CAMERA_NONE=y`.

## Building without Axelera

```bash
make menuconfig
# disable AI Accelerator → AXELERA_METIS
make savedefconfig
make clean && make all    # clean: Metis is a kernel-side option
```

`make doctor` will not require `axelera-driver` or `voyager-sdk`.

After changing any kernel-side option (preemption, camera, Metis, CMA, `LOW_JITTER`), rebuild from a clean tree, as above. Phase 1 injects the kernel defconfig block only once per extracted tree ([Build]({{ '/BUILD' | relative_url }}#what-phase-1-does-make-extract)).

## Plugin system

Each hardware integration (ZED X, Axelera) is a plugin in `plugins/<name>/`:

```
plugins/
  zedx/
    Kconfig      additional config options for ZED X
    plugin.sh    hook functions: doctor, post_extract, post_defconfig, pre_bake, post_bake
  axelera/
    Kconfig      additional config options for Axelera
    plugin.sh    hook functions: doctor, post_extract, post_defconfig, pre_bake
```

Plugins contain integration glue only; the vendor source trees are external (gitignored). Each plugin checks its own `CONFIG_` flags internally and is a no-op if the relevant feature is disabled.

### Custom plugin

To add support for additional hardware:

1. Create a directory anywhere with a `plugin.sh`:

```bash
mkdir -p /path/to/my-plugin
cat > /path/to/my-plugin/plugin.sh <<'EOF'
plugin_name() { echo "myhardware"; }

myhardware_doctor() {
    [ -d "/path/to/vendor/tree" ] || { echo "vendor tree missing"; return 1; }
}

myhardware_post_extract() {
    :   # inject sources, apply patches
}

myhardware_post_defconfig() {
    :   # append CONFIG_* to $KERNEL_SRC/arch/arm64/configs/defconfig
}

myhardware_pre_bake() {
    :   # stage files into $L4T_DIR/rootfs
}
EOF
```

2. Register in `.config`:

```
CONFIG_PLUGIN_CUSTOM_PATH="/path/to/my-plugin"
```

Or via `make menuconfig` → Plugins → Custom plugin directory path.

### Hook phases

| Hook | When called | Typical use |
|---|---|---|
| `doctor` | `make doctor` | validate prerequisites, give acquisition instructions |
| `post_extract` | after L4T extraction | inject vendor sources, apply patches, create in-tree shims |
| `post_defconfig` | after core CONFIG_ injection, before `generic_rt_build.sh` | append vendor-specific CONFIG_* symbols |
| `pre_bake` | before rootfs bake | stage calibration files, SDK installers, udev rules |
| `post_bake` | after rootfs bake | inject DTBO overlay into extlinux.conf |

All hooks are optional. Missing hooks are silently skipped. Hooks run in the plugin's shell context, so `$L4T_DIR`, `$ROOTFS`, `$KERNEL_SRC`, and every `CONFIG_*` value from `config.sh` are available. Functions with an empty body are a bash syntax error, hence the `:` placeholders above.
