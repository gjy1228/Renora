#!/bin/bash
# arm64 两遍打包: pass1 initramfs -> 把内核/EFI/pass1 initramfs 塞进
# /usr/share/renora/ -> pass2 initramfs (安装器自带载荷, 不依赖启动介质)
set -e
BASE="$(cd "$(dirname "$0")" && pwd)"
cd "$BASE"
export TMPDIR="$BASE/tmp"; mkdir -p tmp
KIMG="$BASE/src/linux-6.12.20-arm64/arch/arm64/boot/Image"
BB="$BASE/src/busybox-1.36.1-arm64/busybox"
[ -f "$KIMG" ] || { echo "arm64 kernel Image missing"; exit 1; }

cp src/install.sh build/overlay-arm64/usr/bin/install
chmod 755 build/overlay-arm64/usr/bin/install
ln -sf install build/overlay-arm64/usr/bin/renora-install

export RENORA_VER="0.2.5"

echo "== 重编 renorapart (arm64 静态, put_guid 显式解析版) =="
aarch64-linux-gnu-gcc -static -O2 -Wall -o build/renorapart-arm64 src/renorapart.c
cp build/renorapart-arm64 build/overlay-arm64/usr/sbin/renorapart
chmod 755 build/overlay-arm64/usr/sbin/renorapart
ls -lh build/renorapart-arm64

echo "== 重编 init (arm64 静态) =="
aarch64-linux-gnu-gcc -static -O2 -Wall -DRENORA_VERSION='"0.2.5"' -o build/init-arm64 src/init.c
ls -lh build/init-arm64

echo "== 重编 desktop (arm64 静态) =="
aarch64-linux-gnu-gcc -static -O2 -Wall -DRENORA_VERSION='"0.2.5"' -o build/renora-desktop-arm64 src/desktop.c -lm
cp build/renora-desktop-arm64 build/overlay-arm64/usr/bin/renora-desktop
chmod 755 build/overlay-arm64/usr/bin/renora-desktop
ls -lh build/renora-desktop-arm64

echo "== pass1 initramfs =="
BB="$BB" INIT_BIN="$BASE/build/init-arm64" OVERLAY="$BASE/build/overlay-arm64" \
  OUT_CPIO="$BASE/build/initramfs-arm64-pass1.cpio.gz" ./make-rootfs.sh 2>&1 | tail -2

echo "== 组装 share 载荷 =="
OV2="$BASE/build/overlay-arm64-pass2"
rm -rf "$OV2"; mkdir -p "$OV2/usr/share/renora"
cp -a --no-preserve=ownership build/overlay-arm64/. "$OV2"/
cp "$KIMG" "$OV2/usr/share/renora/vmlinuz"
cp build/initramfs-arm64-pass1.cpio.gz "$OV2/usr/share/renora/initramfs.cpio.gz"
cp iso-arm64/EFI/BOOT/BOOTAA64.EFI "$OV2/usr/share/renora/BOOTAA64.EFI"
cp src/grub-installed.cfg "$OV2/usr/share/renora/grub.cfg"
ls -lh "$OV2/usr/share/renora/"

echo "== pass2 initramfs (最终) =="
BB="$BB" INIT_BIN="$BASE/build/init-arm64" OVERLAY="$OV2" \
  OUT_CPIO="$BASE/build/initramfs-arm64.cpio.gz" ./make-rootfs.sh 2>&1 | tail -2

echo "== ISO =="
./build-iso-arm64.sh 2>&1 | tail -3
gzip -dc build/initramfs-arm64.cpio.gz | cpio -t 2>/dev/null | grep "usr/share/renora/"
