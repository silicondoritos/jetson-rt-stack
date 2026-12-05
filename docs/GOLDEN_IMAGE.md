---
title: Golden Image
layout: default
description: "Capture a fully-customized Jetson image post-first-boot and redeploy it bit-identical to N production units."
nav_order: 31
---

# Golden Image, Clone and Redeploy

Capture a fully configured Jetson (kernel, apps, ROS, models, tuning) as a golden image, then redeploy it bit-for-bit to N units. This differs from [Fleet]({{ '/FLEET' | relative_url }}): Fleet ships base firmware only, while this flow ships the entire post-customization disk state.

Status (2026-06-11): the capture and redeploy scripts in this flow are provided by the repo but have not yet been exercised end to end on a device. The flash and validation machinery they reuse (recovery-mode flash, `make verify`, `fleet_log.csv`) is the live-verified single-device path from [Fleet]({{ '/FLEET' | relative_url }}). The sections below describe what the scripts do.

## When to use which

| Flow | Captures | Distribute to | Use when |
|---|---|---|---|
| **`make release`** ([Fleet]({{ '/FLEET' | relative_url }})) | Base firmware (kernel, L4T rootfs, scripts) | Flash stations | First flashes, before any on-device customization |
| **`make clone-golden`** (this doc) | Entire NVMe state of a configured Jetson | Other Jetsons, after validation | After the golden Jetson is fully tested with apps, models, and ROS graphs, and you want bit-identical clones |

Use both in sequence: ship a release tarball to do the first flash on
the golden Jetson, then once it is validated, clone it and ship that to
the rest of the fleet.

## End-to-end workflow

```
┌──────────────────────────────────────────────┐
│ 1. Build & flash base image to Jetson #0     │
│      make ignite                              │
└──────────────────────────────────────────────┘
                   │
                   ▼
┌──────────────────────────────────────────────┐
│ 2. On Jetson #0 (the GOLDEN unit):           │
│      install Isaac ROS, models, packages     │
│      tune, fly, validate, soak-test           │
└──────────────────────────────────────────────┘
                   │
                   ▼
┌──────────────────────────────────────────────┐
│ 3. Jetson #0 still running, from host:       │
│      make clone-golden TAG=v1.0-validated    │
│    → seals #0 over USB SSH, #0 powers off    │
│    → you put #0 in APX recovery mode         │
│    → golden-images/golden-v1.0-validated-<ts>│
└──────────────────────────────────────────────┘
                   │
                   ▼
┌──────────────────────────────────────────────┐
│ 4. For Jetsons #1..N (recovery mode each):   │
│      make flash-golden GOLDEN=<name>         │
│         DEVICE=av-NN                         │
│    → bit-identical NVMe; at boot             │
│      personalize_first_boot.sh assigns       │
│      unique hostname, SSH host keys,         │
│      machine-id (no full first boot)         │
└──────────────────────────────────────────────┘
```

## Step 1, capture

```bash
# With the validated Jetson RUNNING and connected over USB-C (reachable as
# j@192.168.55.1), run:
make clone-golden TAG=v1.0-bench-validated

# Or directly:
./scripts/clone_golden.sh v1.0-bench-validated [--already-sealed | --no-seal]
```

`TAG` must be a single token with no spaces or `/`. Optional environment:
`GOLDEN_DIR` (default `golden-images/`), `APX_TIMEOUT` (default 60 s),
`GPG_KEY` (sign the manifest).

### Sealing: what makes clones re-personalize

A golden is captured after its own first boot, so its image carries both
markers: `/home/j/.jetson_initialized` (skips `jetson-first-boot.service`,
the full provisioning) and `/etc/jetson-av-personalized` (makes
`personalize_first_boot.sh` exit early). A clone must keep the first and
lose the second: no full re-provisioning, but its own hostname, SSH host
keys, and machine-id. And because `personalize_first_boot.sh` is normally
called only from the skipped first-boot service, the clone needs another
way to run it.

So before the capture `clone_golden.sh` seals the running golden over SSH:
it installs this repo's `personalize_first_boot.sh` on the golden (images
baked earlier lack the seal mode) and runs
`sudo /home/j/personalize_first_boot.sh --seal`, which:

- installs and enables `jetson-personalize.service`, a one-shot that runs
  `personalize_first_boot.sh` at boot until `/etc/jetson-av-personalized`
  exists (ordered like `jetson-first-boot.service`, and after it);
