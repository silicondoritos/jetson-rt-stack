#!/bin/bash
# =============================================================================
# scripts/flash_release.sh   flash a Jetson from an extracted release tarball
# =============================================================================
# This script is meant to live INSIDE a release tarball (release-vX.Y.Z/).
# It does not need the source repo or Docker   only sudo + USB + the staged
# Linux_for_Tegra/ tree.
#
# It flashes through the SAME scripts/04_flash_nvme.sh that `make flash` uses
# (apply_binaries, RT kernel/modules restore + depmod, initrd regen, NVMe
# initrd + vermagic gates, SUPER nvpmodel table, user pre-seed, flash). It
# only points 04 at the release's Linux_for_Tegra/ via BUILD_WORKSPACE and
# refuses a release that lacks the kernel build metadata 04's gates read.
#
# Usage (single device):
#   sudo tar xpzf release-v1.0.0.tar.gz && sudo chown "$(id -un)": release-v1.0.0
#   cd release-v1.0.0
#   ./scripts/flash_release.sh [--device LABEL] [--hostname H] [--static-ip IP] [--notes TEXT]
#
# Optional env:
#   DEVICE=av-07            label this device for the fleet log (or --device)
#   DEVICE_HOSTNAME / DEVICE_STATIC_IP / DEVICE_NOTES
#                           per-unit identity (options override, even when empty)
#   STRICT=0                continue past failures (default 1)
#   DEBUG=1                 verbose output
#   SEED_USER / SEED_PASS / SEED_HOSTNAME / SEED_AUTOLOGIN / POWER_MODE_DEFAULT /
#   APX_TIMEOUT             passed through to 04_flash_nvme.sh unchanged
#
# Every run stages a FRESH rootfs/etc/jetson-av-fleet/device.conf for this
# unit and removes it afterwards, so units never inherit each other's identity.
# All steps pre/post-verified, logged to logs/, recorded to STEP_MANIFEST.tsv.
# =============================================================================
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# Inside an extracted release the L4T tree is <release>/Linux_for_Tegra, not
# latest_jetson/Linux_for_Tegra. config.sh (sourced here AND by 04) derives
# L4T_DIR / ROOTFS / KERNEL_SRC from BUILD_WORKSPACE, so export it once and
# both resolve the release tree. Run from a source checkout, nothing changes.
if [ -d "$HERE/../Linux_for_Tegra" ]; then
    BUILD_WORKSPACE="$(cd "$HERE/.." && pwd)"
    export BUILD_WORKSPACE
fi
. "$HERE/lib/config.sh"
. "$HERE/lib/log.sh"
. "$HERE/lib/verify.sh"
. "$HERE/lib/checks.sh"

PHASE=flash
DEVICE="${DEVICE:-unnamed}"
DEVICE_HOSTNAME="${DEVICE_HOSTNAME:-}"
DEVICE_STATIC_IP="${DEVICE_STATIC_IP:-}"
DEVICE_NOTES="${DEVICE_NOTES:-}"
while [ $# -gt 0 ]; do
    case "$1" in
        --device)    DEVICE="${2-}";           shift 2 || shift ;;
        --hostname)  DEVICE_HOSTNAME="${2-}";  shift 2 || shift ;;
        --static-ip) DEVICE_STATIC_IP="${2-}"; shift 2 || shift ;;
        --notes)     DEVICE_NOTES="${2-}";     shift 2 || shift ;;
        *) log::fail "unknown argument: $1" ;;
    esac
done
[ -n "$DEVICE" ] || DEVICE=unnamed

