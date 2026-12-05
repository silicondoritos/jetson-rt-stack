---
title: Fleet Manufacturing
layout: default
description: "Phase 6 fleet manufacturing: release tarball generation, batch flash pipeline, per-unit identity injection, and audit trail."
nav_order: 30
---

# Fleet Manufacturing, Producing N Identical Jetsons

One audited build produces N units, each with a unique identity, full provenance, and an audit trail. This page is for build-host and flash-station operators. See also: [Runbook]({{ '/RUNBOOK' | relative_url }}), [Build: Reproducibility]({{ '/BUILD#reproducibility' | relative_url }}), and [Golden Image]({{ '/GOLDEN_IMAGE' | relative_url }}) (clone a fully customized unit instead of flashing base firmware).

Status: the fleet tooling on this page (release packaging, batch flash, per-unit identity, audit trail) is provided by the repo and has not yet been verified end to end on a device batch. The single-device path it is built from is live-verified on the reference unit (2026-06-11): flash, boot, RT kernel, Metis inference, and ZED X camera, with measured throughput in [Benchmarks]({{ '/BENCHMARKS' | relative_url }}).

## Big picture

```
        ┌──────────────────────────┐
        │ make all && make audit   │   on a build host (once per release)
        └────────────┬─────────────┘
                     │
        ┌────────────▼─────────────┐
        │ make release VERSION=…   │   produces release-vX.Y.Z.tar.gz
        └────────────┬─────────────┘
                     │ distribute to flash stations
                     ▼
        ┌──────────────────────────────────────┐
        │ tar xzf release-vX.Y.Z.tar.gz        │
        │ ./scripts/flash_release.sh           │  one device at a time
        │   OR                                 │
        │ make flash-batch FLEET=fleet.csv     │  loop over manifest
        └──────────────┬───────────────────────┘
                       │
        ┌──────────────▼─────────────────────────┐
        │ Per-device first-boot:                 │
        │  • personalize_first_boot.sh           │  unique hostname + SSH keys
        │  • install Phase 7 (if staged)         │  watchdog, blackbox, etc.
        │  • install Phase 5 (if staged)         │  OpenCV-CUDA, ROS, Nav2…
        │  • record /etc/jetson-av-build.json    │  on-device provenance
        └──────────────┬─────────────────────────┘
                       │
        ┌──────────────▼─────────────────────────┐
        │ make verify  (SSH, post-flash gauntlet)│
        │ → fleet_log.csv row  PASS/FAIL         │
        └────────────────────────────────────────┘
```

Note on the first-boot box: the Phase 5 and Phase 7 installers run only
if they were staged at bake time, and the `/opt/av-env` Python
environment needs internet access unless an offline wheelhouse was baked
(`/opt/av-wheels`). The first-boot service re-runs on each boot until
provisioning completes. Both stacks are installed and verified
live on the reference device; see [AV Stack]({{ '/AV_STACK' | relative_url }})
and [Platform Resilience]({{ '/UAV_RESILIENCE' | relative_url }}).

## Step 1, Build & audit ONCE

On the build host:

```bash
make doctor             # preflight
make all                # extract -> build -> bake (60 to 90 min)
make audit              # gate; refuses if vermagic / RT / DTBO drift
```

The build is reproducible (`SOURCE_DATE_EPOCH` plus a locked toolchain, see
[Build: Reproducibility]({{ '/BUILD#reproducibility' | relative_url }})). Capture a checksum to use as the fleet ground truth:

```bash
sha256sum latest_jetson/Linux_for_Tegra/kernel/Image \
          latest_jetson/Linux_for_Tegra/staging/kernel-headers/*.deb \
          latest_jetson/Linux_for_Tegra/kernel/dtb/*.dtbo \
          > batch-anchor.sha256
```

## Step 2, Package as a release

```bash
make release VERSION=v1.0.0
# Produces:
#   releases/release-v1.0.0.tar.gz
#   releases/release-v1.0.0.sha256
#   releases/release-v1.0.0.manifest.json
#   releases/release-v1.0.0.sig          (only if GPG_KEY set)
```

Optional GPG signature:

```bash
GPG_KEY=YOUR_KEY_ID make release VERSION=v1.0.0
```

