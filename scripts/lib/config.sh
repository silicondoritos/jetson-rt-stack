# shellcheck shell=bash
# =============================================================================
# scripts/lib/config.sh   sourced by every script that needs the pin manifest.
# =============================================================================
# Source this with:
#     . "$(dirname "${BASH_SOURCE[0]}")/lib/config.sh"   # from scripts/
# or:
#     . "$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)/lib/config.sh"
#
# It loads versions.env into the environment and derives canonical paths.
# Idempotent   safe to re-source.
# =============================================================================

# --- Locate REPO_ROOT in a way that works whether sourced from a script
# living at scripts/, scripts/lib/, or anywhere else under the repo. -----------
__cfg_self="${BASH_SOURCE[0]}"
__cfg_dir="$(cd "$(dirname "$__cfg_self")" && pwd)"
# config.sh sits at scripts/lib/config.sh → REPO_ROOT is two levels up.
REPO_ROOT="$(cd "$__cfg_dir/../.." && pwd)"
export REPO_ROOT

# --- Load versions.env -------------------------------------------------------
VERSIONS_ENV="$REPO_ROOT/versions.env"
if [ -f "$VERSIONS_ENV" ]; then
    # shellcheck disable=SC1090
    set -a
    . "$VERSIONS_ENV"
    set +a
else
    echo "[config.sh] WARN: $VERSIONS_ENV not found   using built-in defaults" >&2
fi

# --- Derived paths (canonical) ------------------------------------------------
# Build workspace: where Phase 1 unpacks L4T. Inside the build container the
# repo is bind-mounted at /home/j/dev/custom_kernel, so this resolves there;
# on the host (when running 03_bake / 04_flash etc.) it resolves to REPO_ROOT.
BUILD_WORKSPACE="${BUILD_WORKSPACE:-$REPO_ROOT/latest_jetson}"
L4T_DIR="$BUILD_WORKSPACE/Linux_for_Tegra"
SOURCE_DIR="$L4T_DIR/source"
KERNEL_SRC="$SOURCE_DIR/kernel/kernel-jammy-src"
ROOTFS="$L4T_DIR/rootfs"
KERNEL_OUT="$L4T_DIR/kernel"
DTB_OUT="$KERNEL_OUT/dtb"
HEADERS_STAGING="$L4T_DIR/staging/kernel-headers"
EXPECTED_VERMAGIC_FILE="$L4T_DIR/EXPECTED_VERMAGIC"
BUILD_MANIFEST="$L4T_DIR/BUILD_MANIFEST.json"

# --- External vendor trees (siblings of REPO_ROOT/* via the .env names) -----
# ${VAR:-default} fallbacks are the "built-in defaults" promised above: staged
# on-target copies (e.g. /home/j/phase5/lib) have no versions.env and run
# under `set -u`, so every pin referenced here must have a default.
AXELERA_DRIVER_DIR="$REPO_ROOT/${EXTERNAL_AXELERA_DRIVER:-axelera-driver}"
VOYAGER_SDK_DIR="$REPO_ROOT/${EXTERNAL_VOYAGER_SDK:-voyager-sdk}"
ZEDX_DRIVER_DIR="$REPO_ROOT/${EXTERNAL_ZEDX_DRIVER:-zedx-driver}"
ZED_SDK_DIR="$REPO_ROOT/${EXTERNAL_ZED_SDK:-zed-sdk}"

# --- Required tarballs -------------------------------------------------------
# Resolution is intentionally forgiving (NVIDIA ships "R36.4.3", the repo pins
# "r36.4.3" -- nobody should have to rename a 2 GB file):
#   1. honor an explicit per-tarball override (export TARBALL_L4T_PATH=/abs/file)
#   2. else look in $TARBALL_DIR (default = repo root; export to point elsewhere)
#   3. else match the filename case-insensitively in $TARBALL_DIR (R vs r, etc.)
# Falls back to the canonical path so a "missing" message still names the file.
TARBALL_DIR="${TARBALL_DIR:-$REPO_ROOT}"
__resolve_tarball() {
    local override="$1" name="$2" exact match
    if [ -n "$override" ] && [ -f "$override" ]; then printf '%s' "$override"; return; fi
    exact="$TARBALL_DIR/$name"
    if [ -f "$exact" ]; then printf '%s' "$exact"; return; fi
    match="$(find "$TARBALL_DIR" -maxdepth 1 -type f -iname "$name" 2>/dev/null | head -1)"
    if [ -n "$match" ]; then printf '%s' "$match"; return; fi
    printf '%s' "$exact"
}
TARBALL_L4T_PATH="$(__resolve_tarball "${TARBALL_L4T_PATH:-}" "${TARBALL_L4T:-Jetson_Linux_r36.4.3_aarch64.tbz2}")"
TARBALL_ROOTFS_PATH="$(__resolve_tarball "${TARBALL_ROOTFS_PATH:-}" "${TARBALL_ROOTFS:-Tegra_Linux_Sample-Root-Filesystem_r36.4.3_aarch64.tbz2}")"
TARBALL_PUBLIC_SOURCES_PATH="$(__resolve_tarball "${TARBALL_PUBLIC_SOURCES_PATH:-}" "${TARBALL_PUBLIC_SOURCES:-public_sources.tbz2}")"

