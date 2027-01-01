#!/usr/bin/env bash
# G7615AV5 Syzygy Open Boot (SOBS v1.0) — One-Command Reproducible Build
#
# Produces:
#   1) out/g7615av5-syzygy-m619-uimg.bin   (256 KiB padded legacy uImage, Web UI + slots)
#   2) out/g7615av5-install-syzygy-uboot   (static ARM64 root-shell one-command installer)
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
STAMP="${STAMP:-$(date +%Y%m%d)}"
NCPU="$(nproc 2>/dev/null || echo 4)"
JOBS="${JOBS:-$(( NCPU < 16 ? NCPU : 16 ))}"
CROSS_COMPILE="${CROSS_COMPILE:-aarch64-linux-gnu-}"
# Clean mainline U-Boot v2025.01 source: point UBOOT_SRC at a local checkout to build
# offline, otherwise it is cloned from UBOOT_REPO (depth 1, tag v2025.01).
UBOOT_SRC="${UBOOT_SRC:-}"
UBOOT_REPO="${UBOOT_REPO:-https://github.com/u-boot/u-boot.git}"
DTC="${DTC:-}"
BUILD_ROOT="${BUILD_ROOT:-${ROOT}/build}"
WORK_SRC="${BUILD_ROOT}/u-boot-src"
WORK_BLD="${BUILD_ROOT}/u-boot-out"
OUT="${OUT_DIR:-${ROOT}/out}"

for tool in "${CROSS_COMPILE}gcc" bison flex python3 patch; do
  command -v "$tool" >/dev/null 2>&1 || { echo "FATAL: missing required build tool: $tool" >&2; exit 1; }
done

mkdir -p "$BUILD_ROOT" "$OUT"

echo "=== [1/5] Preparing clean mainline U-Boot v2025.01 source tree ==="
rm -rf "$WORK_SRC"
if [ -n "$UBOOT_SRC" ] && [ -d "${UBOOT_SRC}/.git" ]; then
  git clone -q --no-hardlinks --single-branch --branch v2025.01 "$UBOOT_SRC" "$WORK_SRC"
  git -C "$WORK_SRC" checkout -qf v2025.01
elif [ -n "$UBOOT_SRC" ] && [ -d "$UBOOT_SRC" ]; then
  cp -a "$UBOOT_SRC" "$WORK_SRC"
else
  git clone -q --depth 1 --single-branch --branch v2025.01 "$UBOOT_REPO" "$WORK_SRC"
fi

echo "=== [2/5] Applying G7615AV5 Kconfig patch & Syzygy board overlay ==="
cd "$WORK_SRC"
patch -p1 < "${ROOT}/uboot-overlay/patches/0001-zte-zx279133-g7615av5-kconfig-makefile.patch"
cp -a "${ROOT}/uboot-overlay/arch/." "${WORK_SRC}/arch/"
cp -a "${ROOT}/uboot-overlay/board/." "${WORK_SRC}/board/"
cp -a "${ROOT}/uboot-overlay/configs/." "${WORK_SRC}/configs/"
cp -a "${ROOT}/uboot-overlay/drivers/." "${WORK_SRC}/drivers/"
cp -a "${ROOT}/uboot-overlay/include/." "${WORK_SRC}/include/"

echo "=== [3/5] Generating deterministic gzip -9 Web Recovery UI header ==="
python3 "${ROOT}/scripts/gen_web_gz.py" "${ROOT}/web/index.html" "${WORK_SRC}/board/zte/zx279133_g7615av5/g7615_web_gz.h"

echo "=== [4/5] Building mainline U-Boot v2025.01 (G7615AV5, M6.19-OPEN, -j${JOBS}) ==="
rm -rf "$WORK_BLD"
mkdir -p "$WORK_BLD"
DTC_ARG=""
[ -n "$DTC" ] && DTC_ARG="DTC=$DTC"
make -C "$WORK_SRC" O="$WORK_BLD" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" $DTC_ARG zte_g7615av5_defconfig
make -C "$WORK_SRC" O="$WORK_BLD" ARCH=arm CROSS_COMPILE="$CROSS_COMPILE" $DTC_ARG -j"$JOBS" u-boot.bin

cp "${WORK_BLD}/u-boot.bin" "${OUT}/g7615av5-raw.bin"
MKIMAGE="${WORK_BLD}/tools/mkimage"
[ -x "$MKIMAGE" ] || MKIMAGE="$(command -v mkimage)"
"$MKIMAGE" -A arm64 -O u-boot -T standalone -C none -a 0x81000000 -e 0x81000000 \
  -n 'G7615AV5-M6.19-OPEN' -d "${OUT}/g7615av5-raw.bin" "${OUT}/g7615av5-unpadded.uimg"

SZ="$(stat -c %s "${OUT}/g7615av5-unpadded.uimg")"
echo "=== G7615AV5 M6.19-OPEN SIZE: ${SZ} B / 262144 B (HEADROOM: $((262144 - SZ)) B) ==="
if [ "$SZ" -gt 262144 ]; then
  echo "FATAL: uImage exceeds 256 KiB slot limit (${SZ} > 262144)!" >&2
  exit 1
fi

UIMG_LATEST="${OUT}/g7615av5-syzygy-m619-uimg.bin"
dd if=/dev/zero bs=262144 count=1 2>/dev/null | tr '\000' '\377' > "$UIMG_LATEST"
dd if="${OUT}/g7615av5-unpadded.uimg" of="$UIMG_LATEST" conv=notrunc 2>/dev/null
cp "$UIMG_LATEST" "${OUT}/g7615av5-syzygy-m619-uimg-${STAMP}.bin"

echo "=== [5/5] Building static ARM64 G7615AV5 one-command installer ==="
INST_LATEST="${OUT}/g7615av5-install-syzygy-uboot"
CROSS_COMPILE="$CROSS_COMPILE" "${ROOT}/installer/build-installer-g7615av5.sh" "$UIMG_LATEST" "$INST_LATEST"
cp "$INST_LATEST" "${OUT}/g7615av5-install-syzygy-uboot-${STAMP}"

(
  cd "$OUT"
  sha256sum \
    "$(basename "$UIMG_LATEST")" \
    "$(basename "$INST_LATEST")" \
    > SHA256SUMS-g7615av5
)
echo "=== BUILD COMPLETE: ${OUT} ==="
cat "${OUT}/SHA256SUMS-g7615av5"
