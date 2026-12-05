---
title: Platform Resilience
layout: default
description: "Phase 7 hardening: systemd watchdog, persistent journald, kdump, security hardening, chrony time sync, brownout guard, PCIe AER, black-box recorder, btrfs data partition, telemetry failover."
nav_order: 20
---

# Platform Hardening (Phase 7)

Phase 7 adds operational hardening for field deployment: a hardware watchdog, persistent logging, time sync, network and SSH hardening, crash capture, and power/PCIe protection for the Metis NPU.

Phase 7 is optional. The baseline (Phases 1-4) flashes and boots without it. Install Phase 7 when you need the device to survive hangs, power sags, and link drops unattended.

Status (2026-06-11): Phase 7 is **installed and exercised live** on the reference device: platform resilience (systemd watchdog 30 s, persistent journald, /tmp on tmpfs, chrony, ufw with SSH allowed, sshd hardening), black-box recorder, brownout guard, PCIe AER monitor, telemetry failover (services installed; Iridium/router idle without hardware), and the btrfs data partition (loop-file mode, 200 GB). The MAVLink watchdog is installed but disabled until a flight controller is attached (`systemctl enable --now jetson-mavlink-watchdog`). The brownout guard supports `AXELERA_POWER_LIMIT_W=0` = no cap (full Metis power) while keeping the link-down watch. Note: activating tmp.mount wipes the ZED IMU daemon's socket. The installer now restarts the ZED chain automatically ([Troubleshooting]({{ '/TROUBLESHOOTING' | relative_url }}#h-7-zed-sdk-suddenly-fails-failed-to-connect-to-daemon-socket) H-7).

The components split into two groups:

- **General hardening** (sections 1-8): useful on any embedded Linux deployment, not platform-specific. Watchdog, journald, /tmp on tmpfs, logrotate, chrony, SSH/UFW hardening, NVMe SMART.
- **Vision-stack-specific** (sections 9-10): brownout guard, PCIe AER monitor, and the crash/security kernel config that backs them. Section 9 requires the Metis NPU.

Companion docs for the larger Phase 7 pieces: [Black-box recorder]({{ '/BLACKBOX' | relative_url }}), [Data partition]({{ '/DATA_PARTITION' | relative_url }}), and [Telemetry failover]({{ '/TELEMETRY_FAILOVER' | relative_url }}).

## What gets installed

[`scripts/install_uav_phase7.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_uav_phase7.sh) is the single entry point. `03_bake_rootfs.sh` stages it with its helpers under `/home/j/phase7/`, and the first-boot service runs it when that copy is present. To run it by hand: `sudo bash /home/j/phase7/install_uav_phase7.sh`. It runs seven install steps, each pre- and post-verified through `step::run` (see [Verification]({{ '/VERIFICATION' | relative_url }})); steps 5 and 6 are non-strict, so a failure there warns instead of aborting the run:

1. [`install_uav_resilience.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_uav_resilience.sh): core hardening plus the power and storage config files (this document and [Fine tuning]({{ '/FINE_TUNING' | relative_url }})).
2. [`install_blackbox.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_blackbox.sh): black-box recorder service. See [Black-box recorder]({{ '/BLACKBOX' | relative_url }}).
3. Brownout guard (inline): installs [`axelera_brownout_guard.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/axelera_brownout_guard.sh) as `jetson-brownout-guard.service`.
4. PCIe AER monitor (inline): installs [`jetson_pcie_aer_monitor.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/jetson_pcie_aer_monitor.sh) as `jetson-av-pcie-aer-monitor.service`. It forwards correctable, non-fatal, and fatal AER counter increases into the black-box event stream. See [Fine tuning]({{ '/FINE_TUNING' | relative_url }}) section 5.
5. [`install_data_partition.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_data_partition.sh): durable btrfs data partition. See [Data partition]({{ '/DATA_PARTITION' | relative_url }}).
6. [`install_telemetry_failover.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_telemetry_failover.sh): mavlink-router fan-out plus the Iridium failsafe relay. See [Telemetry failover]({{ '/TELEMETRY_FAILOVER' | relative_url }}).
7. MAVLink watchdog (inline): installs [`mavlink_watchdog.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/mavlink_watchdog.sh) as `jetson-mavlink-watchdog.service`, which flushes the black box on FCU heartbeat loss.

Marker file: `/etc/jetson-av-resilience-installed`.

## General hardening (sections 1-8)

