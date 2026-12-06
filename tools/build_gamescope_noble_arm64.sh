#!/usr/bin/env bash
# Trusted build driver, copied outside the downloaded source tree.
# Keep this container between attempts; do not discard apt/source/build progress.
set -euo pipefail
export DEBIAN_FRONTEND=noninteractive
export LC_ALL=C.UTF-8
export CFLAGS='-march=armv8.2-a+fp16+dotprod -mtune=cortex-a78'
export CXXFLAGS="$CFLAGS"
export CMAKE_BUILD_PARALLEL_LEVEL=2
SOURCE_URL=https://github.com/OpenGamingCollective/gamescope.git
SOURCE_TAG=3.17.0-ogc1
EXPECTED_SOURCE_COMMIT=4246b87f49d6116d5f863131dcc401fc52840644
SOURCE_INPUT=/q10-input/gamescope-source
SOURCE=/q10-build/gamescope
OUTPUT=/q10-output
mkdir -p /q10-build "$OUTPUT"
exec > >(tee "$OUTPUT/build.log") 2>&1
[ "$(dpkg --print-architecture)" = arm64 ] || { echo 'wrong container architecture'; exit 2; }
printf 'PHASE=ubuntu-dependencies architecture=arm64\n'
# Use the official HTTPS ports archive. The default HTTP endpoint intermittently
# returned a truncated arm64 universe index in the retained build container.
cat > /etc/apt/sources.list.d/ubuntu.sources <<'EOF'
Types: deb
URIs: https://ports.ubuntu.com/ubuntu-ports
Suites: noble noble-updates noble-security
Components: main restricted universe multiverse
Architectures: arm64
Signed-By: /usr/share/keyrings/ubuntu-archive-keyring.gpg
EOF
apt_update_log=/q10-output/apt-update.log
rm -f "$apt_update_log"
if ! apt-get update -o APT::Update::Error-Mode=any -o Acquire::Retries=3 2>&1 | tee "$apt_update_log"; then
    echo 'apt-get update failed' >&2
    exit 1
fi
if grep -Eq '^(Err:|W: Failed to fetch|W: Some index files failed)' "$apt_update_log"; then
    echo 'apt indexes are incomplete; refusing to install from partial metadata' >&2
    exit 1
fi
apt-cache show build-essential >/dev/null 2>&1 || {
    echo 'build-essential is absent after a complete apt update' >&2
    exit 1
}
apt-get install -y --no-install-recommends \
    git ca-certificates build-essential cmake meson ninja-build pkg-config \
    python3 python3-jinja2 python3-setuptools python3-pip python3-venv \
    patch curl file binutils glslang-tools spirv-tools wayland-protocols \
    libwayland-dev libx11-dev libx11-xcb-dev libxdamage-dev libxfixes-dev \
    libxcomposite-dev libxrender-dev libxext-dev libxxf86vm-dev libxres-dev \
    libxi-dev libxtst-dev libxmu-dev libxcursor-dev libxcb-composite0-dev \
    libxcb-icccm4-dev libxcb-res0-dev libxcb-render-util0-dev \
    libdrm-dev libinput-dev libseat-dev libpipewire-0.3-dev libpixman-1-dev \
    libxkbcommon-dev libvulkan-dev libsdl2-dev libavif-dev liblcms2-dev \
    libdecor-0-dev libcap-dev libudev-dev libdisplay-info-dev \
    libluajit-5.1-dev libeis-dev libliftoff-dev libglm-dev libstb-dev \
    libexpat1-dev libffi-dev libxml2-dev bison flex hwdata xwayland libxcb-ewmh-dev
printf 'PHASE=source tag=%s\n' "$SOURCE_TAG"
if [ ! -d "$SOURCE/.git" ]; then
    [ ! -e "$SOURCE" ] || { echo 'refusing unexpected source directory'; exit 2; }
    [ -d "$SOURCE_INPUT/.git" ] || { echo 'complete host-fetched source is required'; exit 2; }
    cp -a "$SOURCE_INPUT" "$SOURCE"
fi
git config --global --add safe.directory '*'
git config --global --add safe.directory "$SOURCE"
[ "$(git -C "$SOURCE" remote get-url origin)" = "$SOURCE_URL" ] || exit 2
[ "$(git -C "$SOURCE" rev-parse HEAD)" = "$EXPECTED_SOURCE_COMMIT" ] || exit 2
[ "$(git -C "$SOURCE" rev-parse "$SOURCE_TAG^{commit}")" = "$EXPECTED_SOURCE_COMMIT" ] || exit 2
git -C "$SOURCE" submodule status --recursive > "$OUTPUT/submodules-before-patches.txt"
if grep -Eq '^[-+U]' "$OUTPUT/submodules-before-patches.txt"; then
    echo 'submodules are missing or do not match the pinned source' >&2
    exit 2
fi
# Recreate tracked worktrees from git objects after transfer from Windows.
# This affects only a fresh private build copy and restores POSIX links/LF.
if [ ! -e /q10-build/source-normalized ]; then
    [ ! -e /q10-build/armada-patches-applied ] || exit 2
    git -C "$SOURCE" -c core.autocrlf=false -c core.symlinks=true checkout-index -f -a
    git -C "$SOURCE" submodule foreach --recursive \
        'git -c core.autocrlf=false -c core.symlinks=true checkout-index -f -a'
    touch /q10-build/source-normalized