# --- Per-unit identity (device.conf) -----------------------------------------
# Same helpers in flash_one.sh and flash_golden.sh: keep them in sync.
# personalize_first_boot.sh SOURCES device.conf, so every value is %q-quoted
# (an unquoted "NOTES=prototype unit" would run `unit` and abort first boot).
fleet::validate_identity() {
    if [ -n "$DEVICE_HOSTNAME" ] && \
       ! printf '%s' "$DEVICE_HOSTNAME" | grep -Eq '^[A-Za-z0-9]([A-Za-z0-9.-]{0,61}[A-Za-z0-9])?$'; then
        log::fail "invalid hostname '$DEVICE_HOSTNAME' (letters, digits, '-', '.')"
    fi
    if [ -n "$DEVICE_STATIC_IP" ] && \
       ! printf '%s' "$DEVICE_STATIC_IP" | grep -Eq '^([0-9]{1,3}\.){3}[0-9]{1,3}$'; then
        log::fail "invalid static IP '$DEVICE_STATIC_IP' (bare IPv4; /24 is implied)"
    fi
    case "$DEVICE" in
        *,*|*\"*) log::fail "device label must not contain ',' or '\"' (fleet_log.csv)" ;;
    esac
}
fleet::device_conf_text() {
    printf '# Staged by %s for one unit only; read by personalize_first_boot.sh\n' "$(basename "$0")"
    printf 'DEVICE_LABEL=%q\n' "$DEVICE"
    printf 'HOSTNAME=%q\n'     "$DEVICE_HOSTNAME"
    printf 'STATIC_IP=%q\n'    "$DEVICE_STATIC_IP"
    printf 'NOTES=%q\n'        "$DEVICE_NOTES"
}
DEVICE_CONF="$ROOTFS/etc/jetson-av-fleet/device.conf"
fleet::stage_device_conf() {
    sudo mkdir -p "$(dirname "$DEVICE_CONF")" || return 1
    fleet::device_conf_text | sudo tee "$DEVICE_CONF" >/dev/null || return 1
    sudo chmod 644 "$DEVICE_CONF"
}
fleet::clear_device_conf() {
    if [ -e "$DEVICE_CONF" ]; then
        sudo rm -f "$DEVICE_CONF" || log::warn "could not remove $DEVICE_CONF: delete it before the next flash"
    fi
}

fleet::validate_identity
log::section "Flash Release   device label: $DEVICE"
log::info "L4T tree : $L4T_DIR"
[ -n "$DEVICE_HOSTNAME" ]  && log::info "hostname : $DEVICE_HOSTNAME"
[ -n "$DEVICE_STATIC_IP" ] && log::info "static IP: $DEVICE_STATIC_IP"

# The extracted rootfs is shared by every flash from this release: never
# leave this unit's identity behind for the next one, whatever happens below.
trap fleet::clear_device_conf EXIT

# step::run sends a step's output only to its log file. 04_flash_nvme.sh can
# stop at an interactive prompt (APX not detected, unknown TARGET_BOARD), so
# its output is mirrored to the operator's terminal (fd 3) as well.
exec 3>&1

# --- Step 1: integrity + completeness of the release ------------------------
# 04_flash_nvme.sh reads the kernel release, .config and System.map from
# KERNEL_SRC (source/kernel/kernel-jammy-src). A release only carries those
# three files there (release.sh); without them 04 would fall back to a
# hard-coded kernel release and fail its NVMe initrd gate. Refuse up front.
KREL="$(cat "$KERNEL_SRC/include/config/kernel.release" 2>/dev/null || true)"
pre_release()  { check::dir_exists "$L4T_DIR"; }
exec_release() {
    check::file_exists "$L4T_DIR/BUILD_MANIFEST.json" || return 1
    check::file_exists "$EXPECTED_VERMAGIC_FILE"      || return 1
    check::file_exists "$KERNEL_IMAGE"                || return 1
    check::dir_exists  "$ROOTFS"                      || return 1
    check::executable  "$HERE/04_flash_nvme.sh"       || return 1
    check::executable  "$HERE/verify_vermagic.sh"     || return 1
    check::file_exists "$KERNEL_SRC/include/config/kernel.release" || return 1
    check::file_exists "$KERNEL_SRC/.config"          || return 1
    [ -n "$KREL" ] || { echo "empty kernel.release" >&2; return 1; }
    check::dir_exists  "$ROOTFS/lib/modules/$KREL"    || return 1
    if [ ! -f "$KERNEL_SRC/System.map" ] && [ ! -f "$ROOTFS/boot/System.map" ]; then
        echo "MISSING System.map (needed for 04's depmod -F)" >&2
        return 1
    fi
    log::ok "Release tree intact (kernel $KREL)"
    log::info "Build manifest:"
    cat "$L4T_DIR/BUILD_MANIFEST.json"
}
post_release() { return 0; }
if ! STRICT=0 step::run "Validate release tree" pre_release exec_release post_release; then
    log::fail "Incomplete release (see log). Re-package it with the current scripts/release.sh."
