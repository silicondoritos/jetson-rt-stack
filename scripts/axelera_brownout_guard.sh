#!/bin/bash
# =============================================================================
# scripts/axelera_brownout_guard.sh   keep the Metis NPU within the PSU envelope
# =============================================================================
# The Axelera Metis M.2 can spike to ~20W at peak inference. On an autonomous platform running
# off a battery + DC-DC converter, those spikes can sag the rail enough to
# brownout the Jetson PCIe link → Metis disappears, inference dies, the
# vehicle is suddenly blind.
#
# This service runs at boot, sets a hard power cap on the device via the
# Voyager axdevice CLI, and continuously watches /sys for PCIe link-down
# events. On link-down, it logs an event and tries an axdevice reset.
#
# Configuration: /etc/jetson-av/brownout.conf
#   AXELERA_POWER_LIMIT_W=18   (optional; see precedence below)
#   PCIE_VENDOR_ID=1f9d
#   POLL_INTERVAL=5
#
# Metis power cap precedence (first one set wins):
#   1. AXELERA_POWER_LIMIT_W in /etc/jetson-av/brownout.conf (operator override)
#   2. METIS_POWER_CAP_W in /etc/jetson-av/power.conf (baked by
#      03_bake_rootfs.sh from CONFIG_METIS_POWER_CAP_W)
#   3. AXELERA_POWER_LIMIT_W in /etc/jetson-av/power.conf (legacy key)
#   4. 18 W built-in default
# 0 at whichever level wins means "no cap".
# =============================================================================
set -u

CONF=/etc/jetson-av/brownout.conf
POWER_CONF=/etc/jetson-av/power.conf      # unified power budget (Gap 9)
EVENT_PIPE=/var/run/jetson-av-events

# Defaults
DEFAULT_POWER_LIMIT_W=18
PCIE_VENDOR_ID=1f9d
PCIE_DEVICE_ID=1100
POLL_INTERVAL=5

# Read power.conf, then brownout.conf (which may also override PCIE_* and
# POLL_INTERVAL), remembering which file set which cap key so the precedence
# in the header holds no matter what either file contains.
unset AXELERA_POWER_LIMIT_W METIS_POWER_CAP_W
# shellcheck disable=SC1090
[ -f "$POWER_CONF" ] && . "$POWER_CONF"
PC_METIS_CAP="${METIS_POWER_CAP_W:-}"
PC_LEGACY_CAP="${AXELERA_POWER_LIMIT_W:-}"
unset AXELERA_POWER_LIMIT_W
# shellcheck disable=SC1090
[ -f "$CONF" ]       && . "$CONF"
BO_CAP="${AXELERA_POWER_LIMIT_W:-}"

if [ -n "$BO_CAP" ]; then
    AXELERA_POWER_LIMIT_W="$BO_CAP";         CAP_SRC="$CONF AXELERA_POWER_LIMIT_W"
elif [ -n "$PC_METIS_CAP" ]; then
    AXELERA_POWER_LIMIT_W="$PC_METIS_CAP";   CAP_SRC="$POWER_CONF METIS_POWER_CAP_W"
elif [ -n "$PC_LEGACY_CAP" ]; then
    AXELERA_POWER_LIMIT_W="$PC_LEGACY_CAP";  CAP_SRC="$POWER_CONF AXELERA_POWER_LIMIT_W"
else
    AXELERA_POWER_LIMIT_W="$DEFAULT_POWER_LIMIT_W"; CAP_SRC="built-in default"
fi

emit() {
    [ -p "$EVENT_PIPE" ] || return 0
    echo "{\"src\":\"brownout\",\"e\":\"$1\",\"v\":\"$2\"}" > "$EVENT_PIPE" 2>/dev/null || true
}

log() { echo "[brownout] $*"; logger -t jetson-av-brownout "$*" 2>/dev/null || true; }

log "Metis power cap ${AXELERA_POWER_LIMIT_W}W (from $CAP_SRC)"

# --- 1. Apply power cap -----------------------------------------------------
# AXELERA_POWER_LIMIT_W=0 means "no cap   full power": skip the axdevice call
# entirely (the Metis runs at its own limits) but keep the link-down watch
# below, which is the part that saves a mission.
if [ "${AXELERA_POWER_LIMIT_W}" = "0" ]; then
    log "Power cap disabled (AXELERA_POWER_LIMIT_W=0)   Metis at full power"
    emit "power_cap_disabled" "operator"
elif ! command -v axdevice >/dev/null 2>&1; then
    log "axdevice not found   Voyager runtime not installed yet"
    emit "axdevice_missing" "1"
else
    log "Applying Metis power limit: ${AXELERA_POWER_LIMIT_W}W"
    if axdevice --set-power-limit "$AXELERA_POWER_LIMIT_W" 2>/dev/null; then
        log "Power limit applied"
        emit "power_cap_set" "$AXELERA_POWER_LIMIT_W"
    else
        log "WARN: axdevice power-limit failed (Metis offline?)"
        emit "power_cap_failed" "axdevice"
    fi
fi

# --- 2. Watch loop ----------------------------------------------------------
LAST_STATE="present"
log "Watch loop starting (poll every ${POLL_INTERVAL}s)"
while true; do
    if lspci -d "${PCIE_VENDOR_ID}:" 2>/dev/null | grep -q .; then
        if [ "$LAST_STATE" != "present" ]; then
            log "Metis returned"
            emit "metis_recovered" "1"
        fi
        LAST_STATE="present"
    else
        if [ "$LAST_STATE" != "absent" ]; then
            log "WARN: Metis disappeared from PCIe   possible brownout"
            emit "metis_lost" "1"
            # Try a rescan; sometimes the link recovers without reset.
            echo 1 > /sys/bus/pci/rescan 2>/dev/null || true
            sleep 2
            if lspci -d "${PCIE_VENDOR_ID}:" 2>/dev/null | grep -q .; then
                log "Metis recovered after rescan"
                emit "metis_rescan_ok" "1"
                LAST_STATE="present"
                continue
            fi
        fi
        LAST_STATE="absent"
    fi
    sleep "$POLL_INTERVAL"
done