fi
# Checkpoint each strict patch so a failure does not replay earlier patches.
mkdir -p /q10-build/patch-checkpoints /q10-input/normalized-patches
: > "$OUTPUT/patches.sha256"
for input_patch in /q10-input/patches/[0-9][0-9][0-9][0-9]-*.patch; do
    [ -f "$input_patch" ] || exit 2
    name=$(basename "$input_patch")
    normalized=/q10-input/normalized-patches/$name
    sed 's/\r$//' "$input_patch" > "$normalized"
    digest=$(sha256sum "$normalized" | cut -d ' ' -f 1)
    printf '%s  %s\n' "$digest" "$name" >> "$OUTPUT/patches.sha256"
    checkpoint=/q10-build/patch-checkpoints/$name.sha256
    if [ -f "$checkpoint" ]; then
        [ "$(cat "$checkpoint")" = "$digest" ] || exit 2
        continue
    fi
    patch --batch --forward --fuzz=0 --dry-run -d "$SOURCE" -p1 < "$normalized"
    patch --batch --forward --fuzz=0 -d "$SOURCE" -p1 < "$normalized"
    printf '%s\n' "$digest" > "$checkpoint"
done
if [ -f /q10-input/kbase-compat.patch ]; then
    patch --batch --forward --fuzz=0 --dry-run -d "$SOURCE" -p1 < /q10-input/kbase-compat.patch
    patch --batch --forward --fuzz=0 -d "$SOURCE" -p1 < /q10-input/kbase-compat.patch
    sha256sum /q10-input/kbase-compat.patch > "$OUTPUT/kbase-compat.patch.sha256"
fi
touch /q10-build/armada-patches-applied
git -C "$SOURCE" rev-parse HEAD > "$OUTPUT/gamescope.commit"
git -C "$SOURCE" submodule status --recursive > "$OUTPUT/submodules.txt"
dpkg-query -W > "$OUTPUT/packages.txt"
# Meson wrap-git sources carry headers only; apply the repository's pinned
# packagefiles so the fallback dependency declarations exist offline.
for wrap in glm stb; do
    [ -f "$SOURCE/subprojects/packagefiles/$wrap/meson.build" ] || exit 2
    cp "$SOURCE/subprojects/packagefiles/$wrap/meson.build" "$SOURCE/subprojects/$wrap/meson.build"
done
# libdisplay-info's test subdirectory pulls in a large v4l-utils test tree even
# when gamescope tests are disabled. It is not part of the runtime dependency.
# Keep this narrow build-only delta recorded for the candidate audit.
if [ ! -e /q10-build/libdisplay-info-tests-disabled ]; then
    sed -i "/^subdir('test')$/d" "$SOURCE/subprojects/libdisplay-info/meson.build"
    sha256sum "$SOURCE/subprojects/libdisplay-info/meson.build" > "$OUTPUT/libdisplay-info-meson.sha256"
    touch /q10-build/libdisplay-info-tests-disabled
fi
cp "$SOURCE/meson.build" "$OUTPUT/source-meson.build"
for options in meson_options.txt meson.options; do
    [ ! -f "$SOURCE/$options" ] || cp "$SOURCE/$options" "$OUTPUT/source-$options"
done
printf 'PHASE=private-dependencies\n'
if [ ! -e /q10-build/private-dependencies-complete ]; then
    /bin/bash /root/build-deps.sh
    touch /q10-build/private-dependencies-complete
fi
export PKG_CONFIG_PATH=/opt/ktr2/gamescope-runtime/lib/aarch64-linux-gnu/pkgconfig:/opt/ktr2/gamescope-runtime/share/pkgconfig:${PKG_CONFIG_PATH:-}
export CPPFLAGS=-I/opt/ktr2/gamescope-runtime/include
export LDFLAGS='-L/opt/ktr2/gamescope-runtime/lib/aarch64-linux-gnu -Wl,-rpath,/opt/ktr2/gamescope-runtime/lib/aarch64-linux-gnu'
printf 'PHASE=configure cpu_flags=%s\n' "$CFLAGS"
meson setup "$SOURCE/build-q10" "$SOURCE" \
    --prefix=/usr --libdir=lib/aarch64-linux-gnu --buildtype=release \
    -Dforce_fallback_for=vkroots,wlroots,libliftoff \
    -Denable_tests=false
printf 'PHASE=compile jobs=1\n'
meson compile -C "$SOURCE/build-q10" -j 1
DESTDIR="$OUTPUT/stage" meson install -C "$SOURCE/build-q10" --no-rebuild
mkdir -p "$OUTPUT/stage/opt/ktr2/gamescope-runtime"
cp -a /opt/ktr2/gamescope-runtime/. "$OUTPUT/stage/opt/ktr2/gamescope-runtime/"
file "$OUTPUT/stage/usr/bin/gamescope" > "$OUTPUT/gamescope-file.txt"
readelf --version-info "$OUTPUT/stage/usr/bin/gamescope" > "$OUTPUT/gamescope-symbol-versions.txt"
sha256sum "$OUTPUT/stage/usr/bin/gamescope" > "$OUTPUT/gamescope.sha256"
printf 'PHASE=complete device_operations=false\n'
