---
title: Telemetry Failover
layout: default
description: "Doodle Labs primary + RockBLOCK 9704 Iridium IMT secondary failover wired through mavlink-router with automatic switchover."
nav_order: 23
---

# Telemetry Failover: Doodle Labs Primary + Iridium IMT Failsafe

## Purpose

Keep a telemetry link to the ground control station (GCS) when the primary radio drops. The Doodle Labs Helix mesh radio is the high-bandwidth primary. The RockBLOCK 9704 Iridium IMT modem is the low-bandwidth failsafe over satellite, independent of line of sight to the GCS.

This stack is pure userspace. The only kernel dependency is `CONFIG_USB_SERIAL_FTDI_SIO=m`, set in the AV defconfig (see [01_extract_and_patch.sh:300](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/01_extract_and_patch.sh#L300)), so the RockBLOCK 9704 enumerates as `/dev/ttyUSB0` over FTDI USB-serial. The installer is [install_telemetry_failover.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_telemetry_failover.sh), run as part of Phase 7 ([install_uav_phase7.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_uav_phase7.sh), step 6, non-strict; see [Platform Resilience]({{ '/UAV_RESILIENCE' | relative_url }})).

The primary radio attaches over Ethernet. The on-board Intel AX210 Wi-Fi (M.2 Key-E) is not part of this stack, and on the reference carrier its PCIe C1 lane never trains, so do not plan a telemetry path over it ([Troubleshooting]({{ '/TROUBLESHOOTING' | relative_url }}#f-14-intel-ax210-wi-fi-bring-up-iwlwifi-m2-key-e--pcie-c1) F-14).

Status (2026-06-11): the installer has run on the reference device: `jetson-av-mavlink-router.service` and `jetson-av-iridium-relay.service` are installed and correctly idle (no Doodle Labs radio, RockBLOCK modem, or flight controller attached; the operator plans a Pixhawk). End-to-end failover remains unverified until that hardware arrives. The sections below describe what the installer sets up and how the stack behaves on hardware.

## Architecture

```
                    ┌────────────┐
   FCU (Pixhawk 6X) │ TELEM UART │  /dev/ttyTHS1  @ 921600
                    └─────┬──────┘
                          │
                          ▼
              ┌────────────────────────┐
              │    mavlink-router      │  /etc/jetson-av/mavlink-router.conf
              │  (fan-out daemon)      │
              └────┬───────┬────────┬──┘
                   │       │        │
        ┌──────────┘       │        └─────────────┐
        ▼                  ▼                      ▼
   UDP :14550        TCP :5760             UDP :14540 (local)
   ┌───────────┐    ┌──────────┐          ┌───────────┐
   │ Doodle    │    │ Iridium  │          │  MAVROS   │
   │ Labs      │    │ IMT      │          │  (ROS 2)  │
   │ Helix     │    │ relay    │          └───────────┘
   │ → GCS     │    │ → modem  │
   └───────────┘    └──────────┘
                           │
                           ▼
                    /dev/ttyUSB0
                    RockBLOCK 9704
                    (Iridium IMT)
                           │
                           ▼
                  Iridium constellation
                           │
                           ▼
                  GCS via Rock7 webhook
```

mavlink-router takes one input (the FCU UART) and fans out to multiple endpoints. Each endpoint is independent by design: if the Doodle Labs link goes down, the Iridium relay continues to read from the same local TCP server. The link monitor also reads that TCP server and treats a HEARTBEAT from system id 255 (the GCS) as proof the primary link is up. This switchover path has not been exercised on the current device.

## Components installed by the script

| Component | Path | What it does |
|---|---|---|
| `mavlink-router` | `/usr/bin/mavlink-routerd` (apt) or `/usr/local/bin/mavlink-routerd` (source build) | Fan-out daemon (apt package, or built from source if apt has none). The installer writes whichever path `command -v` finds into the unit's `ExecStart=`. |
| Router config template | `/etc/jetson-av/mavlink-router.conf` | Endpoints (FCU UART + GCS UDP + local TCP/UDP); `envsubst` renders it to `/run/mavlink-router.conf` at each service start |
| Main config | `/etc/jetson-av/telemetry-failover.conf` | Tunables |
| Iridium relay | `/usr/local/bin/jetson-av-iridium-relay` | Pulls from TCP :5760, sends IMT packet via JSPR JSON to `/dev/ttyUSB0` |
| Link monitor | `/usr/local/bin/jetson-av-link-monitor` | Watches for GCS heartbeats (system id 255), writes `ok` or `degraded` to `/run/jetson-av-link-state` |
| Router service | `jetson-av-mavlink-router.service` | systemd unit; `Restart=always` |
| Iridium service | `jetson-av-iridium-relay.service` | systemd unit; `Wants=`/`After=` router + monitor |
| Link monitor service | `jetson-av-link-monitor.service` | systemd unit |

The installer enables all three units but does **not** start them: wire the FCU UART and the modem, review the config below, then start them (see [Verify on the device](#verify-on-the-device)).

## Configuration (the only file you typically edit)

`/etc/jetson-av/telemetry-failover.conf` (written only if absent, so edits survive a re-run). The installer writes these values for the reference wiring:

```sh
# Pixhawk TELEM2 to Jetson UART1; verify with: dmesg | grep tty
FCU_TTY=/dev/ttyTHS1
FCU_BAUD=921600
# GCS reachable via Doodle Labs Helix
PRIMARY_GCS_HOST=192.168.10.1
PRIMARY_GCS_PORT=14550
# 9704 (current); 9603/9602 legacy AT path also supported
IRIDIUM_MODEL=9704
# RockBLOCK 9704 (FTDI USB-serial); 9602/9603 use /dev/ttyACM0
IRIDIUM_TTY=/dev/ttyUSB0
# 230400 for the 9704; 19200 for the 9602/9603
IRIDIUM_BAUD=230400
# Cadence (seconds) when the primary is healthy / down
SBD_INTERVAL_NORMAL=60
SBD_INTERVAL_DEGRADED=15
# Seconds without a GCS heartbeat before the link is "degraded"
PRIMARY_TIMEOUT=10
```

Keep comments on their own lines. The router unit loads this file as a systemd `EnvironmentFile=`, which does not strip a trailing `# comment`. The Python relay and link monitor do ignore an unquoted trailing ` # comment`, but the router would not.

`/dev/ttyTHS0` is the debug console on this carrier, never the FCU. The installer picks `FCU_TTY`/`FCU_BAUD` for a new file in this order (first one set wins):

1. `FCU_TTY` / `FCU_BAUD` in the installer's environment, for example `sudo FCU_TTY=/dev/ttyTHS2 bash install_telemetry_failover.sh`.
2. `/etc/jetson-av/fcu.conf`, if present (`FCU_TTY=` / `FCU_BAUD=` lines).
3. `CONFIG_FCU_TTY` / `CONFIG_FCU_BAUD`, only when the installer runs from a repo checkout that has a `.config`. The staged copy under `~/phase7` on the device has none, so `make menuconfig` values do not reach it yet.
4. `FCU_TTY_DEFAULT` / `FCU_BAUD_DEFAULT` from `versions.env` (same caveat: not staged to the device).
5. `/dev/ttyTHS1` at 921600 (Pixhawk TELEM2 to Jetson UART1).

Confirm the mapping with `dmesg | grep tty` before a mission. An existing file is never rewritten; if it still has `FCU_TTY=/dev/ttyTHS0` (written by an older installer), the installer logs a warning and you should edit it by hand.

After edits:

```bash
sudo systemctl restart jetson-av-mavlink-router.service \
                       jetson-av-link-monitor.service \
                       jetson-av-iridium-relay.service
```

## Cadence and packet contents

The Iridium relay sends a binary packet every `SBD_INTERVAL_NORMAL` seconds (default 60s) when the primary link is healthy, and every `SBD_INTERVAL_DEGRADED` seconds (default 15s) when degraded.

The payload is a fixed 38-byte little-endian struct (`struct.pack("<IiiifffffH", ...)`); a packet is only sent once at least one `GLOBAL_POSITION_INT` has arrived. The fields, in order:

| Field | Type | Source MAVLink message |
|---|---|---|
| timestamp_unix | uint32 | `time.time()` |
| latitude_e7 | int32 | `GLOBAL_POSITION_INT.lat` |
| longitude_e7 | int32 | `GLOBAL_POSITION_INT.lon` |
| altitude_mm | int32 | `GLOBAL_POSITION_INT.alt` |
| roll_rad | float32 | `ATTITUDE.roll` |
| pitch_rad | float32 | `ATTITUDE.pitch` |
| yaw_rad | float32 | `ATTITUDE.yaw` |
| voltage_v | float32 | `SYS_STATUS.voltage_battery / 1000` |
| current_a | float32 | `SYS_STATUS.current_battery / 100` |
| throttle | uint16 | `RC_CHANNELS.chan3_raw` |

Iridium IMT billing depends on the active plan. Mobile-originated traffic is metered per message, so cadence drives cost directly. A 30-minute flight at the 60s normal cadence sends about 30 packets; at the 15s degraded cadence it sends about 120. Set `SBD_INTERVAL_NORMAL` and `SBD_INTERVAL_DEGRADED` to match your plan and budget, and confirm current per-message pricing with your IMT provider.

To extend the packet (for example airspeed, GPS satellite count, or flight mode), edit [jetson-av-iridium-relay](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_telemetry_failover.sh): the `struct.pack(...)` call in `pack_payload()` is the only place to change.

## Verify on the device

These checks apply once [install_uav_phase7.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_uav_phase7.sh) has been run on the device. On the reference device the installer has run and the services are in place; without the radio, modem, and FCU attached they sit idle, so the link-state and SBD checks below only become meaningful once that hardware is connected.

```bash
# Start them (the installer enables but does not start them)
sudo systemctl start jetson-av-mavlink-router.service \
                     jetson-av-link-monitor.service \
                     jetson-av-iridium-relay.service

# Services healthy?
systemctl is-active jetson-av-mavlink-router.service \
                    jetson-av-link-monitor.service \
                    jetson-av-iridium-relay.service

# Router stats and FCU UART errors
journalctl -u jetson-av-mavlink-router.service -f

# Current link state (ok | degraded)
cat /run/jetson-av-link-state

# See SBD packets being sent (relay prints "queued SBD packet (38b)" and emits an "sbd_sent" event per packet)
journalctl -u jetson-av-iridium-relay.service -f

# Talk to the FCU directly via the local TCP server
nc 127.0.0.1 5760 | xxd | head     # raw mavlink stream
```

## Black-box integration

Both daemons emit events into `/var/run/jetson-av-events` (only when the pipe exists, that is, when the recorder is running). The
black-box recorder, when installed, drains the pipe into the per-flight `events.jsonl`:

```jsonl
{"src":"link_monitor","e":"primary_lost","v":"15"}
{"src":"iridium_relay","e":"sbd_sent","v":38}
{"src":"link_monitor","e":"primary_recovered","v":"1"}
```

A post-flight forensic review can therefore correlate exactly when the link dropped, when failover started, and which telemetry packets made it out over Iridium. See [Black-Box]({{ '/BLACKBOX' | relative_url }}) for the recorder.

## Troubleshoot

### "no /dev/ttyUSB0" at install time

The 9704 uses FTDI USB-serial and needs `CONFIG_USB_SERIAL_FTDI_SIO=m`. Confirm the kernel config and the device:

```bash
zcat /proc/config.gz | grep CONFIG_USB_SERIAL_FTDI_SIO
# expect: CONFIG_USB_SERIAL_FTDI_SIO=m
modprobe ftdi_sio 2>&1
lsusb | grep FTDI
```

The config ships in the AV defconfig (see [01_extract_and_patch.sh:300](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/01_extract_and_patch.sh#L300)). If it is missing, add it to the defconfig and rebuild the kernel.

If the modem is on the USB-C port and the console floods with `tegra-xudc ... PORTSC = 0xffffffff`, the image predates the baked USB-C keepawake udev rule: see [Troubleshooting]({{ '/TROUBLESHOOTING' | relative_url }}#f-13-anything-plugged-into-usb-c-storms-the-log-and-wedges-the-console) F-13.

### Iridium relay cannot connect to mavlink-router

The relay retries every 5 s. Confirm the router is up with `systemctl status jetson-av-mavlink-router.service`, then check `journalctl -u jetson-av-mavlink-router.service` for FCU UART errors. If the unit fails with `status=203/EXEC`, check that its `ExecStart=` path matches `command -v mavlink-routerd` and re-run the installer after installing mavlink-router. (The `Log = /var/log/jetson-av/mavlink-router.log` line in the router config is mavlink-router's flight-log location, written only while the vehicle is armed, not its error log.)

### RockBLOCK 9704 SDK not found

The relay loads the Rock7 RockBLOCK-9704 Python SDK lazily. If the SDK is absent, the relay logs the install instruction and the module names it tried, emits an `sdk_missing` event, and exits; systemd restarts it every 10 s (`RestartSec=10`) until the SDK is present. Install the SDK on the device:

```bash
pip install rockblock9704   # Rock7 SDK; JSPR JSON protocol
```

The relay runs under the system `python3`, so install the SDK where that interpreter (as root) can import it. If the SDK exposes a different module or class name, add it to the `candidates` tuple in `/usr/local/bin/jetson-av-iridium-relay`.

### Iridium link is up but the GCS receives no packets

Verify the IMT account is active and the modem has a clear sky view of the antenna. Check for send errors with `journalctl -u jetson-av-iridium-relay.service`.

### Cost runs hot

The default `SBD_INTERVAL_NORMAL=60` is conservative. Raise it to `300` (5 minutes) for slow-changing missions. `SBD_INTERVAL_DEGRADED=15` is aggressive: `30` halves the message rate during degraded periods. Edit `/etc/jetson-av/telemetry-failover.conf` and restart the services.

### Doodle Labs link goes flaky without fully dropping

`PRIMARY_TIMEOUT=10` can flap between ok and degraded. Increase it to `30` to dampen the state change.

## Not yet implemented

- Cellular failsafe (M.2 LTE/5G modem). The kernel already has `CONFIG_USB_USBNET=m` and `CONFIG_USB_NET_RNDIS_HOST=m` (see [01_extract_and_patch.sh:303](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/01_extract_and_patch.sh#L303)), but the systemd-networkd config is not automated. Configure it manually by dropping `/etc/systemd/network/30-cellular.network` per the modem vendor.
- MAVLink over MQTT for IoT-style telemetry tunneling. Stretch goal.
- Bidirectional GCS commands over Iridium mobile-terminated (MT) traffic. The current relay is mobile-originated only. The RockBLOCK supports MT, but this script does not yet wire it in.
- Adaptive cadence based on flight phase. Cadence is fixed by config today. A future version could derive it from `MISSION_CURRENT` or `EXTENDED_SYS_STATE` to send aggressively only during cruise.
