#!/usr/bin/env bash
# Private graphics ABI built against Noble; never replace system glibc/libraries.
set -euo pipefail
PREFIX=/opt/ktr2/gamescope-runtime
LIBDIR=lib/aarch64-linux-gnu
INPUT=/q10-input/noble-deps
WORK=/q10-build/noble-deps
OUTPUT=/q10-output
mkdir -p "$WORK" "$PREFIX" "$OUTPUT"
export PKG_CONFIG_PATH="$PREFIX/$LIBDIR/pkgconfig:$PREFIX/share/pkgconfig"
export PATH="$PREFIX/bin:$PATH"
export LD_LIBRARY_PATH="$PREFIX/$LIBDIR"
export CPPFLAGS="-I$PREFIX/include"
export LDFLAGS="-L$PREFIX/$LIBDIR -Wl,-rpath,$PREFIX/$LIBDIR"
export CFLAGS='-march=armv8.2-a+fp16+dotprod -mtune=cortex-a78'
export CXXFLAGS="$CFLAGS"
git config --global --add safe.directory '*'
setup() {
    local build=$1 source=$2
    shift 2
    local resume=()
    if [ -f "$build/meson-private/coredata.dat" ]; then
        resume=(--reconfigure --clearcache)
    fi
    meson setup "${resume[@]}" "$build" "$source" \
        --prefix="$PREFIX" --libdir="$LIBDIR" --buildtype=release \
        --wrap-mode=nodownload "$@"
}
prepare() {
    local name=$1 expected=$2
    local source=$WORK/$name
    if [ -d "$source/.git" ] && [ "$(git -C "$source" rev-parse HEAD)" != "$expected" ]; then
        rm -rf "$source" "$WORK/$name-build"
    fi
    if [ ! -d "$source/.git" ]; then
        [ ! -e "$source" ] || { echo "unexpected dependency directory: $source" >&2; exit 2; }
        cp -a "$INPUT/$name" "$source"
        chown -R 0:0 "$source"
        git -C "$source" -c core.autocrlf=false -c core.symlinks=true checkout-index -f -a
    fi
    [ "$(git -C "$source" rev-parse HEAD)" = "$expected" ] || exit 2
}
meson_dep() {
    local name=$1 commit=$2
    shift 2
    prepare "$name" "$commit"
    local source=$WORK/$name build=$WORK/$name-build
    printf 'PHASE=dependency-build name=%s commit=%s\n' "$name" "$commit"
    setup "$build" "$source" "$@"
    meson compile -C "$build" -j 2
    meson install -C "$build" --no-rebuild
}
prepare vulkan-headers 2fa203425eb4af9dfc6b03f97ef72b0b5bcb8350
cmake -S "$WORK/vulkan-headers" -B "$WORK/vulkan-headers-build" \
    -DCMAKE_INSTALL_PREFIX="$PREFIX" -DVULKAN_HEADERS_ENABLE_TESTS=OFF
cmake --install "$WORK/vulkan-headers-build"
meson_dep wayland 736d12ac67c20c60dc406dc49bb06be878501f86 \
    -Dtests=false -Ddocumentation=false -Ddtd_validation=false
meson_dep wayland-protocols 88223018d1b578d0d8869866da66d9608e05f928 -Dtests=false
meson_dep libdrm 33fab8cbca7f7581e955a675597d14412702edc4 \
    -Dauto_features=disabled -Dtests=false
meson_dep pixman 9cc163c9da0fb4da430641715313d95a6ec466d9 \
    -Dtests=disabled -Ddemos=disabled -Dgtk=disabled -Dlibpng=disabled
meson_dep libxkbcommon 76740e0c4583ae49675e7ba8213d31ee09aa00d2 \
    -Denable-tools=false -Denable-docs=false -Denable-x11=false \
    -Denable-xkbregistry=false -Denable-bash-completion=false
pkg-config --modversion wayland-server wayland-client wayland-protocols libdrm pixman-1 xkbcommon \
    > "$OUTPUT/private-dependency-versions.txt"
cp "$INPUT/dependencies.json" "$OUTPUT/private-dependency-sources.json"
printf 'PHASE=dependencies-complete prefix=%s\n' "$PREFIX"