- removes `/etc/jetson-av-personalized`, the golden's
  `/etc/jetson-av-fleet/device.conf`, and the static-IP
  `/etc/systemd/network/10-jetson-av-*.network` file personalization wrote;
- flags `/etc/machine-id` for regeneration: on the clone,
  `personalize_first_boot.sh` writes a fresh random machine-id in place (the
  file is never left empty, so systemd does not treat the boot as a first
  boot);
- keeps `/home/j/.jetson_initialized` and the SSH host keys (personalization
  regenerates the keys on every clone; deleting them would leave a clone
  without sshd if anything failed before that);
- powers the golden off.

`sudo` on the golden may prompt for the password; the prompt is shown on
the terminal. Do not boot the sealed golden normally before the capture: it
would re-personalize itself and undo the seal. (After the capture it is
fine to boot it; it simply re-personalizes like a clone, with new host keys
and machine-id.)

`--already-sealed` skips the SSH step when you ran the seal on the golden
yourself (it is then already powered off; put it in recovery mode first).
`--no-seal` captures as-is, for a backup you will restore onto the SAME
unit; the manifest records `"sealed": false` and `flash_golden.sh` refuses
it without `--allow-unsealed`.

### What the script does

1. Confirms the L4T tools tree is present. Phase 1 must have run at least
   once on this host.
2. Seals the golden (above) unless `--already-sealed` or `--no-seal`, then
   asks you to put it in APX recovery mode and press ENTER.
3. Polls for APX for `APX_TIMEOUT` seconds (default 60); the step fails if
   the device does not appear.
4. Uses NVIDIA's `tools/backup_restore/l4t_backup_partitions.sh` when the
   extracted L4T R36.4.3 tree ships it, and falls back to
   `l4t_initrd_flash.sh --read` for trees that do not. (The canonical Backup & Restore page is indexed in
   [NVIDIA References]({{ '/NVIDIA_REFERENCES' | relative_url }}).)
5. Pulls back every partition image into
   `golden-images/golden-<TAG>-<TIMESTAMP>/`.
6. Checks that a rootfs image of at least 100 MB was captured, then writes
   `golden.manifest.json` (tag, capture time and mode, `sealed`,
   `BUILD_IDENTITY`, size, source board target and storage device, the full
   `BUILD_MANIFEST.json` embedded, git head and state) and
   `CHECKSUMS.sha256` (sha256 of every captured file).
7. Signs the manifest when `GPG_KEY=YOURKEY` is set.

Each step is pre- and post-verified through the same `step::run` framework
the rest of the pipeline uses (see [Verification Framework]({{ '/VERIFICATION' | relative_url }})).
Logs go to `logs/<timestamp>_*.log`.

### Variant: capture from staged rootfs (no hardware)

To snapshot the rootfs that was just baked, for example to back it up
before a risky modification, pass `--from-staged`:

```bash
make clone-golden TAG=v1.0-baseline STAGED=1
# or: ./scripts/clone_golden.sh v1.0-baseline --from-staged
```

This captures `Linux_for_Tegra/rootfs/` as `staged-rootfs.tar.gz` under the
same `golden-images/` directory, skipping the recovery-mode read. The
tarball keeps the rootfs's real file owners and leaves out any
`etc/jetson-av-fleet/device.conf` (per-unit). A staged rootfs has never
booted, so a staged golden needs no sealing (`"sealed": true` in its
manifest): its clones run the full first boot, which personalizes them. To
re-flash it, `make flash-golden` sees `capture_mode=staged` in the
manifest, **replaces** the current `Linux_for_Tegra/rootfs/` with the
tarball's contents, stages this unit's `device.conf`, and runs the standard
`04_flash_nvme.sh`.

## Step 2, list available goldens

```bash
make list-goldens
```

Prints every `golden-*/` directory with its tag, capture date, size,
and capture mode.

## Step 3, redeploy to other Jetsons

For each receiving Jetson:

1. Power off, enter APX recovery mode.
2. From host:
   ```bash
   make flash-golden GOLDEN=golden-v1.0-bench-validated-<ts> DEVICE=av-07
   # with a per-unit identity (same inputs as flash_one.sh / flash_batch.sh):
   make flash-golden GOLDEN=<name> DEVICE=av-07 DEVICE_HOSTNAME=node-07 DEVICE_STATIC_IP=192.168.10.7
   # or: ./scripts/flash_golden.sh <name> --device av-07 --hostname node-07 --static-ip 192.168.10.7 [--notes "..."]
   ```

The script:

