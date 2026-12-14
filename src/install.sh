#!/bin/sh
# Renora Linux v0.2.5 安装器 (Live 系统内运行: install, 别名 renora-install)
# 把系统装到整块硬盘: GPT (256MiB ESP/RENORA + ext4/RENORAROOT), 装 GRUB arm64-efi 可移动引导。
# 防误擦: 交互模式须输入磁盘名 + ERASE 确认; --auto 仅用于 QEMU 自检且只动空盘。
set -u
AUTO=0
TARGET=""
for a in "$@"; do
  case "$a" in
    --auto) AUTO=1 ;;
    --version) echo "Renora installer v0.2.5 (/usr/bin/install)"; exit 0 ;;
    --json)
      ip=""; [ -f /run/renora-net.env ] && ip=$(sed -n 's/^ip=//p' /run/renora-net.env)
      if [ -f /.renora-installed ]; then mode=installed; else mode=live; fi
      echo "{\"name\":\"Renora\",\"version\":\"0.2.5\",\"mode\":\"$mode\",\"ip\":\"$ip\"}"
      exit 0 ;;
    --help|-h)
      echo "Renora installer v0.2.5"
      echo "用法: install [--auto] [--json] [/dev/磁盘]"
      echo "  无参数: 自动选盘并交互确认 (须输入磁盘名 + ERASE)"
      echo "  --auto: QEMU 自检用, 只动空盘"
      exit 0 ;;
    /dev/*) TARGET="$a" ;;
  esac
done

say() { echo "[install] $*"; }
die() { echo "[install] ERROR: $*" >&2; exit 1; }

part_suffix() {
  case "$1" in
    *[0-9]) echo "p" ;;
    *) echo "" ;;
  esac
}

disk_size_mb() {
  b=$(blockdev --getsize64 "$1" 2>/dev/null || echo 0)
  echo $((b / 1048576))
}

has_renoraroot() {
  # 任一分区卷标为 RENORAROOT 则认为盘上已有本系统
  blkid "$1"* 2>/dev/null | grep -q 'LABEL="RENORAROOT"'
}

pick_disk() {
  for d in /dev/nvme0n1 /dev/vda /dev/sda /dev/nvme1n1 /dev/vdb /dev/sdb; do
    [ -b "$d" ] || continue
    # 跳过只读盘与 ISO 启动介质 (防把安装盘当目标盘)
    ro=$(blockdev --getro "$d" 2>/dev/null || echo 0)
    [ "$ro" = "1" ] && continue
    if blkid "$d" 2>/dev/null | grep -q 'TYPE="iso9660"'; then continue; fi
    # 跳过已挂载为根的盘 (防误擦运行中系统盘)
    if grep -q "^$d" /proc/mounts; then continue; fi
    echo "$d"; return 0
  done
  return 1
}

if [ -z "$TARGET" ]; then
  TARGET=$(pick_disk) || die "找不到可安装的目标磁盘 (nvme/vd/sd)"
fi
[ -b "$TARGET" ] || die "$TARGET 不是块设备"

say "目标磁盘: $TARGET ($(disk_size_mb "$TARGET") MiB)"
say "磁盘现状:"
fdisk -l "$TARGET" 2>/dev/null || blkid "$TARGET"* 2>/dev/null || true
say "将要擦除 $TARGET 的全部数据, 写入:"
say "  p1: 256 MiB ESP (FAT32, 卷标 RENORA)"
say "  p2: 其余空间 ext4 (卷标 RENORAROOT)"

if [ "$AUTO" = "1" ]; then
  if has_renoraroot "$TARGET"; then
    say "auto 模式: $TARGET 已有 RENORAROOT, 视为已安装, 跳过"
    exit 0
  fi
  # auto 只动看起来是空的盘: 无分区签名或无文件系统签名
  if blkid "$TARGET" 2>/dev/null | grep -q 'TYPE='; then
    # 有分区表签名但无 RENORAROOT: 自检盘是全新空盘, 这里仍要求分区为空才继续
    nparts=$(ls "$TARGET"* 2>/dev/null | wc -l)
    if [ "$nparts" -gt 1 ]; then
      die "auto 模式拒绝擦除已有分区的盘 $TARGET (防误擦)"
    fi
  fi
  say "auto 模式确认 (QEMU 自检)"
else
  echo "确认擦除请输入磁盘名 $TARGET 后回车, 再输入 ERASE:"
  printf "disk> "; read -r ans1
  [ "$ans1" = "$TARGET" ] || die "已取消 (磁盘名不匹配)"
  printf "type ERASE> "; read -r ans2
  [ "$ans2" = "ERASE" ] || die "已取消 (未输入 ERASE)"
fi

SUF=$(part_suffix "$TARGET")
P1="${TARGET}${SUF}1"
P2="${TARGET}${SUF}2"

say "写入 GPT 分区表..."
/usr/sbin/renorapart "$TARGET" || die "renorapart 失败"
# 等分区节点出现
i=0
while [ $i -lt 20 ]; do
  [ -b "$P1" ] && [ -b "$P2" ] && break
  sleep 1; i=$((i+1))
done
[ -b "$P1" ] && [ -b "$P2" ] || die "分区节点未出现: $P1 $P2"

say "格式化 ESP (FAT32, RENORA)..."
if [ -x /usr/sbin/mkfs.fat ]; then
  /usr/sbin/mkfs.fat -F 32 -n RENORA "$P1" || die "mkfs.fat 失败"
else
  mkfs.vfat -n RENORA "$P1" || die "mkfs.vfat 失败"
fi

say "格式化根分区 (ext4, RENORAROOT)..."
if [ -x /usr/sbin/mke2fs ]; then
  /usr/sbin/mke2fs -t ext4 -L RENORAROOT -F "$P2" || die "mke2fs 失败"
else
  # BusyBox mke2fs applet: 无 -t, 建 ext2 (内核 ext4 驱动可挂, CONFIG_EXT4_USE_FOR_EXT2)
  busybox mke2fs -L RENORAROOT -F "$P2" || die "mke2fs 失败"
fi

say "挂载目标并展开根文件系统..."
mkdir -p /mnt/target /mnt/esp /mnt/iso
mount -t ext4 "$P2" /mnt/target || die "挂载根分区失败"
mkdir -p /mnt/target/proc /mnt/target/sys /mnt/target/dev/pts /mnt/target/tmp /mnt/target/run /mnt/target/mnt
chmod 1777 /mnt/target/tmp
( cd / && tar cf - bin sbin etc root home usr lib init 2>/dev/null ) | ( cd /mnt/target && tar xf - ) \
  || die "展开根文件系统失败"
mkdir -p /mnt/target/dev/pts /mnt/target/proc /mnt/target/sys /mnt/target/tmp /mnt/target/run
chmod 1777 /mnt/target/tmp
mknod -m 600 /mnt/target/dev/console c 5 1 2>/dev/null || true
mknod -m 666 /mnt/target/dev/null c 1 3 2>/dev/null || true
touch /mnt/target/.renora-installed
cat > /mnt/target/etc/fstab <<'EOF'
LABEL=RENORAROOT / ext4 defaults 0 1
LABEL=RENORA /boot/efi vfat defaults 0 2
proc /proc proc defaults 0 0
sysfs /sys sysfs defaults 0 0
devtmpfs /dev devtmpfs defaults 0 0
tmpfs /tmp tmpfs mode=1777 0 0
EOF
mkdir -p /mnt/target/boot/efi
sync

say "取内核/引导文件 (优先 initramfs 内置载荷, 不依赖启动介质总线)..."
SHARE=/usr/share/renora
SRC_EFI=""; SRC_KERN=""; SRC_INITRD=""; SRC_CFG=""
if [ -f "$SHARE/BOOTAA64.EFI" ] && [ -f "$SHARE/vmlinuz" ] && [ -f "$SHARE/initramfs.cpio.gz" ]; then
  SRC_EFI="$SHARE/BOOTAA64.EFI"; SRC_KERN="$SHARE/vmlinuz"; SRC_INITRD="$SHARE/initramfs.cpio.gz"
  [ -f "$SHARE/grub.cfg" ] && SRC_CFG="$SHARE/grub.cfg"
  say "使用内置载荷 $SHARE"
else
  say "内置载荷缺失, 回退从启动 ISO 介质取..."
  ISO_DEV=""
  for d in /dev/sr0 /dev/sr1 /dev/cdrom; do
    [ -b "$d" ] && ISO_DEV="$d" && break
  done
  if [ -z "$ISO_DEV" ]; then
    ISO_DEV=$(blkid 2>/dev/null | grep 'TYPE="iso9660"' | head -1 | cut -d: -f1)
  fi
  [ -n "$ISO_DEV" ] || die "找不到启动 ISO 介质 (sr0/iso9660), 且无内置载荷"
  mount -t iso9660 -o ro "$ISO_DEV" /mnt/iso || die "挂载 ISO 失败"
  [ -f /mnt/iso/boot/vmlinuz ] || die "ISO 里没有 boot/vmlinuz"
  SRC_EFI=/mnt/iso/EFI/BOOT/BOOTAA64.EFI; SRC_KERN=/mnt/iso/boot/vmlinuz; SRC_INITRD=/mnt/iso/boot/initramfs.cpio.gz
fi

say "写入 ESP 引导..."
mount -t vfat "$P1" /mnt/esp || die "挂载 ESP 失败"
mkdir -p /mnt/esp/EFI/BOOT /mnt/esp/boot/grub
cp "$SRC_EFI" /mnt/esp/EFI/BOOT/BOOTAA64.EFI
cp "$SRC_KERN" /mnt/esp/boot/vmlinuz
cp "$SRC_INITRD" /mnt/esp/boot/initramfs.cpio.gz
if [ -n "$SRC_CFG" ]; then
  cp "$SRC_CFG" /mnt/esp/boot/grub/grub.cfg
else
  cat > /mnt/esp/boot/grub/grub.cfg <<'EOF'
set timeout=10
set default=0
insmod part_gpt
insmod fat
insmod ext2
insmod search
insmod search_label
insmod all_video
insmod gfxterm
terminal_output gfxterm
search --label RENORA --set=root

menuentry "Renora Linux v0.2.5 (installed)" {
    linux /boot/vmlinuz root=LABEL=RENORAROOT console=ttyAMA0,115200 console=ttyS0,115200 console=tty0 loglevel=7
    initrd /boot/initramfs.cpio.gz
}

menuentry "Renora Linux v0.2.5 - autotest (installed)" {
    linux /boot/vmlinuz root=LABEL=RENORAROOT console=tty0 console=ttyS0,115200 console=ttyAMA0,115200 loglevel=7 autotest
    initrd /boot/initramfs.cpio.gz
}
EOF
fi
sync
umount /mnt/esp
umount /mnt/iso 2>/dev/null
umount /mnt/target
sync
say "安装完成。弹出 ISO 后重启, 将从硬盘启动 Renora Linux。"
say "重启命令: reboot"
exit 0