`release.sh` refuses to package unless the built workspace (`Image`,
`BUILD_MANIFEST.json`, `EXPECTED_VERMAGIC`, rootfs) is present and
`pre_flash_audit.sh` passes. Each step is pre/post-verified; logs land in
`logs/`. The tarball is deterministic (sorted, `--mtime` from the build's
`SOURCE_DATE_EPOCH`, numeric owners). `release.sh` copies and archives the
tree with `sudo` and keeps the rootfs's real file owners: the rootfs holds
root-only files (`/etc/shadow`, SSH host keys) and files owned by the
default user and service accounts.

The release tarball is self-contained: it does not need the source
repo, Docker, or the Bootlin toolchain. A flash station only needs:

- Linux x86_64 with sudo, USB, and an NFS server.
- The release tarball.

It contains:

- `Linux_for_Tegra/`: kernel, DTBs, baked rootfs, bootloader, flash tools,
  `BUILD_MANIFEST.json`, `EXPECTED_VERMAGIC`. Of `source/` it carries only
  the kernel build metadata that `04_flash_nvme.sh` reads
  (`source/kernel/kernel-jammy-src/.config`, `System.map`, and
  `include/config/kernel.release`).
- The flash-station scripts (`04_flash_nvme.sh`, `05_post_flash_validate.sh`,
  `flash_release.sh`, `flash_batch.sh`, `verify_vermagic.sh`, and others) and
  `scripts/lib/`.
- `versions.env`, the build host's `.config` (the build profile
  `04_flash_nvme.sh` reads, for example to keep the ZED X overlay),
  `fleet.csv.example`, a copy of the key docs, and a generated `README.md`.

## Step 3, Author your fleet manifest

Create `fleet.csv` (or seed from `fleet.csv.example` with `make fleet-init`,
which refuses to overwrite an existing `fleet.csv`). The header line must be
exactly `device_label,hostname,static_ip,notes`:

```csv
device_label,hostname,static_ip,notes
av-01,node-01,192.168.10.11,prototype unit
av-02,node-02,192.168.10.12,
av-03,node-03,,DHCP only
av-04,node-04,192.168.10.14,returned from field
```

Schema:

| Column | Required | Effect |
|---|---|---|
| `device_label` | yes | Recorded in `fleet_log.csv`; written to `device.conf` and the on-device personalization marker. No `,` or `"` |
| `hostname` | no | Sets the device's hostname at first boot. If empty, derived from MAC (`jetson-XXXXXX`). Letters, digits, `-`, `.` |
| `static_ip` | no | Configures systemd-networkd with this `/24` (bare IPv4, no prefix). Empty = DHCP |
| `notes` | no | Free text (the last column, so it may contain commas; one pair of surrounding double quotes is dropped); written to `device.conf`. Not recorded in `fleet_log.csv` |

Every flash stages a fresh `device.conf` for that unit only (all values
shell-quoted, because `personalize_first_boot.sh` sources the file) and
removes it from the staged rootfs after the flash, so a unit never inherits
another unit's hostname or static IP.

## Step 4, Flash, one or many

### Single device

```bash
DEVICE=av-07 make flash-one
DEVICE=av-07 DEVICE_HOSTNAME=node-07 DEVICE_STATIC_IP=192.168.10.7 make flash-one
```

Equivalent to:

```bash
./scripts/flash_one.sh av-07 [--hostname node-07] [--static-ip 192.168.10.7] [--notes "..."]
```

The options override the `DEVICE_HOSTNAME`, `DEVICE_STATIC_IP`, and
`DEVICE_NOTES` environment variables, even when given empty. This runs:

1. `pre_flash_audit.sh` (gate)
2. Stages this unit's `device.conf` (label plus any identity given) into
   `latest_jetson/Linux_for_Tegra/rootfs/etc/jetson-av-fleet/`
3. `04_flash_nvme.sh` (auto-detects APX with 60s timeout, falls back to
   prompt; its output is mirrored to the terminal so the prompt is visible),
   then waits up to 120s for `192.168.55.1` to come up. The staged
   `device.conf` is removed right after this step, and again on any exit