# --- Toolchain (in Docker container) ----------------------------------------
TOOLCHAIN_DIR="${TOOLCHAIN_INSTALL_PREFIX:-/opt}/${BOOTLIN_TOOLCHAIN:-aarch64--glibc--stable-2022.08-1}"
CROSS_COMPILE_BIN="$TOOLCHAIN_DIR/bin/${BOOTLIN_PREFIX:-aarch64-buildroot-linux-gnu-}"

# --- Critical kernel files for audit gates ----------------------------------
PCIE_DESIGNWARE_H="$KERNEL_SRC/drivers/pci/controller/dwc/pcie-designware.h"
DEFCONFIG_PATH="$KERNEL_SRC/arch/arm64/configs/defconfig"
# The template apply_binaries.sh copies to rootfs/boot/extlinux/ at flash time.
# Inject/audit RT boot args HERE (the rootfs copy does not exist until flash).
EXTLINUX_CONF="$L4T_DIR/bootloader/extlinux.conf"

# --- Critical artifacts -----------------------------------------------------
KERNEL_IMAGE="$KERNEL_OUT/Image"
ZED_DTBO_NAME=tegra234-p3768-camera-zedlink-mono-sl-overlay.dtbo

export BUILD_WORKSPACE L4T_DIR SOURCE_DIR KERNEL_SRC ROOTFS KERNEL_OUT \
       DTB_OUT HEADERS_STAGING EXPECTED_VERMAGIC_FILE BUILD_MANIFEST \
       AXELERA_DRIVER_DIR VOYAGER_SDK_DIR ZEDX_DRIVER_DIR ZED_SDK_DIR \
       TARBALL_DIR TARBALL_L4T_PATH TARBALL_ROOTFS_PATH TARBALL_PUBLIC_SOURCES_PATH \
       TOOLCHAIN_DIR CROSS_COMPILE_BIN \
       PCIE_DESIGNWARE_H DEFCONFIG_PATH EXTLINUX_CONF \
       KERNEL_IMAGE ZED_DTBO_NAME

# --- Load .config (kconfiglib output) ----------------------------------------
# Sourced after versions.env so CONFIG_* vars never shadow version pins.
# Scripts access options as: ${CONFIG_AXELERA_METIS:-y}  (with safe default).
# If .config is absent the build still works   all scripts use fallback defaults
# that match the committed defconfig.
KCONFIG_FILE="$REPO_ROOT/.config"
if [ -f "$KCONFIG_FILE" ]; then
    # Strip comment lines and blank lines before sourcing. String values like
    # CONFIG_FCU_TTY="/dev/ttyTHS1" need quoting preserved   sed passes them
    # through unchanged. "# CONFIG_FOO is not set" (how Kconfig records a bool
    # turned OFF) is translated to CONFIG_FOO=n first: dropped as a comment,
    # the option would be unset and every ${CONFIG_FOO:-y} default would turn
    # it back on (e.g. picking a non-RT preemption model or another nvpmodel
    # mode in menuconfig would be silently ignored).
    # eval of the filtered text rather than `. <(...)`: bash 3.2 (macOS) cannot
    # source a process substitution and silently loads nothing.
    set -a
    eval "$(sed -e 's/^#[[:space:]]*\(CONFIG_[A-Za-z0-9_]*\) is not set[[:space:]]*$/\1=n/' \
                -e '/^[[:space:]]*#/d' -e '/^[[:space:]]*$/d' "$KCONFIG_FILE")"
    set +a
else
    echo "[config.sh] NOTE: no .config found   run 'make defconfig' or 'make menuconfig'" >&2
fi

export KCONFIG_FILE

# --- Resolve the PCIe link-wait value -----------------------------------------
# LINK_WAIT_MAX_RETRIES is a #define in pcie-designware.h. The axelera plugin
# (which patches the header) and pre_flash_audit (which checks it) both read
# CONFIG_PCIE_LINK_WAIT_MAX_RETRIES, so there is exactly one resolved value:
#   1. the Kconfig option CONFIG_PCIE_LINK_WAIT_MAX_RETRIES from .config
#      (make menuconfig / make defconfig), if set;
#   2. else the versions.env default PCIE_LINK_WAIT_MAX_RETRIES (200).
# Kconfig and defconfig default to the same 200, so the two only differ when
# someone deliberately changes one; say so instead of silently picking one.
if [ -n "${CONFIG_PCIE_LINK_WAIT_MAX_RETRIES:-}" ] && [ -n "${PCIE_LINK_WAIT_MAX_RETRIES:-}" ] \
   && [ "$CONFIG_PCIE_LINK_WAIT_MAX_RETRIES" != "$PCIE_LINK_WAIT_MAX_RETRIES" ]; then
    echo "[config.sh] NOTE: CONFIG_PCIE_LINK_WAIT_MAX_RETRIES=$CONFIG_PCIE_LINK_WAIT_MAX_RETRIES from .config/environment overrides the versions.env default ($PCIE_LINK_WAIT_MAX_RETRIES)" >&2
fi
export CONFIG_PCIE_LINK_WAIT_MAX_RETRIES="${CONFIG_PCIE_LINK_WAIT_MAX_RETRIES:-${PCIE_LINK_WAIT_MAX_RETRIES:-200}}"

# --- Done --------------------------------------------------------------------
JETSON_AV_CONFIG_LOADED=1
export JETSON_AV_CONFIG_LOADED
