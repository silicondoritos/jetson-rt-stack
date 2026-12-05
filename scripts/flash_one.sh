#!/bin/bash
# =============================================================================
# scripts/flash_one.sh   flash a single device with full pre/post verify
# =============================================================================
# Combines: detect recovery → flash → wait for first-boot → validate.
#
# Usage:
#   ./scripts/flash_one.sh <device-label> [--hostname H] [--static-ip IP] [--notes TEXT]
#   make flash-one DEVICE=av-07 [DEVICE_HOSTNAME=node-07] [DEVICE_STATIC_IP=192.168.10.7]
#
# Per-unit identity: every run stages a FRESH
# rootfs/etc/jetson-av-fleet/device.conf (label + the identity given here, or
# just the label) before the flash and removes it afterwards, so a unit never
# inherits another unit's hostname / static IP. Options override the env
# fallbacks DEVICE_HOSTNAME / DEVICE_STATIC_IP / DEVICE_NOTES (even when empty).
# personalize_first_boot.sh applies it at first boot.
#
# Difference from flash_release.sh:
#   - Runs from the source repo (uses latest_jetson/), not a release tarball.
#   - Calls 05_post_flash_validate.sh after a 90s settle.
#   - Records PASS/FAIL into fleet_log.csv based on validation outcome,
#     not just "flashed".
# =============================================================================
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$HERE/lib/config.sh"
. "$HERE/lib/log.sh"
. "$HERE/lib/verify.sh"
. "$HERE/lib/checks.sh"

PHASE=fleet
DEVICE_FROM_ENV="${DEVICE:-}"
DEVICE=""
DEVICE_HOSTNAME="${DEVICE_HOSTNAME:-}"
DEVICE_STATIC_IP="${DEVICE_STATIC_IP:-}"
DEVICE_NOTES="${DEVICE_NOTES:-}"
while [ $# -gt 0 ]; do
    case "$1" in
        --hostname)  DEVICE_HOSTNAME="${2-}";  shift 2 || shift ;;
        --static-ip) DEVICE_STATIC_IP="${2-}"; shift 2 || shift ;;
        --notes)     DEVICE_NOTES="${2-}";     shift 2 || shift ;;
        -*) log::fail "unknown option: $1" ;;
        *)  [ -z "$DEVICE" ] || log::fail "unexpected argument: $1"
            DEVICE="$1"; shift ;;
    esac
done
DEVICE="${DEVICE:-$DEVICE_FROM_ENV}"
if [ -z "$DEVICE" ]; then
    log::fail "Usage: $0 <device-label> [--hostname H] [--static-ip IP] [--notes TEXT]   (or DEVICE=label make flash-one)"
fi

# --- Per-unit identity (device.conf) -----------------------------------------
# Same helpers in flash_release.sh and flash_golden.sh: keep them in sync.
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
log::section "Flash + Validate one device   label: $DEVICE"
[ -n "$DEVICE_HOSTNAME" ]  && log::info "hostname : $DEVICE_HOSTNAME"
[ -n "$DEVICE_STATIC_IP" ] && log::info "static IP: $DEVICE_STATIC_IP"

# The staged rootfs is shared by every flash: never leave this unit's
# identity behind for the next one, whatever happens below.
trap fleet::clear_device_conf EXIT

# step::run sends a step's output only to its log file. 04_flash_nvme.sh can
# stop at an interactive prompt (APX not detected, unknown TARGET_BOARD), so
# mirror its output to the operator's terminal too, or the prompt is
# invisible and the flash looks hung.
exec 3>&1

# --- Step 1: pre-flash audit must be green ----------------------------------
pre_audit()  { check::executable "$HERE/pre_flash_audit.sh"; }
exec_audit() { "$HERE/pre_flash_audit.sh"; }
post_audit() { return 0; }
step::run "Pre-flash audit" pre_audit exec_audit post_audit

# --- Step 2: stage this unit's device.conf ----------------------------------
pre_identity()  { check::dir_exists "$ROOTFS/etc"; }
exec_identity() { fleet::stage_device_conf && cat "$DEVICE_CONF"; }
post_identity() { check::file_contains "$DEVICE_CONF" "DEVICE_LABEL="; }
# Never flash a unit with a missing/partial identity, even under STRICT=0.
step::run "Stage per-unit device.conf" pre_identity exec_identity post_identity \
    || log::fail "could not stage $DEVICE_CONF; not flashing $DEVICE"

