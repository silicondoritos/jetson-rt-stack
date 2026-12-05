#!/bin/bash
# =============================================================================
# scripts/personalize_first_boot.sh   per-device identity at first boot
# =============================================================================
# Runs FIRST in jetson_first_boot.sh, before anything writes to /var or starts
# any network-facing service. Ensures every device on the fleet has a unique
# identity even when flashed from the same image.
#
# Operations:
#   1. Read /etc/jetson-av-fleet/device.conf if present (staged per unit by
#      flash_one.sh / flash_batch.sh / flash_release.sh / flash_golden.sh,
#      values shell-quoted because this script sources it). Falls back to a
#      MAC-derived name if absent.
#   2. Set hostname.
#   3. Regenerate SSH host keys (delete the stock NVIDIA keys, ssh-keygen new).
#   4. (Optional) Write a static IP via systemd-networkd if STATIC_IP set.
#   5. Touch /etc/jetson-av-personalized so we don't redo it.
#
# Idempotent. Safe to re-run; will skip steps already done.
#
# --seal  (golden-image capture; run ON the golden unit, see docs/GOLDEN_IMAGE.md)
#   Prepares a fully provisioned unit for clone_golden.sh so every clone
#   re-personalizes WITHOUT re-running full first-boot provisioning
#   (/home/j/.jetson_initialized is left in place):
#     - installs + enables jetson-personalize.service, which runs this script
#       at boot until /etc/jetson-av-personalized exists (the first-boot
#       service that normally calls it is skipped on a provisioned unit);
#     - removes the personalization marker, the unit's device.conf and the
#       static-IP .network file this script wrote;
#     - flags /etc/machine-id for regeneration at the next personalization;
#     - powers the unit off, so it cannot boot (and re-personalize) before
#       it is captured.
#   SSH host keys are NOT deleted: step 3 below regenerates them on every
#   clone, and a unit without host keys has no sshd if anything fails first.
# =============================================================================
set -e

if [ "$EUID" -ne 0 ]; then
    echo "[!] personalize_first_boot.sh must run as root" >&2
    exit 1
fi

MARKER=/etc/jetson-av-personalized
CONF=/etc/jetson-av-fleet/device.conf
# Written only by --seal: the next personalization also regenerates machine-id.
REGEN_MACHINE_ID=/etc/jetson-av-fleet/regen-machine-id

case "${1:-}" in
    "") ;;
    --seal)
        SELF="$(readlink -f "$0")"
        UNIT=/etc/systemd/system/jetson-personalize.service
        echo "[personalize] sealing this unit for golden-image capture"
        # Same ordering as jetson-first-boot.service, plus After= it, so on a
        # unit whose first boot is still pending the two never run this at once.
        cat > "$UNIT" <<UNIT_EOF
[Unit]
Description=Jetson per-unit personalization (golden-image clone)
After=network.target multi-user.target jetson-first-boot.service
ConditionPathExists=!$MARKER

[Service]
Type=oneshot
ExecStart=$SELF
RemainAfterExit=yes
StandardOutput=journal+console
StandardError=journal+console

[Install]
WantedBy=multi-user.target
UNIT_EOF
        chmod 644 "$UNIT"
        mkdir -p /etc/systemd/system/multi-user.target.wants
        ln -sf "$UNIT" /etc/systemd/system/multi-user.target.wants/jetson-personalize.service
        rm -f "$MARKER" "$CONF"
        rm -f /etc/systemd/network/10-jetson-av-*.network
        mkdir -p "$(dirname "$REGEN_MACHINE_ID")"
        touch "$REGEN_MACHINE_ID"
        [ -f /home/j/.jetson_initialized ] \
            || echo "[personalize] WARN: /home/j/.jetson_initialized absent: clones will also run full first boot"
        sync
        echo "[personalize] sealed; powering off. Do NOT boot this unit normally before capture."
        systemctl --no-block poweroff
        exit 0
        ;;
    *)
        echo "[!] usage: $0 [--seal]" >&2
        exit 1
        ;;
esac

if [ -f "$MARKER" ]; then
    echo "[personalize] already done ($MARKER)   skipping"
    exit 0
fi

