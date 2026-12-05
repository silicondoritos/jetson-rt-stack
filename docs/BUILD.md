---
title: Build
layout: default
description: "Phase 1 (extract + patch) and Phase 2 (cross-compile) build mechanics, what Phase 3 (bake) stages into the rootfs, the audit gate, reproducibility guarantees, and BUILD_MANIFEST.json provenance."
nav_order: 10
---

# Build

This document covers the internals of Phase 1 (extract and patch) and Phase 2 (cross-compile), summarizes what Phase 3 (bake) stages into the image, and covers the audit gate: what each phase does, the environment it expects, how reproducibility is guaranteed, and how to recover from common failures. It is for anyone modifying or debugging the build itself. For first-time setup see [Quickstart]({{ '/QUICKSTART' | relative_url }}); for how the Makefile, scripts, and `versions.env` compose, see [Automation]({{ '/AUTOMATION' | relative_url }}).

The pipeline targets a Jetson Orin NX 16GB (p3767-0000 module on a p3768 Orin Nano devkit carrier) on L4T R36.4.3 / JetPack 6.2. Phase 2 cross-compiles a PREEMPT_RT kernel plus the Axelera Metis NPU and ZED X camera drivers inside a Docker container that locks the Bootlin toolchain. The image it produces is live-verified end to end on the reference device; measured camera and NPU throughput is in [Benchmarks]({{ '/BENCHMARKS' | relative_url }}).

## Standard flow

```bash
make doctor          # preflight (read-only)
make docker-build    # one-time
make extract         # Phase 1
make build           # Phase 2 (routes through Docker automatically)
```

Or run the three build phases in one go (no doctor, no audit):

```bash
make all             # extract → build → bake
make audit           # gate: run after bake, before any flash
```

## What Phase 1 does (`make extract`)

`scripts/01_extract_and_patch.sh`:

1. Extracts the L4T BSP to `latest_jetson/Linux_for_Tegra/`.
2. Populates the rootfs from `Tegra_Linux_Sample-Root-Filesystem_*.tbz2`
   (needs sudo; if `sudo -n` fails the script stops and prints the exact
   manual `tar` command to run).
3. Extracts kernel + OOT module sources from `public_sources.tbz2`.
4. Loads plugins (`scripts/lib/plugin.sh`) and calls `run_hook post_extract`:
   - **axelera plugin**: injects `axelera-driver/` sources, promotes Metis
     in-tree at `drivers/misc/axelera/` (Kconfig + Kbuild shim), stages
     udev rules, applies `voyager-sdk/axl-jetson.patch` if present, then
     forces `LINK_WAIT_MAX_RETRIES` in `pcie-designware.h` to
     `CONFIG_PCIE_LINK_WAIT_MAX_RETRIES` regardless. That value comes from
     `.config` (Kconfig default 200); `scripts/lib/config.sh` falls back to
     the `versions.env` pin `PCIE_LINK_WAIT_MAX_RETRIES` (200) only when
     `.config` does not set it. This patch raises PCIe link-training
     patience ([Kernel Patches]({{ '/KERNEL_PATCHES' | relative_url }}) §1).
   - **zedx plugin**: injects `zedx-driver/` sources, applies R36.4 kernel
     patches, copies overlay DTS into `nv-public/`, fixes the `dtbo-y`
     double-prefix bug in `nv-public/Makefile`, forces
     `-DCONFIG_SL_DESER_MAX9296` (or MAX96712 for ZED Link Duo) in
     `stereolabs/drivers/Makefile`, promotes ZED X in-tree at
     `drivers/media/i2c/zedx/`.
