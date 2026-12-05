#!/bin/bash
# =============================================================================
# scripts/flash_golden.sh   flash a saved golden image to a target Jetson
# =============================================================================
# Pair to clone_golden.sh. Takes a golden directory under golden-images/,
# verifies its checksums + (if present) GPG signature, then flashes it to a
# Jetson in recovery mode using the same NVIDIA `l4t_initrd_flash.sh`
# infrastructure as `make flash`.
#
# After the flash completes and the receiving Jetson boots, its
# personalize_first_boot.sh runs and gives it a unique hostname + SSH host
# keys + optional static IP from /etc/jetson-av-fleet/device.conf   so each
# clone of the golden ends up with its own identity even though the bytes
# are bit-identical at flash time:
#   - partition-image golden (capture_mode=recovery): must be SEALED by
#     clone_golden.sh (manifest "sealed": true); its jetson-personalize.service
#     personalizes the clone at boot (MAC-derived hostname). If --hostname /
#     --static-ip / --notes are given, this script then waits for the clone on
#     TARGET_USB_IP, writes its device.conf over SSH and re-runs
#     personalize_first_boot.sh there (sudo may prompt for the password).
#   - staged golden (capture_mode=staged): the rootfs is restored, a fresh
#     device.conf for THIS unit is staged into it, 04_flash_nvme.sh flashes
#     it, and the device.conf is removed again; first boot personalizes.
#
# Usage:
#   ./scripts/flash_golden.sh <golden_name> [--device <label>] [--hostname H]
#                             [--static-ip IP] [--notes TEXT] [--allow-unsealed]
#
#   <golden_name>   directory name under golden-images/, e.g.
#                   "golden-v1.0-bench-validated-20260507-101200"
#   --device LABEL  fleet label for fleet_log.csv + device.conf (default: "unnamed")
#   --hostname / --static-ip / --notes
#                   per-unit identity, as for flash_one.sh / flash_batch.sh
#                   (env fallbacks DEVICE_HOSTNAME / DEVICE_STATIC_IP / DEVICE_NOTES)
#   --allow-unsealed
#                   flash a partition-image golden captured with --no-seal
#                   (or before sealing existed). Only for restoring the SAME
#                   unit: the clone keeps the golden's identity.
#
# Env:
#   APX_TIMEOUT     seconds to wait for APX (default 60)
#   GPG_VERIFY=0    skip signature verification (default: verify if .sig exists)
# =============================================================================
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
. "$HERE/lib/config.sh"
. "$HERE/lib/log.sh"
. "$HERE/lib/verify.sh"
. "$HERE/lib/checks.sh"

PHASE=golden_flash

GOLDEN_NAME="${1:-}"
DEVICE_LABEL="unnamed"
DEVICE_HOSTNAME="${DEVICE_HOSTNAME:-}"
DEVICE_STATIC_IP="${DEVICE_STATIC_IP:-}"
DEVICE_NOTES="${DEVICE_NOTES:-}"
ALLOW_UNSEALED=0
shift || true
while [ $# -gt 0 ]; do
    case "$1" in
        --device)    DEVICE_LABEL="${2-}";     shift 2 || shift ;;
        --hostname)  DEVICE_HOSTNAME="${2-}";  shift 2 || shift ;;
        --static-ip) DEVICE_STATIC_IP="${2-}"; shift 2 || shift ;;
        --notes)     DEVICE_NOTES="${2-}";     shift 2 || shift ;;
        --allow-unsealed) ALLOW_UNSEALED=1; shift ;;
        --help|-h)
            sed -n '/^# =============/,/^# =============$/p' "$0" | sed 's/^# //'
            exit 0 ;;
        *) log::warn "unknown arg: $1"; shift ;;
    esac
done
[ -n "$GOLDEN_NAME" ] || log::fail "Usage: $0 <golden_name> [--device <label>] [--hostname H] [--static-ip IP] [--notes TEXT]"
[ -n "$DEVICE_LABEL" ] || DEVICE_LABEL=unnamed

GOLDEN_DIR="${GOLDEN_DIR:-$REPO_ROOT/golden-images}"
SRC="$GOLDEN_DIR/$GOLDEN_NAME"
[ -d "$SRC" ] || log::fail "golden not found: $SRC"

# --- Per-unit identity (device.conf) -----------------------------------------
# Same helpers in flash_one.sh and flash_release.sh: keep them in sync.
# personalize_first_boot.sh SOURCES device.conf, so every value is %q-quoted
# (an unquoted "NOTES=prototype unit" would run `unit` and abort first boot).
DEVICE="$DEVICE_LABEL"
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
# Identity beyond the label needs a device.conf on the unit.
WANT_IDENTITY=0
if [ -n "$DEVICE_HOSTNAME$DEVICE_STATIC_IP$DEVICE_NOTES" ]; then
    WANT_IDENTITY=1
fi

# step::run logs a step's output only to its log file. 04_flash_nvme.sh and
# sudo over SSH can prompt, so their output is mirrored to the terminal (fd 3).
exec 3>&1