4. Sleep 90s for first-boot service to complete + reboot
5. Forgets the previous unit's SSH host key for `192.168.55.1` in
   `/tmp/jetson_known_hosts` (every unit answers on the same address with
   its own keys), then runs `05_post_flash_validate.sh` (full gauntlet)
6. Append result to `fleet_log.csv`

### Batch

```bash
make flash-batch FLEET=fleet.csv
```

For every row in the CSV, the operator is prompted to put the next
device into recovery mode. Press ENTER to flash; type `skip` to skip
that row. The `flash_batch.sh` script:

- Runs `pre_flash_audit.sh` once for the whole batch and stops if it fails.
- Reads the CSV on its own file descriptor, so the operator prompt and the
  flash scripts' prompts read the terminal, and a last row without a
  trailing newline is still flashed.
- Calls `flash_one.sh` per device with `STRICT=0`, so one bad device
  doesn't kill the batch, and passes the row's `hostname`, `static_ip`, and
  `notes` explicitly (even when empty). `flash_one.sh` stages a fresh
  `device.conf` for that row and removes it after the flash, so a row with
  no `hostname` gets a MAC-derived hostname, never the previous row's, and
  a failed or skipped row leaves nothing behind.
- Prints a per-device PASS/FAIL summary at the end.
- Appends every result to `fleet_log.csv` (via `flash_one.sh`).

Run from an extracted release tarball, `flash_batch.sh` flashes each row
with `flash_release.sh` instead and skips the audit (it ran in
`release.sh`, and a release has no source tree to audit). There, PASS means
the flash completed; nothing is validated.

### Distributable workflow (release tarball, no source repo)

On a flash station, extract as root (the rootfs keeps its file owners),
then give the top directory back to yourself (`logs/` and `fleet_log.csv`
are written there):

```bash
sudo tar xpzf release-v1.0.0.tar.gz
sudo chown "$(id -un)": release-v1.0.0
cd release-v1.0.0
./scripts/flash_release.sh --device av-07 [--hostname node-07] [--static-ip 192.168.10.7]
```