1. Verifies `CHECKSUMS.sha256` against every file in the golden.
2. Verifies GPG signature if `golden.manifest.sig` is present and
   `gpg` is installed (set `GPG_VERIFY=0` to skip).
3. For a partition-image golden, refuses one whose manifest lacks
   `"sealed": true` (captured with `--no-seal`, or before sealing existed),
   because its clones would keep the golden's identity. `--allow-unsealed`
   overrides this, for restoring a backup onto the SAME unit only.
4. Polls for APX (`APX_TIMEOUT`, default 60 s).
5. For a partition-image golden: stages the images at
   `tools/kernel_flash/images/<board>/` where `l4t_initrd_flash.sh`
   expects them, runs `l4t_initrd_flash.sh --use-backup-image
   --external-device nvme0n1p1 …`, and waits up to 30 s for the receiving
   Jetson to reboot (APX disappears). For a staged golden: restores the
   rootfs tarball, stages this unit's `device.conf` into it, runs
   `04_flash_nvme.sh` (see above), and removes the `device.conf` again.
6. Partition-image golden with `--hostname`, `--static-ip`, or `--notes`:
   the images cannot be edited on the host, so the script waits (up to
   300 s) for the clone to answer on `192.168.55.1` and finish its own
   boot-time personalization, writes this unit's `device.conf` over SSH,
   removes the personalization marker, and re-runs
   `personalize_first_boot.sh` there. `sudo` on the clone may prompt for
   the password; the prompt is shown on the terminal.
7. Appends a row to `fleet_log.csv` with `result=FLASHED_FROM_GOLDEN`,
   the sha256 of the golden's manifest, and `golden:<name>` in the
   `kernel_release` column.