log::section "Flash Golden   $GOLDEN_NAME → device $DEVICE_LABEL"
[ -n "$DEVICE_HOSTNAME" ]  && log::info "hostname : $DEVICE_HOSTNAME"
[ -n "$DEVICE_STATIC_IP" ] && log::info "static IP: $DEVICE_STATIC_IP"

# -----------------------------------------------------------------------
# Step 1   verify integrity (checksums + optional GPG)
# -----------------------------------------------------------------------
pre_verify()  { check::file_exists "$SRC/golden.manifest.json"; }
exec_verify() {
    if [ -f "$SRC/CHECKSUMS.sha256" ]; then
        ( cd "$SRC" && sha256sum -c CHECKSUMS.sha256 --quiet ) \
            || { echo "checksum failure" >&2; return 1; }
        log::ok "all checksums match"
    else
        log::warn "no CHECKSUMS.sha256   skipping integrity check"
    fi
    if [ "${GPG_VERIFY:-1}" = "1" ] && [ -f "$SRC/golden.manifest.sig" ]; then
        if command -v gpg >/dev/null 2>&1; then
            gpg --verify "$SRC/golden.manifest.sig" "$SRC/golden.manifest.json" \
                && log::ok "GPG signature valid" \
                || { echo "GPG signature INVALID" >&2; return 1; }
        else
            log::warn "gpg missing   skipping signature verification"
        fi
    fi
    log::info "Manifest:"
    sed 's/^/    /' "$SRC/golden.manifest.json"
}
post_verify() { return 0; }
step::run "Verify golden integrity" pre_verify exec_verify post_verify

# -----------------------------------------------------------------------
# Step 2   staged-rootfs path or partition-image path?
# -----------------------------------------------------------------------
MODE="$(grep -oE '"capture_mode": *"[^"]+"' "$SRC/golden.manifest.json" \
        | sed 's/.*"\([^"]*\)"/\1/')"
log::info "Capture mode: $MODE"

# A partition-image golden is bit-copied: unless clone_golden.sh sealed it,
# every clone keeps the golden's hostname, machine-id and device.conf and
# never re-personalizes (first boot is already marked done in the image).
if [ "$MODE" = "recovery" ]; then
    if grep -qE '"sealed": *true' "$SRC/golden.manifest.json"; then
        log::ok "Golden is sealed: clones re-personalize at boot"
    elif [ "$ALLOW_UNSEALED" = "1" ]; then
        log::warn "UNSEALED golden flashed with --allow-unsealed: this unit gets the golden's identity"
    else
        log::fail "Golden $GOLDEN_NAME is not sealed (manifest has no \"sealed\": true), so its clones would share the golden's identity. Re-capture with clone_golden.sh (it seals by default), or pass --allow-unsealed to restore it onto the SAME unit."
    fi
fi

# -----------------------------------------------------------------------
# Step 3   detect Jetson recovery mode
# -----------------------------------------------------------------------
pre_apx()  { check::command_exists lsusb; }
exec_apx() {
    APX_TIMEOUT="${APX_TIMEOUT:-60}"
    log::info "Polling for APX device (USB ID $USB_ID_APX) for ${APX_TIMEOUT}s..."
    local i=0
    while [ "$i" -lt "$APX_TIMEOUT" ]; do
        if lsusb 2>/dev/null | grep -q "$USB_ID_APX"; then
            log::ok "APX detected"
            return 0
        fi
        sleep 1; i=$((i+1)); printf '.'
    done
    echo
    return 1
}
post_apx() { check::usb_device_visible "$USB_ID_APX"; }
step::run "Detect Jetson recovery mode" pre_apx exec_apx post_apx