These config files under `/etc/jetson-av/` are the single source of truth for cross-component coordination (see [Fine tuning]({{ '/FINE_TUNING' | relative_url }})). Each is written only if absent, so operator edits survive a re-run:

- `power.conf`: NVPMODEL, GPU/EMC caps, fan, Metis power cap. Baked into the image by `03_bake_rootfs.sh`; `install_uav_resilience.sh` writes a fuller default only when the file is missing.
- `storage.conf`: NVMe write cache policy (`install_uav_resilience.sh`).
- `blackbox.conf`: recorder cadence and topics (`install_blackbox.sh`).
- `brownout.conf`: PCIe ID and poll interval for the brownout guard (step 3), plus an optional per-unit Metis cap override (commented out by default, so the cap in `power.conf` applies).
- `mavlink-watchdog.conf`: heartbeat timeout and flush-on-loss switch (step 7).
- `expectations.conf`: optional driver-loaded loud-fail set read by `verify_tuning.sh`. No installer writes it; create it by hand when an airframe omits a component.

### 1. Hardware and systemd watchdog

```
/etc/systemd/system.conf.d/10-watchdog.conf
  RuntimeWatchdogSec=30s
  RebootWatchdogSec=2min
  ShutdownWatchdogSec=2min
```

systemd (pid 1) arms the Tegra hardware watchdog at `/dev/watchdog` with a 30 s timeout and pets it while it runs. If pid 1 stops responding (kernel hang, OOM cascade), the hardware resets the board instead of leaving the vehicle in a hung state. The two 2-minute values bound how long a reboot or shutdown may hang before the hardware forces the reset. Reboot once after install to activate the watchdog fully.

Mission-critical units also set a per-service `WatchdogSec`:

