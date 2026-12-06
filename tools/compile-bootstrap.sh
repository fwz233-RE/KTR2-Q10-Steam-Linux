#!/usr/bin/env bash
# Local build only. No adb/fastboot, mounts, sudo, or downloads.
set -euo pipefail
ROOT="$(cd "$(dirname "$0")/.." && pwd)"
OUT="${KTR2_OUT:-${ROOT}/out/early-userspace-20261009}"
mkdir -p "${OUT}"
if [[ "${KTR2_ALLOW_OVERWRITE:-0}" != 1 && ( -e "${OUT}/ktr2-init-aarch64" || -e "${OUT}/ktr2-init-host" ) ]]; then
    echo "Refusing to overwrite existing bootstrap output: ${OUT}"
    echo 'Choose a new KTR2_OUT for a new build.'
    exit 1
fi
export SOURCE_DATE_EPOCH=1791547200
build_id="$(sha256sum "${ROOT}/bootstrap/init.c")"
build_id="${build_id%% *}"
flags=(-std=c11 -O2 -Wall -Wextra -Werror -Wformat=2 -fno-ident -static -Wl,--build-id=sha1 "-DKTR2_BUILD_ID=\"${build_id}\"")
aarch64-linux-gnu-gcc "${flags[@]}" "${ROOT}/bootstrap/init.c" -o "${OUT}/ktr2-init-aarch64"
gcc "${flags[@]}" "${ROOT}/bootstrap/init.c" -o "${OUT}/ktr2-init-host"
"${OUT}/ktr2-init-host" --self-test
qemu-aarch64-static "${OUT}/ktr2-init-aarch64" --self-test
set +e
qemu-aarch64-static "${OUT}/ktr2-init-aarch64"
status=$?
set -e
[[ "${status}" -eq 2 ]] || { echo 'ERROR: PID 1 guard test failed'; exit 1; }
gcc "${flags[@]}" "${ROOT}/bootstrap/test-init.c" -o "${OUT}/test-init-host"
aarch64-linux-gnu-gcc "${flags[@]}" "${ROOT}/bootstrap/test-init.c" -o "${OUT}/test-init-aarch64"
"${OUT}/test-init-host"
qemu-aarch64-static "${OUT}/test-init-aarch64"
gcc "${flags[@]}" "${ROOT}/bootstrap/test-startup.c" -o "${OUT}/test-startup-host"
aarch64-linux-gnu-gcc "${flags[@]}" "${ROOT}/bootstrap/test-startup.c" -o "${OUT}/test-startup-aarch64"
"${OUT}/test-startup-host"
qemu-aarch64-static "${OUT}/test-startup-aarch64"
gcc "${flags[@]}" "${ROOT}/bootstrap/test-internal-root.c" -o "${OUT}/test-internal-root-host"
aarch64-linux-gnu-gcc "${flags[@]}" "${ROOT}/bootstrap/test-internal-root.c" -o "${OUT}/test-internal-root-aarch64"
"${OUT}/test-internal-root-host"
qemu-aarch64-static "${OUT}/test-internal-root-aarch64"
gcc "${flags[@]}" "${ROOT}/bootstrap/test-display-hold.c" -o "${OUT}/test-display-hold-host"
aarch64-linux-gnu-gcc "${flags[@]}" "${ROOT}/bootstrap/test-display-hold.c" -o "${OUT}/test-display-hold-aarch64"
"${OUT}/test-display-hold-host"
qemu-aarch64-static "${OUT}/test-display-hold-aarch64"
gcc "${flags[@]}" "${ROOT}/bootstrap/test-usb.c" -o "${OUT}/test-usb-host"
aarch64-linux-gnu-gcc "${flags[@]}" "${ROOT}/bootstrap/test-usb.c" -o "${OUT}/test-usb-aarch64"
"${OUT}/test-usb-host"
qemu-aarch64-static "${OUT}/test-usb-aarch64"
gcc "${flags[@]}" "${ROOT}/bootstrap/test-configfs.c" -o "${OUT}/test-configfs-host"
aarch64-linux-gnu-gcc "${flags[@]}" "${ROOT}/bootstrap/test-configfs.c" -o "${OUT}/test-configfs-aarch64"
"${OUT}/test-configfs-host"
qemu-aarch64-static "${OUT}/test-configfs-aarch64"
gcc "${flags[@]}" "${ROOT}/bootstrap/test-module-supervision.c" -o "${OUT}/test-module-supervision-host"
aarch64-linux-gnu-gcc "${flags[@]}" "${ROOT}/bootstrap/test-module-supervision.c" -o "${OUT}/test-module-supervision-aarch64"
"${OUT}/test-module-supervision-host"
qemu-aarch64-static "${OUT}/test-module-supervision-aarch64"
gcc "${flags[@]}" "${ROOT}/bootstrap/test-rootfs-bootlog.c" -o "${OUT}/test-rootfs-bootlog-host"
"${OUT}/test-rootfs-bootlog-host"
printf '%s\n' "${build_id}" > "${OUT}/init-source-sha256.txt"
printf 'Static ARM64 early userspace built and self-tested: %s\n' "${OUT}/ktr2-init-aarch64"