# -----------------------------------------------------------------------
# Step 4   flash
# -----------------------------------------------------------------------
case "$MODE" in
    recovery)
        pre_flash()  { check::dir_exists "$L4T_DIR/tools/kernel_flash"; }
        exec_flash() {
            cd "$L4T_DIR" || return 1
            # Stage the golden's images where l4t_initrd_flash expects them.
            local stage="tools/kernel_flash/images/$TARGET_BOARD"
            sudo mkdir -p "$stage"
            sudo rm -f "$stage"/* 2>/dev/null || true
            log::info "Staging golden images at $stage/"
            sudo cp -r "$SRC"/* "$stage/" 2>/dev/null || true

            log::info "Flashing from staged golden..."
            sudo ./tools/kernel_flash/l4t_initrd_flash.sh \
                --use-backup-image \
                --external-device "$TARGET_STORAGE_DEV" \
                -c "$TARGET_FLASH_XML" \
                -p "-c $TARGET_QSPI_XML" \
                --showlogs --network usb0 \
                "$TARGET_BOARD" internal
        }
        post_flash() {
            log::info "Waiting up to 30s for APX to disappear (post-flash reboot)..."
            local i=0
            while [ "$i" -lt 30 ]; do
                lsusb 2>/dev/null | grep -q "$USB_ID_APX" || return 0
                sleep 1; i=$((i+1))
            done
            return 1
        }
        step::run "Flash golden via l4t_initrd_flash --use-backup-image" \
                  pre_flash exec_flash post_flash

        if [ "$WANT_IDENTITY" = "1" ]; then
            # The partition images cannot be edited here, so this unit's
            # device.conf is applied after boot over the USB link. Host keys
            # change by design (personalize regenerates them): not pinned.
            CLONE_SSH="${TARGET_USER}@${TARGET_USB_IP}"
            CLONE_SSH_OPTS=(-o ConnectTimeout=5 -o StrictHostKeyChecking=no
                            -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR)
            pre_identity() {
                # Boot, then the clone's own boot-time personalization (which
                # writes the marker last); this unit's identity replaces it.
                log::info "Waiting up to 300s for the clone's boot-time personalization..."
                local i=0
                while [ "$i" -lt 300 ]; do
                    if ssh "${CLONE_SSH_OPTS[@]}" "$CLONE_SSH" 'test -f /etc/jetson-av-personalized' 2>/dev/null; then
                        return 0
                    fi
                    sleep 5; i=$((i+5))
                done
                echo "clone not reachable or not personalized on $TARGET_USB_IP" >&2
                return 1
            }
            exec_identity() {
                fleet::device_conf_text \
                    | ssh "${CLONE_SSH_OPTS[@]}" "$CLONE_SSH" 'cat > /tmp/jetson-av-device.conf' || return 1
                ssh -t "${CLONE_SSH_OPTS[@]}" "$CLONE_SSH" \
                    "sudo install -D -m 0644 /tmp/jetson-av-device.conf /etc/jetson-av-fleet/device.conf && sudo rm -f /etc/jetson-av-personalized && sudo /home/$TARGET_USER/personalize_first_boot.sh" \
                    2>&1 | tee /dev/fd/3
                return "${PIPESTATUS[0]}"
            }
            post_identity() {
                ssh "${CLONE_SSH_OPTS[@]}" "$CLONE_SSH" 'cat /etc/jetson-av-personalized' \
                    | grep -qx "device_label=$DEVICE_LABEL"
            }
            step::run "Apply per-unit identity over USB (device.conf + personalize)" \
                      pre_identity exec_identity post_identity
        fi
        ;;
    staged)
        # The restored rootfs replaces the staged tree; never leave this
        # unit's device.conf in it for the next flash.
        trap fleet::clear_device_conf EXIT
        pre_stage_flash()  { check::file_exists "$SRC/staged-rootfs.tar.gz"; }
        exec_stage_flash() {
            log::info "Restoring staged rootfs into $ROOTFS..."
            sudo rm -rf "$ROOTFS"/* 2>/dev/null || true
            sudo tar -xzf "$SRC/staged-rootfs.tar.gz" -C "$L4T_DIR" --strip-components=0 || return 1
            # A fresh device.conf for THIS unit (label at least); a capture
            # made before clone_golden.sh excluded it may carry a stale one.
            fleet::stage_device_conf || return 1
            # Then run the standard flash path.
            "$HERE/04_flash_nvme.sh" 2>&1 | tee /dev/fd/3
            return "${PIPESTATUS[0]}"
        }
        post_stage_flash() { return 0; }
        step::run "Restore staged rootfs + flash" pre_stage_flash exec_stage_flash post_stage_flash
        fleet::clear_device_conf
        ;;
    *)
        log::fail "unknown capture_mode: $MODE"
        ;;
esac

# -----------------------------------------------------------------------
# Step 5   append to fleet_log.csv
# -----------------------------------------------------------------------
FLEET_LOG="$REPO_ROOT/fleet_log.csv"
pre_log()  { return 0; }
exec_log() {
    if [ ! -f "$FLEET_LOG" ]; then
        printf 'timestamp,operator,device_label,build_sha256,kernel_release,vermagic,result\n' > "$FLEET_LOG"
    fi
    local sha; sha="$(awk -F'"' '/tarball_sha256|build_sha/ {print $4; exit}' \
                       "$SRC/golden.manifest.json" 2>/dev/null)"
    [ -z "$sha" ] && sha="$(sha256sum "$SRC/golden.manifest.json" | awk '{print $1}')"
    printf '%s,%s,%s,%s,golden:%s,"",FLASHED_FROM_GOLDEN\n' \
        "$(date -u -Iseconds)" "$(id -un)" "$DEVICE_LABEL" "$sha" "$GOLDEN_NAME" \
        >> "$FLEET_LOG"
    log::ok "fleet_log.csv updated"
}
post_log() { check::file_exists "$FLEET_LOG"; }
STRICT=0 step::run "Append fleet_log.csv" pre_log exec_log post_log

log::section "Done   golden flashed to $DEVICE_LABEL"
log::info "Wait ~90s for first-boot service (personalization), then run:"
log::info "  ssh-keygen -f /tmp/jetson_known_hosts -R $TARGET_USB_IP   # forget the previous unit's host key"
log::info "  ./scripts/05_post_flash_validate.sh"
if [ "$MODE" = "recovery" ]; then
    log::info "Reboot the clone once so every service picks up its regenerated machine-id."
fi
echo
step::summary
