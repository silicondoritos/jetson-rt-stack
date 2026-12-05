#!/bin/bash
# =============================================================================
# scripts/flash_batch.sh   flash N devices from a fleet manifest CSV
# =============================================================================
# Loops over fleet.csv, flashes each device, validates each, records
# per-device PASS/FAIL into fleet_log.csv, prints a summary at the end.
#
# fleet.csv schema (header required):
#   device_label,hostname,static_ip,notes
# Example:
#   av-07,node-07,192.168.10.7,"prototype unit 7"
#   av-08,node-08,192.168.10.8,
#
# Usage:
#   ./scripts/flash_batch.sh fleet.csv
#   make flash-batch FLEET=fleet.csv
#
# Per device the operator is prompted to swap the Jetson into recovery mode.
# Press ENTER to continue, type 'skip' to skip that row, Ctrl+C to abort.
#
# Per-unit identity: each row's label/hostname/static_ip/notes are passed to
# the per-device flash script, which stages a FRESH device.conf for that unit
# only and removes it after the flash. A row with no hostname/IP therefore
# gets a MAC-derived hostname, never the previous row's identity.
#
# Works from the source repo (per row: flash_one.sh = audit + flash +
# validate) and from an extracted release tarball (per row:
# flash_release.sh = flash only; the audit ran in release.sh and the release
# has no source tree to re-run it against).
# =============================================================================
set -u

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
# Extracted release: the L4T tree is <release>/Linux_for_Tegra, not
# latest_jetson/Linux_for_Tegra. config.sh honours BUILD_WORKSPACE.
RELEASE_LAYOUT=0
if [ -d "$HERE/../Linux_for_Tegra" ]; then
    RELEASE_LAYOUT=1
    BUILD_WORKSPACE="$(cd "$HERE/.." && pwd)"
    export BUILD_WORKSPACE
fi
. "$HERE/lib/config.sh"
. "$HERE/lib/log.sh"
. "$HERE/lib/verify.sh"
. "$HERE/lib/checks.sh"

PHASE=fleet
FLEET_CSV="${1:-${FLEET:-fleet.csv}}"

if [ ! -f "$FLEET_CSV" ]; then
    log::fail "Fleet CSV not found: $FLEET_CSV"
fi

# --- Parse + validate the CSV ----------------------------------------------
log::section "Fleet Batch Flash"
log::info "Manifest: $FLEET_CSV"

HEADER="$(head -1 "$FLEET_CSV")"
case "$HEADER" in
    device_label,hostname,static_ip,notes*) ;;
    *) log::fail "fleet.csv header must be: device_label,hostname,static_ip,notes" ;;
esac

ROW_COUNT="$(tail -n +2 "$FLEET_CSV" | grep -cv '^$')"
log::info "Devices in manifest: $ROW_COUNT"

if [ "$RELEASE_LAYOUT" = "1" ]; then
    log::info "Release layout: flashing each row with flash_release.sh (no audit / validation)"
    [ -x "$HERE/flash_release.sh" ] || log::fail "flash_release.sh missing from this release"
else
    # Confirm the audit gate once for the whole batch.
    log::step "Running pre-flash audit (once for the batch)..."
    if ! "$HERE/pre_flash_audit.sh"; then
        log::fail "Pre-flash audit FAILED   fix and rerun before batch flashing."
    fi
    log::ok "Audit green   proceeding with batch."
fi

# --- Per-device loop --------------------------------------------------------
declare -a RESULTS=()
declare -a LABELS=()
INDEX=0

# The CSV is read on fd 4, NOT stdin: the operator prompt below and the flash
# scripts' own prompts must read the terminal. (Reading both from stdin made
# each prompt swallow the next CSV row.) `|| [ -n ... ]` keeps a last row
# that has no trailing newline.
while IFS=, read -r device_label hostname static_ip notes <&4 || [ -n "$device_label" ]; do
    # Strip CR (Windows-edited CSVs).
    device_label="${device_label//$'\r'/}"
    hostname="${hostname//$'\r'/}"
    static_ip="${static_ip//$'\r'/}"
    notes="${notes//$'\r'/}"
    # Drop one pair of surrounding CSV double quotes from the free-text column.
    notes="${notes#\"}"; notes="${notes%\"}"
    [ -z "$device_label" ] && continue

    INDEX=$((INDEX + 1))
    LABELS+=("$device_label")

    log::section "[$INDEX/$ROW_COUNT] $device_label"
    [ -n "$hostname" ]  && log::info "hostname : $hostname"
    [ -n "$static_ip" ] && log::info "static IP: $static_ip"
    [ -n "$notes" ]     && log::info "notes    : $notes"

    # Per-device identity is staged (fresh, this row only) and removed again
    # by the per-device flash script below; nothing is staged for a skipped row.

    # Operator prompt.
    echo
    read -r -p "[$device_label] Put device in recovery mode, then press ENTER (or type 'skip'): " ANSWER
    if [ "$ANSWER" = "skip" ]; then
        log::warn "Skipped $device_label"
        RESULTS+=("SKIPPED")
        continue
    fi

    # Run the per-device flash. Use STRICT=0 so a failure doesn't kill
    # the entire batch   we want to continue on to the next unit. Identity
    # is passed explicitly (even when empty) so nothing from the operator's
    # environment or a previous row leaks in. 4<&- : the child never sees
    # the CSV descriptor.
    if [ "$RELEASE_LAYOUT" = "1" ]; then
        FLASH_CMD=("$HERE/flash_release.sh" --device "$device_label")
    else
        FLASH_CMD=("$HERE/flash_one.sh" "$device_label")
    fi
    if STRICT=0 DEVICE="$device_label" "${FLASH_CMD[@]}" \
           --hostname "$hostname" --static-ip "$static_ip" --notes "$notes" 4<&-; then
        RESULTS+=("PASS")
        log::ok "[$device_label] PASS"
    else
        RESULTS+=("FAIL")
        log::warn "[$device_label] FAIL   see logs/, continuing with next device"
    fi

done 4< <(tail -n +2 "$FLEET_CSV")

# --- Summary ----------------------------------------------------------------
log::section "Batch Summary"
PASS=0; FAIL=0; SKIP=0
for i in "${!LABELS[@]}"; do
    case "${RESULTS[$i]}" in
        PASS)    PASS=$((PASS + 1)); printf '  %s%-20s PASS%s\n'    "$_C_GREEN"  "${LABELS[$i]}" "$_C_RESET" ;;
        FAIL)    FAIL=$((FAIL + 1)); printf '  %s%-20s FAIL%s\n'    "$_C_RED"    "${LABELS[$i]}" "$_C_RESET" ;;
        SKIPPED) SKIP=$((SKIP + 1)); printf '  %s%-20s SKIPPED%s\n' "$_C_YELLOW" "${LABELS[$i]}" "$_C_RESET" ;;
    esac
done
echo
echo "  Total: $INDEX   Pass: $PASS   Fail: $FAIL   Skipped: $SKIP"
echo "  Detailed log: $REPO_ROOT/fleet_log.csv"
echo "  Step manifest: $(step::manifest_path)"

[ "$FAIL" -eq 0 ] || exit 1
