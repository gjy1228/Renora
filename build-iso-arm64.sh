#!/bin/bash
# 组装 Renora arm64 ISO: 标准 UEFI El Torito, ESP 内含全部启动文件
# (BOOTAA64.EFI + kernel + initrd + grub.cfg), PD/QEMU 只靠 ESP 即可启动
set -e
BASE="$(cd "$(dirname "$0")" && pwd)"
cd "$BASE"
KIMG="${1:-$BASE/src/linux-6.12.20-arm64/arch/arm64/boot/Image}"
[ -f "$KIMG" ] || { echo "kernel Image not found: $KIMG"; exit 1; }
mkdir -p iso-arm64/boot/grub iso-arm64/EFI/BOOT tmp
cp "$KIMG" iso-arm64/boot/vmlinuz
cp build/initramfs-arm64.cpio.gz iso-arm64/boot/initramfs.cpio.gz
EFI_IMG=tmp/efi-arm64.img
rm -f "$EFI_IMG"
dd if=/dev/zero of="$EFI_IMG" bs=1M count=40 2>/dev/null
mkfs.fat -F 16 -n RENORA "$EFI_IMG" >/dev/null
mmd -i "$EFI_IMG" ::/EFI ::/EFI/BOOT ::/boot ::/boot/grub
mcopy -i "$EFI_IMG" iso-arm64/EFI/BOOT/BOOTAA64.EFI ::/EFI/BOOT/BOOTAA64.EFI
mcopy -i "$EFI_IMG" iso-arm64/boot/vmlinuz ::/boot/vmlinuz
mcopy -i "$EFI_IMG" iso-arm64/boot/initramfs.cpio.gz ::/boot/initramfs.cpio.gz
mcopy -i "$EFI_IMG" iso-arm64/boot/grub/grub.cfg ::/boot/grub/grub.cfg
OUT="${2:-Renora_v0.2.5_arm64.iso}"
xorriso -as mkisofs -V RENORA -J -R -o "$OUT" \
  -e efi-arm64.img -no-emul-boot \
  -isohybrid-gpt-basdat \
  -append_partition 2 0xef "$EFI_IMG" \
  iso-arm64/ tmp/efi-arm64.img 2>&1 | tail -3
ls -lh "$OUT"; sha256sum "$OUT"