# --- Step 3: invoke the existing flash script -------------------------------
pre_flash()  { check::executable "$HERE/04_flash_nvme.sh"; }
exec_flash() {
    "$HERE/04_flash_nvme.sh" 2>&1 | tee /dev/fd/3
    return "${PIPESTATUS[0]}"
}
post_flash() {
    # After flash, the Jetson must reboot into the new image and bring up
    # the USB-Ethernet link. Wait up to 120s for it to appear at TARGET_USB_IP.
    log::info "Waiting up to 120s for $TARGET_USB_IP to come up..."
    local i=0
    while [ "$i" -lt 120 ]; do
        if ping -c 1 -W 1 "$TARGET_USB_IP" >/dev/null 2>&1; then
            log::ok "$TARGET_USB_IP responds"
            return 0
        fi
        sleep 1; i=$((i+1))
    done
    return 1
}
step::run "Flash NVMe + reboot to first boot" pre_flash exec_flash post_flash
# The image is written; the staged copy has served its purpose.
fleet::clear_device_conf

# --- Step 4: settle for first-boot service ----------------------------------
pre_settle()  { return 0; }
exec_settle() {
    log::info "Sleeping 90s for jetson-first-boot.service to complete + reboot..."
    sleep 90
}
post_settle() { check::host_pingable "$TARGET_USB_IP" 5; }
step::run "Settle for first-boot" pre_settle exec_settle post_settle

# --- Step 5: post-flash validation -----------------------------------------
# Every unit answers on the same USB address with freshly generated host keys.
# 05_post_flash_validate.sh pins keys in /tmp/jetson_known_hosts with
# StrictHostKeyChecking=accept-new, so the PREVIOUS unit's key would make
# every later unit fail SSH. Forget it first (path must match 05's SSH_OPTS).
ssh-keygen -f /tmp/jetson_known_hosts -R "$TARGET_USB_IP" >/dev/null 2>&1 || true
RESULT="UNKNOWN"
pre_validate()  { check::executable "$HERE/05_post_flash_validate.sh"; }
exec_validate() { "$HERE/05_post_flash_validate.sh"; }
post_validate() { return 0; }
if STRICT=0 step::run "Full post-flash validation" pre_validate exec_validate post_validate; then
    RESULT="PASS"
else
    RESULT="VALIDATION_FAIL"
fi

# --- Step 6: record result into fleet_log.csv ------------------------------
FLEET_LOG="$REPO_ROOT/fleet_log.csv"
pre_log()  { return 0; }
exec_log() {
    if [ ! -f "$FLEET_LOG" ]; then
        printf 'timestamp,operator,device_label,build_sha256,kernel_release,vermagic,result\n' > "$FLEET_LOG"
    fi
    local sha; sha="$(sha256sum "$KERNEL_IMAGE" 2>/dev/null | awk '{print $1}')"
    local krel="" vm=""
    if [ -f "$L4T_DIR/BUILD_MANIFEST.json" ]; then
        krel="$(grep -oE '"kernel_release": *"[^"]*"' "$L4T_DIR/BUILD_MANIFEST.json" \
                 | sed 's/.*"kernel_release": *"\([^"]*\)".*/\1/')"
    fi
    [ -f "$EXPECTED_VERMAGIC_FILE" ] && vm="$(cat "$EXPECTED_VERMAGIC_FILE")"
    printf '%s,%s,%s,%s,%s,"%s",%s\n' \
        "$(date -u -Iseconds)" "$(id -un)" "$DEVICE" "$sha" "$krel" "$vm" "$RESULT" \
        >> "$FLEET_LOG"
    log::ok "fleet_log.csv updated → $RESULT"
}
post_log() { check::file_exists "$FLEET_LOG"; }
STRICT=0 step::run "Append fleet_log.csv" pre_log exec_log post_log

# --- Final summary ---------------------------------------------------------
log::section "Device $DEVICE   $RESULT"
step::summary
[ "$RESULT" = "PASS" ] || exit 1