fi

# --- Step 2: USB autosuspend OFF, large usbfs buffer ------------------------
pre_usb()  { check::file_exists /sys/module/usbcore/parameters/autosuspend; }
exec_usb() {
    sudo sh -c 'echo -1  > /sys/module/usbcore/parameters/autosuspend'
    sudo sh -c 'echo 200 > /sys/module/usbcore/parameters/usbfs_memory_mb' || true
}
post_usb() {
    [ "$(cat /sys/module/usbcore/parameters/autosuspend)" = "-1" ]
}
step::run "USB autosuspend OFF" pre_usb exec_usb post_usb

# --- Step 3: stage this unit's device.conf ----------------------------------
pre_identity()  { check::dir_exists "$ROOTFS/etc"; }
exec_identity() { fleet::stage_device_conf && cat "$DEVICE_CONF"; }
post_identity() { check::file_contains "$DEVICE_CONF" "DEVICE_LABEL="; }
# Never flash a unit with a missing/partial identity, even under STRICT=0.
step::run "Stage per-unit device.conf" pre_identity exec_identity post_identity \
    || log::fail "could not stage $DEVICE_CONF; not flashing $DEVICE"

# --- Step 4: the tested flash path ------------------------------------------
pre_flash()  { check::executable "$HERE/04_flash_nvme.sh"; }
exec_flash() {
    "$HERE/04_flash_nvme.sh" 2>&1 | tee /dev/fd/3
    return "${PIPESTATUS[0]}"
}
post_flash() {
    # After a successful flash, the Jetson reboots into the new image and
    # ENDS the recovery-mode RNDIS gadget. Detect the absence of APX as a
    # cheap "flash done & device reset" signal.
    log::info "Waiting for APX device to disappear (proxy for flash done)..."
    local i=0
    while [ "$i" -lt 30 ]; do
        if ! lsusb | grep -q "$USB_ID_APX"; then
            log::ok "APX gone   device rebooting into new image"
            return 0
        fi
        sleep 1; i=$((i+1))
    done
    log::warn "APX still present   flash may not have completed; check logs"
    return 1
}
FLASH_RESULT=FLASH_FAIL
if step::run "04_flash_nvme.sh   write NVMe" pre_flash exec_flash post_flash; then
    FLASH_RESULT=FLASHED
fi
# The image is written; the staged copy has served its purpose.
fleet::clear_device_conf

# --- Step 5: append fleet log ----------------------------------------------
# Same 7-column schema as flash_one.sh / flash_golden.sh.
pre_log()  { return 0; }
exec_log() {
    local fleet_log="$REPO_ROOT/fleet_log.csv"
    if [ ! -f "$fleet_log" ]; then
        printf 'timestamp,operator,device_label,build_sha256,kernel_release,vermagic,result\n' > "$fleet_log"
    fi
    local sha; sha="$(sha256sum "$KERNEL_IMAGE" 2>/dev/null | awk '{print $1}')"
    local vm=""; [ -f "$EXPECTED_VERMAGIC_FILE" ] && vm="$(cat "$EXPECTED_VERMAGIC_FILE")"
    printf '%s,%s,%s,%s,%s,"%s",%s\n' \
        "$(date -u -Iseconds)" "$(id -un)" "$DEVICE" "$sha" "$KREL" "$vm" "$FLASH_RESULT" \
        >> "$fleet_log"
    log::ok "Recorded to $fleet_log"
}
post_log() { check::file_exists "$REPO_ROOT/fleet_log.csv"; }
STRICT=0 step::run "Append to fleet_log.csv" pre_log exec_log post_log

# --- Final summary ---------------------------------------------------------
log::section "Flash done for $DEVICE   $FLASH_RESULT"
log::info "Wait ~90 s for first-boot service to complete and reboot, then run:"
log::info "  ./scripts/05_post_flash_validate.sh"
echo
step::summary