- `jetson-blackbox.service`: `WatchdogSec=120` (with `NotifyAccess=all`). [`jetson_blackbox.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/jetson_blackbox.sh) sends `systemd-notify WATCHDOG=1` from its main loop at least every 40 s (a third of the window, sooner when `FLUSH_INTERVAL` is shorter). If the loop wedges and systemd receives no keep-alive for 2 min, it kills and restarts the recorder, which opens a new flight directory.

To extend this to your own service, add `WatchdogSec=` to its unit and call `sd_notify(0, "WATCHDOG=1")` (or `systemd-notify WATCHDOG=1` from a shell script, with `NotifyAccess=all` in the unit) more often than that interval.

On a healthy recorder `systemctl show -p NRestarts jetson-blackbox.service` stays flat; it only rises on a watchdog kill, a crash, or a `MAX_FLIGHT_SIZE` rotation.

### 2. Persistent journald

```
/var/log/journal/        (created; was missing, so the journal lived in volatile /run/log/journal)
/etc/systemd/journald.conf.d/10-av.conf
  Storage=persistent
  SystemMaxUse=2G
  SystemKeepFree=4G
  SystemMaxFileSize=128M
  ForwardToSyslog=no
```

After this, `journalctl -b -1` shows the previous boot's logs. Without it, every reboot wipes the journal.

### 3. /tmp on tmpfs

Stock Ubuntu places `/tmp` on disk. On an autonomous platform that means continuous writes into the same NVMe sectors, which accelerates wear. The installer enables `tmp.mount` to mount `/tmp` as tmpfs (size=2G, nosuid/nodev/strictatime).

### 4. logrotate AV rules

`/etc/logrotate.d/jetson-av` rotates syslog, auth, and kern logs aggressively (7 days) and gives `/var/log/jetson-av/*.log` longer retention (30 days), since those are the AV-specific logs.

### 5. chrony NTP (and optional PTP)

The stock time source, systemd-timesyncd, is coarse. The installer adds the `0-2.pool.ntp.org` pools with `makestep 1.0 3` (step the clock sharply within the first 3 updates if it is off, then discipline smoothly) and `rtcsync`. It does not rewrite `/etc/chrony/chrony.conf`: when that file includes `/etc/chrony/conf.d` (`confdir`, as Ubuntu 22.04's does), the settings go in the drop-in `/etc/chrony/conf.d/10-jetson-av.conf`; otherwise only the lines the file lacks are appended to it. Accurate time is required to correlate logs across SLAM, inference, and the black-box recorder.

{: .important }
NTP only helps when the unit is online. The carrier has no RTC battery and cold-boots at 1970, and a 1970 clock stops the Metis NPU from coming up (`axl IRQ MSI timeout`). The image therefore bakes an **offline** clock guard that does not depend on Phase 7: `CONFIG_RTC_HCTOSYS_DEVICE="rtc1"` in the kernel, the `jetson-clock-floor` service and timers plus an `ExecStartPre` drop-in on `axsystemserver.service` (all running [`jetson_clock_floor.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/jetson_clock_floor.sh)), and a `/usr/lib/clock-epoch` build-date floor. The bake also appends Cloudflare/Google/NIST servers to the stock `chrony.conf`; Phase 7 keeps them, so chrony uses those servers, the distro pool, and the ntp.org pools. A unit that ran an older revision of this installer has a rewritten `chrony.conf` without them; re-add them by hand if you want them back. Full write-up: [Operations]({{ '/OPERATIONS' | relative_url }}#0-the-golden-rule-the-clock-must-be-sane--2020) and [Troubleshooting]({{ '/TROUBLESHOOTING' | relative_url }}#h-13-metis-enumerates-in-lspci-but-axl-irq-msi-timeout-floods-dmesg) H-13.

With a GPS PPS source, hook it via `gpsd` and add to `chrony.conf`:

```
refclock SHM 0 refid GPS precision 1e-1 noselect
refclock PPS /dev/pps0 refid PPS lock GPS prefer
```

### 6. SSH hardening

```
/etc/ssh/sshd_config.d/10-av-hardening.conf
  PasswordAuthentication no
  PermitRootLogin no
  ChallengeResponseAuthentication no
  KbdInteractiveAuthentication no
  ClientAliveInterval 60
  ClientAliveCountMax 2
```

Push operator public keys into `/home/j/.ssh/authorized_keys` at bake time or through your fleet provisioning workflow. With password auth off, an unprovisioned device on the LAN cannot be reached over SSH, which removes the cleartext-password attack surface.

### 7. UFW firewall

```
ufw --force reset
ufw default deny incoming
ufw default allow outgoing
ufw allow ssh
ufw allow 7400:7500/udp     # FastDDS multicast (ROS 2)
ufw allow 14550/udp         # MAVLink (FCU bridge default)
ufw --force enable
```

The installer starts from `ufw --force reset`, so any rules added before a re-run are wiped; re-apply them afterwards. Add deployment-specific rules (RTSP, telemetry relay) before flying. The UFW policy persists across reboot.

### 8. NVMe SMART

`smartmontools` is enabled and started so you can poll SSD wear, temperature, and remaining life:

```bash
sudo smartctl -a /dev/nvme0n1
sudo nvme smart-log /dev/nvme0
```

Add a periodic check to your monitoring stack. On this platform the NVMe drive is the single most likely physical-failure point.

## Vision-stack-specific hardening (sections 9-10)

Section 9 depends on the Metis NPU. Do not install the brownout guard unless Phase 5 and the Metis driver are active.

### 9. Brownout guard (Axelera Metis)

The Metis NPU can spike to its datasheet peak of ~23 W (23.1 W verified) under full INT8 load. On battery through a DC-DC converter, those spikes can sag the rail enough to brown out the PCIe link, at which point the device disappears from `lspci` and inference stops.

[`axelera_brownout_guard.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/axelera_brownout_guard.sh) runs as `jetson-brownout-guard.service`:

1. At start: applies `axdevice --set-power-limit <W>` (18 W by default) and logs which file the value came from. The first of these that is set wins: `AXELERA_POWER_LIMIT_W` in `/etc/jetson-av/brownout.conf` (per-unit override, commented out in the file the installer writes), then `METIS_POWER_CAP_W` in `/etc/jetson-av/power.conf` (baked from `CONFIG_METIS_POWER_CAP_W`), then the legacy `AXELERA_POWER_LIMIT_W` in `power.conf`, then 18 W. A value of `0` skips the cap entirely (full Metis power) but keeps the link watch below.
2. Every 5 s (`POLL_INTERVAL`): polls `lspci -d 1f9d:` for the Metis device (Axelera AI vendor `1f9d`, device `1100`).
3. On disappearance: emits a black-box event (`metis_lost`) and writes `1` to `/sys/bus/pci/rescan` to try to retrain the link (`metis_rescan_ok` if that brings it back).

Tune the cap for your power architecture (`CONFIG_METIS_POWER_CAP_W` at build time, or `METIS_POWER_CAP_W` in `power.conf` on the device). A `brownout.conf` written by an older installer has an active `AXELERA_POWER_LIMIT_W=18` line that still wins; comment it out to let `power.conf` apply. 18 W is a carrier brownout-budget ceiling, not the device draw (typical application power is 3.5-9 W); raising the cap toward the ~23 W datasheet peak assumes a supply that can absorb the full spike.

### 10. Kernel CONFIG additions

These are already in the AV defconfig ([`scripts/01_extract_and_patch.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/01_extract_and_patch.sh)):

```
CONFIG_KEXEC=y                   # kdump capability
CONFIG_KEXEC_FILE=y
CONFIG_CRASH_DUMP=y
CONFIG_PROC_VMCORE=y
CONFIG_SECURITY=y
CONFIG_SECURITY_YAMA=y
CONFIG_SECURITY_LOCKDOWN_LSM=y
CONFIG_AUDIT=y
CONFIG_SECURITY_APPARMOR=y
CONFIG_DEFAULT_SECURITY_APPARMOR=y
CONFIG_LSM="lockdown,yama,integrity,apparmor"
CONFIG_TCG_TPM=y
CONFIG_TCG_TIS=y
CONFIG_HW_RANDOM_TPM=y
```

They enable kdump (full crash-dump capture with `kdump-tools`), Yama LSM (`ptrace_scope=1` enforced), Lockdown LSM (blocks live kernel patching once active), AppArmor as the default LSM (snapd and snaps require it), and the TPM TIS interface for hardware RNG and attestation on carriers that have a TPM.

## Verification on a flashed device

```bash
# All Phase 7 services present?
systemctl --no-pager --type=service \
    list-unit-files 'jetson-*.service' tmp.mount

# Watchdog active?
systemctl show -p RuntimeWatchdogUSec   # expect RuntimeWatchdogUSec=30s
ls /dev/watchdog*

# Persistent journal?
ls /var/log/journal/                    # populated, not empty
journalctl --disk-usage

# Time sync?
date                                    # must be >= 2020; 1970 breaks the Metis
chronyc sources                         # shows ^* on the primary source (online only)
chronyc tracking                        # offset typically <100 ms
systemctl list-timers 'jetson-clock-floor*'   # offline clock guard (baked, not Phase 7)

# Firewall?
sudo ufw status verbose

# Marker?
cat /etc/jetson-av-resilience-installed
```

From the host, `make verify` runs the full post-flash gauntlet ([`scripts/05_post_flash_validate.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/05_post_flash_validate.sh)) over SSH, which covers these checks. A return code of 0 means the gauntlet passed. Note: if the device's first boot ran offline, `/opt/av-env` is not yet provisioned and the gauntlet's venv-import step fails. The first-boot service re-runs each boot and completes provisioning once the device gets a network connection; until then, expect that step to fail.

## Disabling components

Each piece is independently controllable through systemd:

```bash
# Disable the brownout guard (for example, on a wall-powered dev unit)
sudo systemctl disable --now jetson-brownout-guard.service

# Lower the journald cap (for example, on a small SSD)
sudo sed -i 's/SystemMaxUse=2G/SystemMaxUse=512M/' \
    /etc/systemd/journald.conf.d/10-av.conf
sudo systemctl restart systemd-journald
```

To skip Phase 7 at first boot (for example, while debugging):

```bash
sudo SKIP_PHASE7=1 /home/j/jetson_first_boot.sh
```

Note: [`jetson_first_boot.sh`](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/jetson_first_boot.sh) does not yet honor `SKIP_PHASE7`. Add the check before relying on it.

## Verify framework

Every Phase 7 install step runs through `step::run` (see [Verification]({{ '/VERIFICATION' | relative_url }})), which appends one tab-separated row per step (timestamp, step, phase, result, duration in seconds, log path) to `STEP_MANIFEST.tsv`. Illustrative rows:

```
2026-05-06T18:32:01+00:00  Install platform resilience  resilience  PASS  62  logs/..._install_platform_resilience.log
2026-05-06T18:33:03+00:00  Install black-box recorder   resilience  PASS  18  logs/..._install_black-box_recorder.log
2026-05-06T18:33:21+00:00  Install brownout guard       resilience  PASS  8   logs/..._install_brownout_guard.log
```

Per-step logs and the manifest land in `logs/` under the repo root. For the baked copies run from `/home/j/phase7/`, that resolves to `/home/j/logs/`. To bundle logs for support from the host, run `make logs`.
