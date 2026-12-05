---
title: Verification Framework
layout: default
description: "How the step::run pre/post-gate framework works and how to write new verification checks for build, flash, and runtime phases."
nav_order: 41
---

# Verification Framework

Every step runs as pre-check, then execute, then post-check, with a per-step log and an append-only manifest. This page explains the framework in [verify.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/lib/verify.sh) and how to write new checks for the build, flash, and runtime phases; it is written for anyone authoring or modifying pipeline scripts. Operators reading the audit trail during fleet flashing should start at [Fleet: Step 7, Audit trail]({{ '/FLEET' | relative_url }}#step-7-audit-trail).

## Concepts

A **step** is one unit of work: extract a tarball, install a package,
flash a partition, register a service. Every step has three functions:

- **`pre_fn`**: assert the preconditions (file exists, command available,
  expected state). Returns 0 if OK, non-zero if not.
- **`exec_fn`**: perform the work. Returns 0 on success.
- **`post_fn`**: assert the postconditions (artifact produced, service
  active, value present). Returns 0 if achieved.

The `step::run` function in [verify.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/lib/verify.sh) glues them together:

```
log section banner, log step start
run pre_fn    -> record PRE_FAIL and stop if preconditions are broken
run exec_fn   -> record EXEC_FAIL on failure (post-check still runs, for forensics, but does not gate)
run post_fn   -> record POST_FAIL if the work did not reach the target state
record PASS and the duration when all three succeed
```

Each step appends one row to `logs/STEP_MANIFEST.tsv` with one of five
results: `PASS`, `SKIPPED`, `PRE_FAIL`, `EXEC_FAIL`, or `POST_FAIL`.
The `phase` column is the script's `PHASE` variable (`unknown` if unset).

Per-step output is captured to `logs/<YYYYMMDD-HHMMSS>_<slug>.log`, where
the slug is the lower-cased step name with spaces, `/`, and `:` turned into
`_`. The manifest at `logs/STEP_MANIFEST.tsv` is append-only TSV, for
example after a `make release` run:

```
timestamp        step                      phase    result    duration_s    log_path
2026-05-06T...   Validate built workspace  release  PASS      …             /…/logs/…_validate_built_workspace.log
2026-05-06T...   Pre-flash audit gate      release  PASS      …             /…/logs/…_pre-flash_audit_gate.log
2026-05-06T...   GPG sign release          release  SKIPPED   0             (none)
```

## Switches

| Env var | Default | Effect |
|---|---|---|
| `DEBUG` | `0` | `1` enables `bash -x` tracing inside the per-step log |
| `DRY_RUN` | `0` | `1` runs pre+post but skips execute (planning mode) |
| `STRICT` | `1` | `1` aborts the entire script on any step failure; `0` continues, accumulates, summarizes at end. Scripts also set `STRICT=0` per step for non-critical steps. |
| `STEP_LOG_DIR` | `$REPO_ROOT/logs` | where per-step logs land |
| `STEP_MANIFEST` | `$STEP_LOG_DIR/STEP_MANIFEST.tsv` | the audit trail |
| `NO_COLOR` | `0` | `1` disables ANSI color (already auto-off when stdout is not a TTY) |
| `NO_EXIT` | `0` | `1` makes `log::fail` print but not exit (rare; for tests) |

`NO_COLOR` and `NO_EXIT` are read by [log.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/lib/log.sh); the
rest are read by [verify.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/lib/verify.sh).

Examples:

```bash
DEBUG=1 ./scripts/install_uav_phase7.sh        # verbose trace into log
DRY_RUN=1 ./scripts/release.sh v1.0.0          # plan only, no work done
STRICT=0 ./scripts/install_av_phase5.sh        # don't abort on first failure
NO_COLOR=1 ./scripts/00_doctor.sh > preflight.txt   # plain text for piping
```

## Authoring a new step-driven script

```bash
#!/bin/bash
set -u
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$HERE/lib/config.sh"
. "$HERE/lib/log.sh"
. "$HERE/lib/verify.sh"
. "$HERE/lib/checks.sh"

PHASE=mything                # tag every step with a phase

pre_thing()  { check::file_exists /etc/something; }
exec_thing() { do_real_work; }
post_thing() {
    check::service_active mything &&
    check::file_exists /var/run/mything.pid
}

step::run "Install mything" pre_thing exec_thing post_thing
step::summary
```

Source order matters: `verify.sh` refuses to load unless `config.sh` and
`log.sh` were sourced first. `step::summary` prints the pass/fail/skip tally
and returns non-zero if any step failed.

`check::*` is a library of common assertions (see [checks.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/lib/checks.sh)):

- File / dir: `file_exists`, `dir_exists`, `blockdev_exists`, `dir_nonempty`,
  `executable`, `file_contains`, `file_not_contains`, `file_size_gt`
- Command / package: `command_exists`, `package_installed`,
  `python_module_importable`
- Kernel / module: `module_loaded`, `vermagic_matches_running`,
  `kernel_cmdline_has`, `config_y`
- PCIe / USB / hardware: `pci_device_visible`, `usb_device_visible`
- systemd: `service_active`, `service_enabled`
- Network: `host_pingable`, `tcp_open`
- Numeric: `value_gt`, `value_eq`
- Placeholders: `true`, `false` (for steps with no meaningful pre- or post-check)

If you need a new check, add it to [checks.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/lib/checks.sh)
rather than inlining it in the script. It is likely useful elsewhere.

## Skipping a step intentionally

```bash
if [ -z "$GPG_KEY" ]; then
    step::skip "GPG sign release" "GPG_KEY not set"
else
    step::run "GPG sign release" pre_sig exec_sig post_sig
fi
```

Skipped steps appear in the manifest as `SKIPPED` so later audits know
the difference between "didn't run" and "ran and passed".

## Reading the manifest later

```bash
column -t -s $'\t' logs/STEP_MANIFEST.tsv | tail -50

# Just the failures:
awk -F'\t' '$4 != "PASS" && $4 != "SKIPPED" && NR>1 {print}' logs/STEP_MANIFEST.tsv

# Total time spent in a phase:
awk -F'\t' '$3=="build" {s += $5} END {print s, "seconds"}' logs/STEP_MANIFEST.tsv
```

## Where the framework is used

| Script | Pre/post-gated steps |
|---|---|
| [release.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/release.sh) | workspace check, audit, stage tree, tar, sha+manifest, sign, cleanup |
| [flash_release.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/flash_release.sh) | release integrity, recovery detect, USB tuning, RNDIS udev, prereqs, apply_binaries, l4t_initrd_flash, fleet log |
| [flash_one.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/flash_one.sh) | audit, flash, settle, validate, fleet log |
| [install_uav_phase7.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_uav_phase7.sh) | resilience, blackbox, brownout guard, PCIe AER monitor, data partition, telemetry failover, MAVLink watchdog |
| [install_av_phase5.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_av_phase5.sh) | OpenCV-CUDA, OpenGL/CUDA verify, ROS+Isaac+Nav2+MAVROS, ZED ROS 2 wrapper, mission inference, mission service |
| [build_opencv_cuda.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/build_opencv_cuda.sh) | cache hit, deps, sources, build, package |

The framework also drives [clone_golden.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/clone_golden.sh)
and [flash_golden.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/flash_golden.sh) (the
[golden-image flow]({{ '/GOLDEN_IMAGE' | relative_url }})), [install_av_stack.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_av_stack.sh),
[install_zed_ros2_wrapper.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_zed_ros2_wrapper.sh),
[install_mission_inference.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_mission_inference.sh),
[install_telemetry_failover.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_telemetry_failover.sh),
and [install_data_partition.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/install_data_partition.sh).

The Phase 1 through 4 scripts ([01_extract_and_patch.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/01_extract_and_patch.sh),
[02_build_kernel.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/02_build_kernel.sh), and the rest) are
not step-driven yet. They carry their own audit gates ([pre_flash_audit.sh](https://github.com/silicondoritos/jetson-rt-stack/blob/main/scripts/pre_flash_audit.sh),
`verify_vermagic.sh`) instead. Retrofit them incrementally without breaking anything.

## Bundling for support

A failed step's log lives at `logs/<timestamp>_<slug>.log`. `make logs`
(`gather_logs.sh`) produces `support-bundle-<timestamp>.tar.gz` at the repo
root with the build and flash logs, `EXPECTED_VERMAGIC`,
`BUILD_MANIFEST.json`, the staged defconfig and extlinux template, a rootfs
vermagic snapshot, and target logs if the Jetson is reachable. It does
**not** include `logs/`, so attach the step manifest and per-step logs
separately:

```bash
make logs                                   # support-bundle-*.tar.gz
tar czf step-logs.tar.gz logs/              # STEP_MANIFEST.tsv + per-step logs
```