On a clone of a sealed golden, `jetson-first-boot.service` stays skipped
(the full provisioning is already in the image) and
`jetson-personalize.service` runs
[`personalize_first_boot.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/personalize_first_boot.sh)
at boot, which:
- writes a fresh `/etc/machine-id`,
- sets a unique hostname, derived from the MAC address, or from the
  unit's `device.conf` when one was applied (step 5 or 6 above),
- regenerates SSH host keys so clones do not share the golden's keys,
- writes a static IP via systemd-networkd when `STATIC_IP` is set.

On a clone of a staged golden, the full first boot runs and calls
`personalize_first_boot.sh` as on any fresh flash.

The bytes are bit-identical at flash time, but the device-specific
identity diverges at the clone's first boot, so the fleet has no SSH
host-key or machine-id collisions. Services that started before
personalization keep the old machine-id until the next boot, so reboot
each clone once after it has personalized.

## Step 4, validate the clone

Same as any other flash:

```bash
make verify          # SSH gauntlet against the receiving Jetson
ssh j@<ip> jetson-av-version
```

`flash_golden.sh` does not run validation itself; it prints a reminder to
wait about 90 s and then run `./scripts/05_post_flash_validate.sh`. Every
clone answers on `192.168.55.1` with its own host keys, so first drop the
previous unit's key from the validator's known-hosts file:
`ssh-keygen -f /tmp/jetson_known_hosts -R 192.168.55.1`
(`flash_one.sh` does this automatically).

Note: `make verify` includes a venv-import step against `/opt/av-env`.
That environment is provisioned by the first-boot service, from the baked
offline wheelhouse if present, otherwise once the device has internet
access. If the golden was captured before provisioning completed, the
venv-import step fails on the clone until the clone's first-boot service
finishes; the rest of the gauntlet still runs.

The clone reports the same build identity as the golden, recorded at
`/etc/jetson-av-build.json` and printed by `jetson-av-version`, plus the
personalization details from `/etc/jetson-av-personalized` (hostname,
static IP, timestamp).

## Layout under `golden-images/`

```
golden-images/                                  ← gitignored
├── golden-v1.0-bench-validated-20260507-101200/
│   ├── golden.manifest.json
│   ├── CHECKSUMS.sha256
│   ├── golden.manifest.sig                     ← only if GPG_KEY was set
│   ├── boot.img                                ← partition images (sample)
│   ├── kernel.img
│   ├── system.img.raw
│   ├── system.img.gz
│   └── … (everything l4t_backup_partitions emitted)
└── golden-v1.0-baseline-20260507-093400/
    ├── golden.manifest.json                    ← capture_mode=staged
    ├── CHECKSUMS.sha256
    └── staged-rootfs.tar.gz                    ← no partition images; tarball only
```

## Storage size

A typical golden for this platform:

- Just-flashed base image: ~3 GB compressed.
- Fully customized (Isaac ROS, Nav2, OpenCV-CUDA cache, models):
  ~8-14 GB.
- The tarball variant (`--from-staged`) is smaller because it excludes
  the bootloader partitions.

`golden-images/` is gitignored. Treat the directory as a release
artifact store, and keep it on a fast NAS or an S3 bucket for large
fleets.

## What's NOT in a golden

- **Per-device identity**: the seal removes the golden's personalization
  marker, `device.conf`, and static-IP network file, and flags machine-id
  for regeneration; each clone personalizes at boot (see Sealing above).
  The golden's SSH host keys are still inside the captured images (they
  are replaced on every clone, and on the golden itself the next time it
  boots), so treat `golden-images/` as sensitive.
- **Personalization config**: a unit's `device.conf` is per-device; give it
  to `flash_golden.sh` with `--hostname` / `--static-ip` / `--notes`
  (or the `DEVICE_*` variables).
- **Flight logs**: `/var/log/jetson-av/flights/` lives on the btrfs data
  partition, which exists only if `install_data_partition.sh` (Phase 5/7
  tooling, not part of the base flash) was run on the golden. The golden
  captures whatever is on NVMe at capture time, so
  decide whether to clone with or without past flight data. Wipe before
  cloning for a clean slate:
  `ssh j@golden 'sudo rm -rf /var/log/jetson-av/flights/*'`.

## Troubleshooting

### `l4t_backup_partitions.sh: not found`

The R36.4.3 tree may not include this script in every BSP archive. The
clone script falls back to `l4t_initrd_flash.sh --read` automatically.
If the fallback also fails, verify the BSP is intact:

```bash
ls $L4T_DIR/tools/kernel_flash/l4t_initrd_flash.sh
ls $L4T_DIR/tools/backup_restore/        # may not exist on every R36.x
```

### Capture takes 30+ minutes

Reading every NVMe partition at USB 2.0 RNDIS speeds is slow. Expect
20-45 min for a 16 GB partition. The progress bar in the `--showlogs`
output is the most useful indicator. Do not interrupt the process:
resume is not supported, and a partial read must be restarted.

### `flash_golden.sh` refuses: golden is not sealed

The golden was captured with `--no-seal` or before `clone_golden.sh`
sealed goldens, so every clone would boot as the golden (same hostname,
machine-id, and `device.conf`) and never re-personalize. Re-capture it:
boot the golden, then run `make clone-golden TAG=...` again (it seals by
default). Pass `--allow-unsealed` only to restore the backup onto the same
unit it came from.

### Receiving Jetson boots with "host key changed" warnings

Expected once per clone when your own `~/.ssh/known_hosts` still holds the
previous unit's key for the same address: remove it with
`ssh-keygen -R <address>`. If the clone still presents the golden's key,
`personalize_first_boot.sh` didn't run on it (check
`systemctl status jetson-personalize.service` and
`cat /etc/jetson-av-personalized`). SSH in via password (if enabled) and:

```bash
sudo rm /etc/jetson-av-personalized
sudo /home/j/personalize_first_boot.sh
sudo reboot
```

### Clones share storage UUIDs

`mkfs.btrfs -L jetson-av-data` runs only at `install_data_partition.sh`
time. The golden carries the original UUID. If you have multiple
clones on the same network and need distinct UUIDs (rare):

```bash
ssh j@av-07 'sudo btrfstune -U $(uuidgen) /dev/nvme0n1pN'
```

### Disk space, golden-images/ filled up

Each capture is ~3-14 GB, so roughly 10 captures reach ~100 GB. Prune
aggressively or move to S3:

```bash
make list-goldens                         # shows sizes
rm -rf golden-images/golden-old-*         # local prune
aws s3 sync golden-images/ s3://my-bucket/jetson-goldens/   # archive
```

## Provenance chain

For audit / compliance:

```
Source code → git commit → build → BUILD_MANIFEST.json
   ↓                                       ↓
release tarball → release.manifest.json → flashed to golden Jetson
                                                ↓
                                  on-device customization
                                                ↓
                              clone_golden → golden.manifest.json + CHECKSUMS + sig
                                                ↓
                                  flashed to fleet → fleet_log.csv per device
```

Every step carries a manifest, a sha256, and an optional GPG signature.
To answer "what code is on av-07?", follow the chain:

`fleet_log.csv` → golden manifest → release manifest → `BUILD_MANIFEST.json` → git_head

Each hop is independently verifiable, with no unaudited steps.