# --- 0. machine-id (sealed golden clones only) -------------------------------
# A clone carries the golden's /etc/machine-id (DHCP client IDs, journal
# directory, ...). Write a fresh random one in place (atomic rename: the file
# is never empty or missing, so systemd never sees a "first boot"). Services
# already running keep the old ID until the next reboot.
if [ -f "$REGEN_MACHINE_ID" ]; then
    NEW_MACHINE_ID="$(tr -d '-' < /proc/sys/kernel/random/uuid)"
    printf '%s\n' "$NEW_MACHINE_ID" > /etc/machine-id.new
    chmod 444 /etc/machine-id.new
    mv -f /etc/machine-id.new /etc/machine-id
    if [ -f /var/lib/dbus/machine-id ] && [ ! -L /var/lib/dbus/machine-id ]; then
        printf '%s\n' "$NEW_MACHINE_ID" > /var/lib/dbus/machine-id
    fi
    rm -f "$REGEN_MACHINE_ID"
    echo "[personalize] machine-id regenerated (golden clone)"
fi

# --- 1. Resolve identity ----------------------------------------------------
DEVICE_LABEL=""
NEW_HOSTNAME=""
STATIC_IP=""

if [ -f "$CONF" ]; then
    # shellcheck disable=SC1090
    . "$CONF"
    DEVICE_LABEL="${DEVICE_LABEL:-}"
    NEW_HOSTNAME="${HOSTNAME:-}"
    STATIC_IP="${STATIC_IP:-}"
    echo "[personalize] config: label=$DEVICE_LABEL host=$NEW_HOSTNAME ip=$STATIC_IP"
fi

# Fallback: derive a unique name from the primary NIC's MAC.
if [ -z "$NEW_HOSTNAME" ]; then
    MAC="$(ip -o link show 2>/dev/null \
            | awk '/ether/ && $2 !~ /^lo:/ {print $17; exit}' \
            | tr -d ':')"
    if [ -n "$MAC" ]; then
        NEW_HOSTNAME="jetson-${MAC: -6}"   # last 6 hex chars
    else
        NEW_HOSTNAME="jetson-$(date +%s | tail -c 6)"
    fi
    echo "[personalize] no config   derived hostname: $NEW_HOSTNAME"
fi

# --- 2. Hostname ------------------------------------------------------------
CURRENT_HOST="$(hostname)"
if [ "$CURRENT_HOST" != "$NEW_HOSTNAME" ]; then
    echo "[personalize] hostname: $CURRENT_HOST → $NEW_HOSTNAME"
    hostnamectl set-hostname "$NEW_HOSTNAME"
    # Update /etc/hosts so sudo doesn't complain about resolving the hostname.
    if grep -q "127.0.1.1" /etc/hosts; then
        sed -i "s/^127\.0\.1\.1.*/127.0.1.1\t$NEW_HOSTNAME/" /etc/hosts
    else
        printf '127.0.1.1\t%s\n' "$NEW_HOSTNAME" >> /etc/hosts
    fi
fi

# --- 3. Regenerate SSH host keys -------------------------------------------
# The stock rootfs ships SSH host keys baked into the image   every flashed
# device starts identical, which trips "host key changed" warnings the moment
# two are on the same network. Regenerate per device.
echo "[personalize] regenerating SSH host keys"
rm -f /etc/ssh/ssh_host_*key /etc/ssh/ssh_host_*key.pub
ssh-keygen -A
systemctl restart ssh 2>/dev/null || systemctl restart sshd 2>/dev/null || true

# --- 4. Optional static IP via systemd-networkd ----------------------------
if [ -n "$STATIC_IP" ]; then
    # Find the wired interface (excludes lo, usb0, tun*, docker*, virbr*).
    IFACE="$(ip -o link show 2>/dev/null \
              | awk -F': ' '/state UP/ && $2 !~ /^(lo|usb|tun|docker|virbr|wlx?)/ \
                            {print $2; exit}' \
              | awk '{print $1}')"
    if [ -n "$IFACE" ]; then
        cat > "/etc/systemd/network/10-jetson-av-${IFACE}.network" <<EOF
[Match]
Name=$IFACE

[Network]
Address=$STATIC_IP/24
DHCP=no
EOF
        echo "[personalize] static IP $STATIC_IP on $IFACE"
        systemctl restart systemd-networkd 2>/dev/null || true
    else
        echo "[personalize] WARN: no wired iface found; skipping static IP"
    fi
fi

# --- 5. Marker --------------------------------------------------------------
{
    echo "device_label=$DEVICE_LABEL"
    echo "hostname=$NEW_HOSTNAME"
    echo "static_ip=$STATIC_IP"
    echo "personalized_at=$(date -u -Iseconds)"
} > "$MARKER"
chmod 644 "$MARKER"

echo "[personalize] done   see $MARKER"