`flash_release.sh` flashes through the same `04_flash_nvme.sh` as
`make flash`, pointed at the release's `Linux_for_Tegra/` (it exports
`BUILD_WORKSPACE`), so a release unit gets everything a `make flash` unit
gets: the PREEMPT_RT kernel and modules restored over `apply_binaries.sh`
with `depmod`, the initrd regenerated, the NVMe initrd and vermagic gates,
the Super nvpmodel table, and the pre-seeded headless login (see
[Flash]({{ '/FLASH' | relative_url }}#what-make-flash-does)). The `SEED_*`,
`POWER_MODE_DEFAULT`, and `APX_TIMEOUT` variables pass through. In order it:

1. Refuses an incomplete release: one without `BUILD_MANIFEST.json`,
   `EXPECTED_VERMAGIC`, the kernel `Image`, the rootfs module tree, or the
   kernel build metadata `04_flash_nvme.sh` reads. A tarball packaged by an
   older `release.sh` lacks that metadata; re-package it.
2. Turns USB autosuspend off.
3. Stages this unit's `device.conf` (same options and `DEVICE_*`
   variables as `flash_one.sh`; `DEVICE` still sets the label, default
   `unnamed`).
4. Runs `04_flash_nvme.sh`, output mirrored to the terminal, and waits for
   APX to disappear. The staged `device.conf` is removed afterwards.
5. Appends a `FLASHED` (or `FLASH_FAIL`) row to `fleet_log.csv`.

There is no audit gate (it already ran inside `release.sh`) and no
post-flash validation; run `./scripts/05_post_flash_validate.sh` once the
unit has booted. This path has not yet been run on a device.

## Step 5, Per-device identity (automatic)

Every flashed device runs `personalize_first_boot.sh` as the FIRST
action in `jetson_first_boot.sh`. It:

1. Reads `/etc/jetson-av-fleet/device.conf` (staged for that unit by
   `flash_one.sh`, `flash_batch.sh`, `flash_release.sh`, or
   `flash_golden.sh`). If missing or without a hostname, derives one from
   the MAC (`jetson-` plus the last 6 hex chars).
2. Sets the hostname (`hostnamectl set-hostname …`) and updates
   `/etc/hosts`.
3. Regenerates SSH host keys. Without this, every device boots with the
   keys baked into the rootfs tarball, and SSH "host key changed"
   warnings cascade across the fleet.
4. If `STATIC_IP` was specified, writes a systemd-networkd file pinning
   the wired interface to that address.
5. Writes `/etc/jetson-av-personalized` (label, hostname, static IP,
   timestamp), the marker that makes re-runs no-op.

To inspect a device's identity:

```bash
ssh j@node-07 jetson-av-version
# or:
ssh j@node-07 jetson-av-version --json   # for scripts
```

This prints the kernel release, vermagic, the full BUILD_MANIFEST.json (commit,
toolchain, defconfig sha), and the personalization details. This is the
on-device provenance record: every device answers "what build are you?" over SSH.

## Step 6, Validate every device before declaring batch done

`flash_one.sh` (and therefore `flash_batch.sh`) ends with
`05_post_flash_validate.sh`, which:

- Pings `192.168.55.1`, opens SSH
- Runs the on-target `verify_tuning.sh` gauntlet (RT kernel, isolated
  cores, CMA, vermagic of `sl_zedx`/`metis`/`max9296`, cyclictest,
  hardware presence)
- Confirms `/usr/src/linux-headers-$(uname -r)/` is present (DKMS ready)
- Probes `/opt/av-env` and attempts the `axelera.runtime` (Voyager) and
  `torch` (CUDA) imports. Either failing fails validation, so this step
  fails until the first-boot service has provisioned `/opt/av-env`
  (offline from a baked wheelhouse, or once the device has internet; it
  re-runs each boot until done). On the provisioned reference device the
  venv-import step passes.
- Checks that nvpmodel reports a MAXN profile (or mode 0) and that no
  cooling device is engaged at idle
- Checks the ZED SDK and the `pyzed.sl` import; a missing ZED SDK is only
  a warning, but an installed SDK without `pyzed` fails

Exit 0 means the device passed the full gauntlet and gets `PASS` in
`fleet_log.csv`. Any other exit code records `VALIDATION_FAIL`. The
`build_sha256` column is the sha256 of the kernel `Image` on the build
host, and `kernel_release`/`vermagic` come from `BUILD_MANIFEST.json` and
`EXPECTED_VERMAGIC`. (`flash_release.sh` and `flash_golden.sh` write the
same columns with `FLASHED` / `FLASH_FAIL` and `FLASHED_FROM_GOLDEN`
instead.)

## Step 7, Audit trail

Two append-only files capture the entire fleet history:

- **`fleet_log.csv`**: every flash event:

  ```csv
  timestamp,operator,device_label,build_sha256,kernel_release,vermagic,result
  2026-05-06T17:45:00Z,j,av-01,abc123…,5.15.148-tegra,"… SMP preempt_rt …",PASS
  2026-05-06T18:01:33Z,j,av-02,abc123…,5.15.148-tegra,"… SMP preempt_rt …",VALIDATION_FAIL
  ```

- **`logs/STEP_MANIFEST.tsv`**: every pre/post-gated step across every
  invocation. See [Verification]({{ '/VERIFICATION' | relative_url }}).

Quick summary:

```bash
make fleet-status
```

## Operations recipes

### Re-flash a device that came back from the field

```bash
DEVICE=av-07 make flash-one
```

`personalize_first_boot.sh` runs again at the new first boot (the flash
wipes its marker). Without identity options the unit gets a MAC-derived
hostname. To restore its original hostname / static IP, pass them again:

```bash
DEVICE=av-07 DEVICE_HOSTNAME=node-07 DEVICE_STATIC_IP=192.168.10.7 make flash-one
```

### Audit which devices have which build

```bash
awk -F, 'NR > 1 {n[$4]++} END {for (s in n) print n[s], s}' fleet_log.csv | sort -rn
# → flash count per build_sha256 (kernel Image hash)
```

### Find a specific device by hostname

```bash
grep node-07 fleet_log.csv | tail -1
```

### Replay the build that flashed a device

`fleet_log.csv` records the kernel `Image` sha256, not the commit. Get
`git_head` from the device (`jetson-av-version`, which reads
`/etc/jetson-av-build.json`) or from the release's `manifest.json`.
Check out that commit on the build host and `make clean && make all`: the
reproducibility hooks (`SOURCE_DATE_EPOCH`, `LC_ALL=C`) are designed to
reproduce the same kernel `Image` SHA (see
[Build: Reproducibility]({{ '/BUILD' | relative_url }}#reproducibility)).
Compare it to the `build_sha256` column to confirm.

## Troubleshooting

### `make flash-batch` hangs on first device

The batch script calls `flash_one.sh` which calls `04_flash_nvme.sh`,
which auto-detects APX recovery mode with a 60s timeout. If your wiring is slow,
override:

```bash
APX_TIMEOUT=120 make flash-batch FLEET=fleet.csv
```

### Two devices appear with the same hostname

Either both flashed without a hostname AND have the same MAC (very
rare), both rows of `fleet.csv` name the same hostname, or
`personalize_first_boot.sh` failed. SSH in with the IP:

```bash
ssh j@<ip> 'cat /etc/jetson-av-personalized'
```

If the file is missing, re-run personalization. If it exists, the script
treats the device as done and exits, so remove the marker first:

```bash
ssh j@<ip> 'sudo rm -f /etc/jetson-av-personalized && sudo /home/j/personalize_first_boot.sh && sudo reboot'
```

### Release tarball builds but fails on the flash station

`release.sh` excludes `Linux_for_Tegra/source/` (except the three kernel
build metadata files `04_flash_nvme.sh` reads) and top-level `*.tbz2` files
to keep size down. The excludes are anchored to `Linux_for_Tegra/`, so
nothing inside `rootfs/` is dropped. The flash station only needs the
already-compiled kernel + rootfs + bootloader + tools.

- `flash_release.sh` stops at "Validate release tree": the tarball is
  incomplete, typically packaged by an older `release.sh`. Re-package it.
- Permission errors, or files under `rootfs/` owned by the wrong user:
  the tarball was extracted without `sudo`. Extract it again with
  `sudo tar xpzf`.
- Anything else a flash-station script needs from `source/` is a bug: file
  a report and include the `release-vX.Y.Z.manifest.json`.

### A device in the batch fails, what stays consistent?

The batch continues with the next device (`STRICT=0`). The failed
device:

- Has its row in `fleet_log.csv` with `VALIDATION_FAIL` (under the
  batch's `STRICT=0`, `flash_one.sh` carries on to validation and logging
  even if an earlier step failed)
- Has per-step logs under `logs/<timestamp>_*.log`
- Leaves no `device.conf` in the staged rootfs: `flash_one.sh` removes it
  after the flash step and on any exit, so the next row starts clean
- Was attempted to flash; the partition write may or may not have
  succeeded. Re-flash the same device label after fixing the issue:
  `DEVICE=av-07 make flash-one`

### How do I sign releases for chain-of-custody?

```bash
GPG_KEY=YOUR_KEY make release VERSION=v1.0.0
```

Produces `releases/release-v1.0.0.sig` (detached ASCII-armored). Verify
on the flash station:

```bash
gpg --verify release-v1.0.0.sig release-v1.0.0.tar.gz
```

The sha256 + signature + `manifest.json` together form your provenance
chain: signed manifest → tarball → kernel Image SHA → flashed device.

## Files this phase introduces

| Path | Purpose |
|---|---|
| `versions.env` (existing) | Pinned versions consumed by every script |
| `fleet.csv.example` | Template for `fleet.csv` |
| `fleet.csv` (gitignored) | Operator's fleet manifest |
| `fleet_log.csv` (gitignored) | Append-only flash history |
| `releases/` (gitignored) | Output of `make release` |
| `logs/` (gitignored) | Per-step logs + `STEP_MANIFEST.tsv` |
| `scripts/release.sh` | Build → tarball + sha + manifest + (optional sig) |
| `scripts/flash_release.sh` | Flash from a release tarball without source repo |
| `scripts/flash_one.sh` | Single-device flash + verify + log |
| `scripts/flash_batch.sh` | Loop over `fleet.csv` |
| `scripts/personalize_first_boot.sh` | Per-device hostname + SSH keys + static IP |
| `scripts/jetson-av-version` | On-target identity probe |
| `Makefile` targets `release / flash-one / flash-batch / fleet-status / fleet-init` | Operator interface |
