#!/usr/bin/env bash
# Sync all tracked Q10 rootfs overlays (including hotplugd, Weston PM sleep,
# MangoApp HW telemetry + idle suppress, Steam UI Zink, boostd focus, PipeWire
# ALSA fix, and all 19 LPM/PM2/charger kernel modules + depmod) into rootfs.ext4,
# run e2fsck, repack userdata_q10_6g128_linux_20261206.simg, verify, and drop
# the temporary 16 GiB raw rootfs.ext4 unless --keep-raw is passed.
# Run as WSL root: wsl -d Ubuntu-22.04 -u root -- bash /mnt/d/Bin-Download/KTR2/linux-port/tools/sync_and_repack_q10.sh
set -euo pipefail

[[ $(id -u) == 0 ]] || { echo "Run as WSL root" >&2; exit 1; }

KEEP_RAW=0
if [[ "${1:-}" == "--keep-raw" ]]; then
    KEEP_RAW=1
fi

REPO="/mnt/d/Bin-Download/KTR2/linux-port"
OUT="$REPO/out/q10-6g128-steam-linux-20261206"
SIMG="$OUT/userdata-q10-6g128.simg"
KVER="6.1.25-android14-11-maybe-dirty"

if [[ "$KEEP_RAW" -eq 1 ]]; then
    IMG="$OUT/rootfs.ext4"
else
    IMG="/tmp/ktr2-q10-rootfs-work.ext4"
    rm -f "$IMG"
fi

if [[ ! -f "$IMG" ]]; then
    if [[ -f "$OUT/rootfs.ext4" ]]; then
        IMG="$OUT/rootfs.ext4"
    elif [[ -f "$SIMG" ]]; then
        echo "[0/4] Expanding $SIMG -> $IMG via simg2img (native tmpfs/ext4 fast path)..."
        /usr/bin/simg2img "$SIMG" "$IMG"
    else
        echo "Missing both $IMG and $SIMG" >&2
        exit 1
    fi
fi
export KTR2_RAW_IMG="$IMG"

MNT="$(mktemp -d /tmp/ktr2-sync.XXXXXX)"
cleanup() {
    if mountpoint -q "$MNT"; then
        umount "$MNT" || true
    fi
    rmdir "$MNT" 2>/dev/null || true
}
trap cleanup EXIT

echo "[1/4] Loop-mounting $IMG at $MNT..."
mount -t ext4 -o loop,rw "$IMG" "$MNT"

echo "[2/4] Syncing all Q10 binaries, libraries, scripts, configs, firmware, and kernel modules..."
for bin in \
    init \
    ktr2-audio-play \
    ktr2-audio-record \
    ktr2-battery-daemon \
    ktr2-boostd \
    ktr2-bt-bridge \
    ktr2-console \
    ktr2-drm-scanout \
    ktr2-game-mode \
    ktr2-game-session \
    ktr2-gpu-render \
    ktr2-haptic \
    ktr2-hotplugd \
    ktr2-input-capture \
    ktr2-input-seat \
    ktr2-inputd \
    ktr2-kms-handoff \
    ktr2-login \
    ktr2-nm-migrate \
    ktr2-powerbuttond \
    ktr2-steam-client \
    ktr2-steam-seed-install \
    ktr2-steam-storage \
    ktr2-steamos-manager \
    ktr2-suspend \
    ktr2-volumed \
    ktr2-wifi \
    ktr2-wifi-dhcp-hook \
    ktr2-wifi-nvram-power; do
    install -o 0 -g 0 -m 0755 "$REPO/rootfs/usr/sbin/$bin" "$MNT/usr/sbin/$bin"
done

install -o 0 -g 0 -m 0755 "$REPO/rootfs/usr/bin/mangoapp" "$MNT/usr/bin/mangoapp"
install -o 0 -g 0 -m 0755 "$REPO/rootfs/usr/bin/steamos-session-select" "$MNT/usr/bin/steamos-session-select"
mkdir -p "$MNT/usr/bin/steamos-polkit-helpers"
install -o 0 -g 0 -m 0755 "$REPO/rootfs/usr/bin/steamos-polkit-helpers/steamos-priv-write" "$MNT/usr/bin/steamos-polkit-helpers/steamos-priv-write"
install -o 0 -g 0 -m 0755 "$REPO/rootfs/usr/bin/steamos-polkit-helpers/steamos-set-timezone" "$MNT/usr/bin/steamos-polkit-helpers/steamos-set-timezone"