5. Appends the AV kernel config block to the kernel `defconfig`
   ([Kernel Patches]({{ '/KERNEL_PATCHES' | relative_url }}) §7): CPU
   isolation (when `CONFIG_LOW_JITTER=y`), `CONFIG_CMA_SIZE_MBYTES`, RT
   depth, NVMe/PCIe/PHY built in (`=y`), AppArmor, stock-parity pins, the
   Realtek `rtw88` and Intel AX210 `iwlwifi` Wi-Fi drivers
   (`CONFIG_IWLWIFI=m`, `CONFIG_IWLMVM=m`; see
   [Troubleshooting F-14]({{ '/TROUBLESHOOTING' | relative_url }}#f-14-intel-ax210-wi-fi-bring-up-iwlwifi-m2-key-e--pcie-c1)),
   and `CONFIG_RTC_HCTOSYS_DEVICE="rtc1"` so the late-probing PMIC RTC
   cannot reset the clock to 1970 on this battery-less carrier (see
   [Troubleshooting H-13]({{ '/TROUBLESHOOTING' | relative_url }}#h-13-metis-enumerates-in-lspci-but-axl-irq-msi-timeout-floods-dmesg)).
6. Calls `run_hook post_defconfig`: plugins append their `CONFIG_*` symbols
   to the kernel defconfig (Metis: `CONFIG_AXELERA_METIS=m`; ZED X:
   `CONFIG_VIDEO_ZEDX=m`, deserializer, DMABUF flags).
7. Runs NVIDIA's `generic_rt_build.sh enable` (conditional on
   `CONFIG_KERNEL_PREEMPT_RT=y`) to enable the RT patch set, then disables
   `CONFIG_EMBEDDED` again for stock parity.
8. Appends `root=/dev/nvme0n1p1` (`TARGET_STORAGE_DEV`) to `CMDLINE_ADD` in
   `p3767.conf.common`, so the recovery `boot.img` path cannot fall back to
   the eMMC default ([Troubleshooting F-4]({{ '/TROUBLESHOOTING' | relative_url }}#f-4-frozen-right-after-the-nvidia-logo-kernel-waits-forever-for-root)).
9. Adds `vpcie3v3-supply` to the M.2 Key-E (PCIe C1, `pcie@14100000`) node
   in `tegra234-p3768-0000.dtsi`, so the Wi-Fi slot's 3.3 V rail is powered.

Each plugin hook is a no-op if the relevant feature is disabled in `.config`. `make doctor` reports missing vendor trees before any work starts. Stage every input (tarballs, vendor trees, ZED SDK installer) per [Third-party dependencies]({{ '/THIRD_PARTY' | relative_url }}).

Phase 1 is idempotent: every step is guarded by an existence check or `grep -q` before it does destructive work. It is safe to re-run after a partial failure. The flip side: the AV defconfig block (step 5) is skipped once its `# AV KERNEL` marker is present, so re-running `make extract` does **not** pick up a changed kernel-side `CONFIG_*` value. Run `make clean` first (see [Targeted re-runs](#targeted-re-runs)).

## What Phase 2 does (`make build`)

`scripts/02_build_kernel.sh` runs **inside the Docker container** (`make build` launches it there automatically when run on the host):

1. Sets `CROSS_COMPILE`, `ARCH=arm64`, `LOCALVERSION=-tegra`, and
   `IGNORE_PREEMPT_RT_PRESENCE=1` (the last only when
   `CONFIG_KERNEL_PREEMPT_RT=y`).
2. Sets reproducibility env: `SOURCE_DATE_EPOCH` (HEAD commit time by
   default) and `LC_ALL=C`. See [Reproducibility](#reproducibility) below.
3. Compiles the kernel `Image`.
4. Compiles the kernel modules and NVIDIA OOT modules (`make modules`),
   after deleting dangling symlinks left under `debian/` by a previous
   headers build ([Troubleshooting B-6]({{ '/TROUBLESHOOTING' | relative_url }}#b-6-make-build-fails-on-a-second-run-with-cp-cannot-stat-debianlinux-headers)).
5. Compiles DTBs.
6. Checks for `Image` (fatal if missing), `metis.ko`, and `sl_zedx.ko`
   (warnings only, and only when the matching feature is enabled).
7. Installs `Image` to `Linux_for_Tegra/kernel/Image`.
8. Installs the kernel and modules into `$ROOTFS/lib/modules/`.
9. Builds and installs the vendor modules as external modules (`M=`)
   against the just-built kernel: Metis from `axelera-driver/`, ZED X
   from `source/stereolabs` (with the NVIDIA OOT `Module.symvers`). The
   in-tree shims are not descended into by Kbuild, so this is what
   produces the vermagic-exact `.ko`s. Then runs `depmod` on the rootfs.
10. Installs DTBs to `Linux_for_Tegra/kernel/dtb/`.
11. **Manually compiles the ZED X overlay DTBO** with `cpp` + the kernel
    tree's own `dtc` (NVIDIA's build system silently skips `dtbo-y`). See
    [Kernel Patches]({{ '/KERNEL_PATCHES' | relative_url }}) §8.
12. **Builds `linux-headers-*.deb`** via `make bindeb-pkg` and stages it at
    `Linux_for_Tegra/staging/kernel-headers/` (a failure here is a
    warning, not fatal, but on-target DKMS then has no headers).
13. Runs `l4t_update_initrd.sh` (best-effort). `nv-update-initrd` is only
    installed into the rootfs by `apply_binaries.sh` at flash time
    ([04_flash_nvme.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/04_flash_nvme.sh)),
    which regenerates the boot initrd, so a build-time failure here is non-fatal.
14. Captures `EXPECTED_VERMAGIC` from a built `.ko`.
15. Runs `verify_vermagic.sh --build-tree`: fails the build on mismatch.
16. Writes `Linux_for_Tegra/BUILD_MANIFEST.json` capturing toolchain,
    git head, defconfig hash, vermagic, and timestamps.

## What Phase 3 does (`make bake`)

`scripts/03_bake_rootfs.sh` runs on the host (sudo for rootfs writes) and stages everything the device needs at first boot into `Linux_for_Tegra/rootfs/` and the extlinux template. In script order:

- **Kernel headers**: the `linux-headers-*.deb` into `/opt/kernel-headers/` (first boot `dpkg -i`s it for DKMS).
- **Plugin `pre_bake`**: Voyager SDK to `/home/j/voyager-sdk` and `72-axelera.rules` (axelera); ISP calibrations, the ZED SDK `.run` + `install_zed_sdk.sh` into `/opt/zed-sdk/`, and the daemon installer into `/opt/zedx-daemons/` (zedx).
- **Identity and provenance**: `personalize_first_boot.sh`, the `jetson-av-version` CLI, and `BUILD_MANIFEST.json` as `/etc/jetson-av-build.json`.
- **First-boot and per-boot scripts**: `jetson_first_boot.sh`, `jetson_rt_tune.sh`, `fix_snapd_jetson.sh`, `verify_tuning.sh` into `/home/j/`; Phase 5 and Phase 7 installers into `~/phase5/` and `~/phase7/` (Phase 5 includes `install_zed_ros2_wrapper.sh`, `install_mission_inference.sh`, and its payloads `detect_metis.py` and `zedx_vslam.launch.py`); `axrun` into `/usr/local/bin/`; `jetson-first-boot.service` and `jetson-rt-tune.service` enabled.
- **Boot resilience**: `TimeoutStartSec` drop-ins for the L4T oneshot services, `nvzramconfig` and `packagekit` masked, SSH host keys pre-seeded, `System.map` into `/boot`, and a guarded `usb-inet.service` (default route over the USB link only when the host answers).
- **Offline wheelhouse** (optional): `voyager-sdk/wheels/*.whl` into `/opt/av-wheels` so first boot can provision `/opt/av-env` without network.
- **Clock-floor guard** (battery-less carrier, offline-safe): `/usr/local/sbin/jetson_clock_floor.sh`, `jetson-clock-floor.service` (sysinit), `jetson-clock-floor-save.timer` (re-saves every 15 min), `jetson-clock-floor-late.timer` (re-applies 45 s after boot), an `axsystemserver` `ExecStartPre` drop-in (`10-clock-floor.conf`), `/var/lib/clock-floor.epoch` seeded with the bake time, and a `/usr/lib/clock-epoch` stamp. If `/etc/chrony/chrony.conf` exists, Cloudflare, Google, and NIST NTP servers are appended. Why: [Troubleshooting H-13]({{ '/TROUBLESHOOTING' | relative_url }}#h-13-metis-enumerates-in-lspci-but-axl-irq-msi-timeout-floods-dmesg).
- **Wi-Fi**: `rtw88` blacklisted (plus `rtl8822ce` unless `WIFI_AUTOLOAD=1`; that line only matters for a vendor `rtl8822ce` module installed separately, which this repo does not build), an optional NetworkManager profile from `SEED_WIFI_SSID`/`SEED_WIFI_PSK`, and a check that the Intel AX210 firmware (`iwlwifi-ty-a0-gf-a0-*`) is in the rootfs, staging it from `firmware/iwlwifi/` if that directory exists. See [Troubleshooting F-14]({{ '/TROUBLESHOOTING' | relative_url }}#f-14-intel-ax210-wi-fi-bring-up-iwlwifi-m2-key-e--pcie-c1).
- **USB-C keepawake**: `99-tegra-xudc-keepawake.rules` into `/etc/udev/rules.d/` (stops the `tegra-xudc` IRQ storm; [Troubleshooting F-13]({{ '/TROUBLESHOOTING' | relative_url }}#f-13-anything-plugged-into-usb-c-storms-the-log-and-wedges-the-console)).
- **Operator guide**: [Operations]({{ '/OPERATIONS' | relative_url }}) as `~/README.md`.
- **Boot args**: `root=/dev/nvme0n1p1 rootwait rootfstype=ext4 pcie_aspm=off` plus `nohz_full`/`isolcpus`/`rcu_nocbs` (= `CONFIG_ISOLATED_CORE_RANGE`) and `irqaffinity=0` into the `bootloader/extlinux.conf` template, deliberately with no `cma=`. Stale copies of these args, any `cma=`, and a legacy `efi=noruntime` are stripped first, so re-bakes are idempotent.
- **Power**: `/etc/jetson-av/power.conf` with `NVPMODEL_MODE` and `METIS_POWER_CAP_W` from `.config`.
- **Flight controller**: `/etc/jetson-av/fcu.conf` with `FCU_MAVROS`, `FCU_TTY`, and `FCU_BAUD` from `.config` (falling back to the `versions.env` `FCU_*_DEFAULT` pins); the Phase 5 installer uses it for the defaults of `mission.conf`.
- **Plugin `post_bake`**: the ZED X DTBO into `/boot` and `FDT` + `OVERLAYS` lines into the extlinux template.

The bake does not change the UEFI boot order. If a USB-Ethernet dongle sends the device into a network-boot loop, fix it on the device ([Troubleshooting F-15]({{ '/TROUBLESHOOTING' | relative_url }}#f-15-boot-hangs-in-a-uefi-httppxe-network-boot-loop-usb-eth-dongle)).

## Cross-compile environment variables

When debugging directly inside `make docker-shell`, these are the env
vars Phase 2 expects:

```bash
export CROSS_COMPILE=/opt/aarch64--glibc--stable-2022.08-1/bin/aarch64-buildroot-linux-gnu-
export ARCH=arm64
export LOCALVERSION=-tegra
export IGNORE_PREEMPT_RT_PRESENCE=1
export KERNEL_HEADERS=$PWD/kernel/kernel-jammy-src
export SOURCE_DATE_EPOCH="$(git -C "$REPO_ROOT" log -1 --format=%ct)"
export LC_ALL=C
export LANG=C
```

## Targeted re-runs

| You changed | Run |
|---|---|
| A kernel-side `CONFIG_*` flag (preemption model, `LOW_JITTER`, `CMA_SIZE_MBYTES`, camera, `DMABUF_ZEROCOPY`, `AXELERA_METIS`) | `make clean && make all` (the Phase 1 defconfig block is injected only once per extracted tree) |
| A bake-only flag (`ISOLATED_CORE_RANGE`, `NVPMODEL_*`, `METIS_POWER_CAP_W`, `VOYAGER_SDK`, `ZEDX_SDK_AUTO_INSTALL`) | `make bake` |
| A plugin hook or patch step | `make clean && make all` |
| Just userspace bake content (e.g. ZED SDK installer added) | `make bake` |
| Just need a fresh headers .deb | `make headers && make bake` |

When in doubt, run `make clean && make all` for a full rebuild.

## Verify: the audit gate

The audit gate is the verification step for a build. Run it after Phase 3 (`make bake`): it reads the boot args and overlay lines that the bake writes into the extlinux template, so on a Phase 2-only tree the isolation and overlay checks fail. It confirms the artifacts are internally consistent before any flash.

```bash
make audit       # runs scripts/pre_flash_audit.sh
```

It validates:

- Kernel `Image` version string contains `-tegra`.
- `PREEMPT_RT` strings present in the binary (when `CONFIG_KERNEL_PREEMPT_RT=y`).
- `CONFIG_DMABUF_HEAPS` either in the binary or `=y` in the staged defconfig.
- `LINK_WAIT_MAX_RETRIES` in the source matches `CONFIG_PCIE_LINK_WAIT_MAX_RETRIES` (200 by default: the `.config` value, else the `PCIE_LINK_WAIT_MAX_RETRIES` pin in [versions.env](https://github.com/silicondoritos/jetson-rt-stack/blob/main/versions.env)).
- The `Linux_for_Tegra/bootloader/extlinux.conf` template has `isolcpus` and `nohz_full` (matching `CONFIG_ISOLATED_CORE_RANGE`, when `LOW_JITTER` and PREEMPT_RT are on), and NO `cma=` argument (CMA comes from the device tree `linux,cma` pool; see [Troubleshooting F-8]({{ '/TROUBLESHOOTING' | relative_url }}#f-8-nvgpu-unable-to-recover-gr-falcon-no-cuda-nvpmodel-fails-cma)).
- The extlinux template has an `OVERLAYS` line and the ZED X `.dtbo` it names exists in the rootfs (when a ZED X camera is configured).
- **Vermagic of every `.ko` in `rootfs/lib/modules/` matches**
  `EXPECTED_VERMAGIC` (`verify_vermagic.sh --rootfs`).
- `BUILD_MANIFEST.json` is present (a warning, not a failure, if missing).

**Exit 0 = green; exit 1 = at least one failure.** The gate is CI-friendly.

**Do not flash on failure.** [Runbook]({{ '/RUNBOOK' | relative_url }}) R4 has a per-failure decoder.

## Reproducibility

Goal: a build of commit `abc123` today produces the same kernel
`Image`, module `.ko`s, and `linux-headers-*.deb` as a build of
`abc123` next month, on a different host. Vermagic stability and
fleet-deployment auditability both depend on this.

What the build does to ensure it:

- **Locked toolchain in Docker.** `Dockerfile` pulls Bootlin
  `aarch64--glibc--stable-2022.08-1` from a fixed URL. Two builds
  inside that container use the same GCC, same glibc, same binutils.
  No host-toolchain leakage.
- **`SOURCE_DATE_EPOCH`.** `02_build_kernel.sh` exports it, defaulting
  to the **git HEAD commit time** of the repo. Every kernel feature
  that would otherwise embed `$(date)` honors this:
  - `__DATE__` / `__TIME__` / `__TIMESTAMP__`: gcc respects
    `SOURCE_DATE_EPOCH` since 7.x.
  - Kernel string tables that include build time use it if set.
  - `dpkg-buildpackage` (`bindeb-pkg`) uses it for `.deb` `Date:`
    fields.
  Override: `SOURCE_DATE_EPOCH=$(date +%s) make build`.
- **`LC_ALL=C` / `LANG=C`.** Forces deterministic ordering in `find` /
  `ls` / `sort` / `sed`. Without this, two hosts with different
  locales produce different module concatenation order, which changes
  the resulting binary.
- **Bind-mounted repo at a fixed path** inside the container
  (`/home/j/dev/custom_kernel`). Build artifacts encode this path in a few
  places (debug info, if enabled); a varying path leaks into the binary.
- **`BUILD_MANIFEST.json`** at end of Phase 2:

  ```json
  {
    "build_time_iso8601": "2026-05-06T17:32:08+00:00",
    "source_date_epoch":  "1715987520",
    "host_user":          "<BUILD_IDENTITY>",
    "host_uname":         "<uname -srvm of the build container>",
    "kernel_release":     "5.15.148-tegra",
    "expected_vermagic":  "5.15.148-tegra SMP preempt_rt mod_unload aarch64",
    "localversion":       "-tegra",
    "cross_compile":      "/opt/.../bin/aarch64-buildroot-linux-gnu-",
    "toolchain_gcc":      "aarch64-buildroot-linux-gnu-gcc 11.3.0",
    "defconfig_sha256":   "<sha256>",
    "git_head":           "<commit sha>",
    "git_state":          "clean",
    "headers_deb":        "linux-headers-..._arm64.deb"
  }
  ```

  `make logs` includes this. `make versions` prints it under "Last
  Build". Baked to `/etc/jetson-av-build.json` on every flashed device
  so `jetson-av-version` can show provenance.

### Verifying determinism

```bash
# Build A
make clean && make all
sha256sum latest_jetson/Linux_for_Tegra/kernel/Image > A.sha256

# Build B (different shell, fresh state, same commit)
make clean && make all
sha256sum latest_jetson/Linux_for_Tegra/kernel/Image > B.sha256

diff A.sha256 B.sha256          # → empty if reproducible
```

Common culprits if they differ:

- `SOURCE_DATE_EPOCH` not exported (check `make build` output for the
  printed value).
- `LC_ALL` not set in the calling shell (env leak into Docker).
- Different host time zones leaking into Phase 3 timestamps. Phase 3
  copies files; tar archives are the most common diff source.

### Fleet-deployment checksum

After a build, capture the artifacts you care about:

```bash
sha256sum \
    latest_jetson/Linux_for_Tegra/kernel/Image \
    latest_jetson/Linux_for_Tegra/kernel/dtb/*.dtbo \
    latest_jetson/Linux_for_Tegra/staging/kernel-headers/linux-headers-*.deb \
    > batch-NN.sha256
```

Sign it (`gpg --detach-sign`) and treat it as the authority for all
flashes in batch NN. Any device whose installed kernel hash drifts
from this file should be re-flashed before deployment.

### What is NOT reproducible (yet)

- **Phase 3 bake**: tar archives during baking embed file mtimes. If
  you need the rootfs reproducible too, set
  `--mtime=@$SOURCE_DATE_EPOCH --sort=name` on the relevant tar
  invocations. Currently we don't, because the rootfs flash path uses
  raw partition writes, not tarball verification.
- **Initrd**: `l4t_update_initrd.sh` is NVIDIA's tool; we don't
  control its determinism. The initrd is small and rarely the
  binary-diff target.
- **The Docker image itself**: apt-installed packages can change
  between `make docker-build` runs as Ubuntu's repo updates. Pinned
  package versions in the Dockerfile would address this (TODO).

## Manual fallback

If you cannot use Docker, Phase 2 can run directly on the host with the
same environment variables. The Docker container is preferred because it
locks the toolchain version.

```bash
cd latest_jetson/Linux_for_Tegra/source
make -C kernel -j$(nproc)
make modules -j$(nproc)
make dtbs -j$(nproc)
sudo -E make install -C kernel
sudo -E make modules_install INSTALL_MOD_PATH="../rootfs"
cd ..
sudo ./tools/l4t_update_initrd.sh
```

This path loses the reproducibility guarantees and risks vermagic drift
if the host GCC differs from Bootlin 2022.08-1. Do not use it for
production deployments.

## Troubleshooting

- `make build` fails with toolchain not found → `make docker-build` first.
- Vermagic gate fails at end of Phase 2 → some module did not build with
  the kernel's `make modules`. Most often a vendor Makefile assumed a
  specific KDIR. See [VERMAGIC_STRATEGY.md]({{ '/VERMAGIC_STRATEGY' | relative_url }}).
- `bindeb-pkg` fails → ensure `dpkg-dev` and `fakeroot` are in the
  Docker image (the default Dockerfile installs them).
- DTBO compile error or empty DTBO → Phase 2 uses the host `cpp` and the
  kernel tree's own `scripts/dtc/dtc`, not the system `dtc`; a bare "No such
  file" usually means the overlay's `Utils/` includes are missing. See
  [Troubleshooting B-4]({{ '/TROUBLESHOOTING' | relative_url }}#b-4-dtbo-file-empty-0-bytes-or-absent).

For symptom-first debugging see [TROUBLESHOOTING.md]({{ '/TROUBLESHOOTING' | relative_url }}).