install -o 0 -g 0 -m 0755 "$OUT/gamescope-kbase-v6" "$MNT/usr/bin/gamescope"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/usr/lib/aarch64-linux-gnu/libktr2_sysvipc.so" "$MNT/usr/lib/aarch64-linux-gnu/libktr2_sysvipc.so"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/usr/lib/aarch64-linux-gnu/libktr2_mango_hw.so" "$MNT/usr/lib/aarch64-linux-gnu/libktr2_mango_hw.so"
mkdir -p "$MNT/usr/lib/aarch64-linux-gnu/weston"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/usr/lib/aarch64-linux-gnu/weston/ktr2-weston-pm.so" "$MNT/usr/lib/aarch64-linux-gnu/weston/ktr2-weston-pm.so"

install -o 0 -g 0 -m 0755 "$REPO/rootfs/etc/init.d/ktr2-rcS" "$MNT/etc/init.d/ktr2-rcS"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/etc/ktr2-modules" "$MNT/etc/ktr2-modules"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/etc/mdev.conf" "$MNT/etc/mdev.conf"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/etc/inittab" "$MNT/etc/inittab"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/etc/ktr2/weston.ini" "$MNT/etc/ktr2/weston.ini"
mkdir -p "$MNT/etc/pipewire/pipewire.conf.d"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/etc/pipewire/pipewire.conf.d/10-ktr2-alsa.conf" "$MNT/etc/pipewire/pipewire.conf.d/10-ktr2-alsa.conf"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/etc/dbus-1/system.d/ktr2-bluetooth.conf" "$MNT/etc/dbus-1/system.d/ktr2-bluetooth.conf"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/etc/dbus-1/system.d/ktr2-steamos-system.conf" "$MNT/etc/dbus-1/system.d/ktr2-steamos-system.conf"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/etc/bluetooth/main.conf" "$MNT/etc/bluetooth/main.conf"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/etc/wireplumber/bluetooth.lua.d/51-ktr2-bluetooth.lua" "$MNT/etc/wireplumber/bluetooth.lua.d/51-ktr2-bluetooth.lua"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/etc/NetworkManager/conf.d/99-ktr2.conf" "$MNT/etc/NetworkManager/conf.d/99-ktr2.conf"
install -o 0 -g 0 -m 0755 "$REPO/rootfs/etc/NetworkManager/dispatcher.d/99-ktr2-wifi-tune" "$MNT/etc/NetworkManager/dispatcher.d/99-ktr2-wifi-tune"
rm -f "$MNT/etc/NetworkManager/conf.d/default-wifi-powersave-on.conf"

mkdir -p "$MNT/lib/firmware"
install -o 0 -g 0 -m 0644 "$REPO/rootfs/lib/firmware/ocs72xxx_cf.bin" "$MNT/lib/firmware/ocs72xxx_cf.bin"

MOD_DIR="$MNT/lib/modules/$KVER"
mkdir -p "$MOD_DIR/extra"
for ko in "$REPO/rootfs/lib/modules/$KVER/extra"/*.ko; do
    [[ -f "$ko" ]] || continue
    install -o 0 -g 0 -m 0644 "$ko" "$MOD_DIR/extra/$(basename "$ko")"
done
chown -R 0:0 "$MNT/lib/modules"
: > "$MOD_DIR/modules.order"
: > "$MOD_DIR/modules.builtin"
/sbin/depmod -b "$MNT" "$KVER"

rm -rf "$MNT/usr/sbin/__pycache__"

sync
umount "$MNT"
rmdir "$MNT"
trap - EXIT

echo "[3/4] Running e2fsck -fn and repacking Android sparse image..."
/usr/sbin/e2fsck -fn "$IMG"
python3 "$REPO/tools/repack_q10_6g128_sparse.py"

echo "[4/4] Running full package verification..."
python3 "$REPO/tools/verify_q10_6g128_package.py"

if [[ "$KEEP_RAW" -eq 0 ]]; then
    echo "Removing temporary 16 GiB raw $IMG to save disk space (simg2img can restore it anytime)..."
    rm -f "$IMG"
fi
