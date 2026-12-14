#!/bin/bash
set -e
BASE="$(cd "$(dirname "$0")" && pwd)"
R="$BASE/rootfs"
BB="${BB:-$BASE/src/busybox-1.36.1/busybox}"
INIT="${INIT_BIN:-$BASE/build/init}"
rm -rf "$R"
mkdir -p "$R"/{bin,sbin,etc/renora,proc,sys,dev/pts,root,home/gao,tmp,run,usr/bin,usr/sbin,usr/share/udhcpc,usr/share/consolefonts,var/log,mnt,lib}
chmod 1777 "$R/tmp"; chmod 700 "$R/root"

# BusyBox + applet symlinks (skip 'init' applet: our own init is PID 1)
cp "$BB" "$R/bin/busybox"; chmod 755 "$R/bin/busybox"
APPLETS=$("$BB" --list 2>/dev/null || qemu-aarch64-static "$BB" --list)
for a in $APPLETS; do
  [ "$a" = "init" ] && continue
  # 'install' 让给咱的安装器 (/usr/bin/install, overlay 提供): BusyBox 的文件拷贝
  # applet 若占 /bin/install 会遮蔽安装器 (PD 实机 v0.1 教训)
  [ "$a" = "install" ] && continue
  case "$a" in
    halt|poweroff|reboot|insmod|rmmod|lsmod|modprobe|depmod|mdev|syslogd|klogd|ifconfig|route|udhcpc|getty|login|su|mount|umount|swapon|swapoff|fdisk|mkswap|losetup|ip|ipaddr|iplink|iproute|iprule|iptunnel|killall5|pidof|start-stop-daemon|setfont|loadkmap|fbset|hwclock|watchdog|blkid|findfs|fsck|mkfs*) ln -sf ../bin/busybox "$R/sbin/$a" ;;
    *) ln -sf busybox "$R/bin/$a" ;;
  esac
done
ln -sf busybox "$R/bin/sh"
# ensure key applets in /bin too for PATH convenience
for a in mount umount ps top; do ln -sf busybox "$R/bin/$a" 2>/dev/null || true; done

# our init as /init
cp "$INIT" "$R/init"; chmod 755 "$R/init"

# device nodes injected by pack_initramfs.py (no CAP_MKNOD in container)

RENORA_VER="${RENORA_VER:-0.2.5}"
cat > "$R/etc/os-release" <<EOF
NAME="Renora Linux"
PRETTY_NAME="Renora · 混沌 v$RENORA_VER"
ID=renora
VERSION="$RENORA_VER"
VERSION_ID="$RENORA_VER"
HOME_URL="https://example.invalid/renora"
EOF
cat > "$R/etc/passwd" <<'EOF'
root:x:0:0:root:/root:/bin/sh
gao:x:1000:1000:gao:/home/gao:/bin/sh
nobody:x:65534:65534:nobody:/nonexistent:/bin/sh
EOF
cat > "$R/etc/group" <<'EOF'
root:x:0:
gao:x:1000:
tty:x:5:
nobody:x:65534:
EOF
cat > "$R/etc/shadow" <<'EOF'
root::19000:0:99999:7:::
gao::19000:0:99999:7:::
EOF
chmod 600 "$R/etc/shadow"
echo "renora" > "$R/etc/hostname"
cat > "$R/etc/hosts" <<'EOF'
127.0.0.1 localhost renora
::1 localhost
EOF
cat > "$R/etc/fstab" <<'EOF'
proc /proc proc defaults 0 0
sysfs /sys sysfs defaults 0 0
devtmpfs /dev devtmpfs defaults 0 0
tmpfs /tmp tmpfs mode=1777 0 0
EOF
cat > "$R/etc/motd" <<EOF
欢迎来到 Renora · 混沌 v$RENORA_VER
自研操作系统, 桌面/浏览器/终端全自研。
浏览器: 点 Dock 浏览器或按 F3
关机: poweroff    重启: reboot    切换用户: su gao
EOF
cat > "$R/etc/profile" <<'EOF'
export PATH=/bin:/sbin:/usr/bin:/usr/sbin
export HOME=${HOME:-/root}
export TERM=linux
export PS1='renora:\w\$ '
alias ll='ls -la'
alias la='ls -A'
cat /etc/motd
if [ -f /.renora-installed ]; then
  echo "模式: 已安装 (硬盘根分区, 改动持久保存)"
else
  echo "模式: Live (内存根, 重启不保留改动)  装到硬盘: install (或 renora-install)"
fi
EOF
# ash 登录已自动读 /etc/profile, .profile 再 source 会让 motd 打两遍
echo '# Renora: 个人配置写这里' > "$R/root/.profile"
echo '# Renora: 个人配置写这里' > "$R/home/gao/.profile"
cat > "$R/home/gao/welcome.txt" <<'EOF'
你好 gao, 这是你的家目录。
这个系统把 Windows 拆了: GRUB 替 bootmgfw, Linux 内核替 ntoskrnl,
自研 init 替 smss/services, /etc 文本配置替注册表。
EOF
cat > "$R/etc/resolv.conf" <<'EOF'
# DHCP (udhcpc) 会自动写入 nameserver; 手动配置时改这里
EOF

# udhcpc 默认脚本: BusyBox 编译时写死的路径, 缺它 DHCP 拿了租约也不配 IP
cat > "$R/usr/share/udhcpc/default.script" <<'EOF'
#!/bin/sh
case "$1" in
  deconfig)
    ip addr flush dev "$interface" 2>/dev/null
    ip link set "$interface" up
    ;;
  renew|bound)
    if [ -n "$broadcast" ]; then
      ifconfig "$interface" "$ip" netmask "$subnet" broadcast "$broadcast"
    else
      ifconfig "$interface" "$ip" netmask "$subnet"
    fi
    if [ -n "$router" ]; then
      route del default 2>/dev/null
      route add default gw "$router" dev "$interface"
    fi
    : > /etc/resolv.conf
    for ns in $dns; do echo "nameserver $ns" >> /etc/resolv.conf; done
    mkdir -p /run
    {
      echo "interface=$interface"
      echo "ip=$ip"
      echo "router=$router"
      echo "dns=$dns"
    } > /run/renora-net.env
    ;;
esac
exit 0
EOF
chmod 755 "$R/usr/share/udhcpc/default.script"

# 控制台中文子集字体 (src/make-cjk-font.py 生成)
if [ -f "$BASE/src/renora-cjk.psf" ]; then
  cp "$BASE/src/renora-cjk.psf" "$R/usr/share/consolefonts/renora-cjk.psf"
  cp "$BASE/src/renora-cjk-full.psf" "$R/usr/share/consolefonts/renora-cjk-full.psf" 2>/dev/null || true
fi

# teardown table: both ascii name (for autotest/scripts) and Chinese name (per spec)
cat > "$R/etc/renora/windows-teardown.txt" <<'EOF'
Renora Linux v0.1 - Windows 拆解对照表
把 Windows 逐件拆开, 每件换上我们自己构建的替代件。

Windows 件                      -> 本系统替代件 (v0.1 状态)
----------------------------------------------------------------------
bootmgfw.efi / winload.efi      -> GRUB2 (BIOS + UEFI 双启动, 已做)
ntoskrnl.exe + HAL              -> Linux 内核 6.12.20 (自编译 bzImage, 已做)
Win32k (内核窗口/GDI)           -> 无对应物: 内核不做窗口, 图形在用户态 (v0.2)
smss.exe (会话管理器)           -> 自研 init 的挂载/会话准备段 (已做)
wininit.exe / winlogon.exe      -> 自研 init 拉起 shell (已做, 无图形登录)
services.exe (SCM 服务控制)     -> 自研 init 的进程拉起与僵尸回收 (已做, v0.1 无服务框架)
lsass.exe (安全/登录)           -> /etc/passwd + Unix uid/gid (已做, 无口令登录流程)
注册表 Registry (hives)         -> /etc 下的纯文本配置 (已做)
NTFS                            -> initramfs (cpio+gzip) 作根, 内核含 ext4 驱动 (已做)
驱动模型 WDM/WDF (.sys)         -> Linux 内核内建驱动 virtio/ext4/串口 (已做)
csrss.exe (Win32 子系统服务)    -> 无子系统服务进程: 系统调用直达内核 (设计差异)
Win32 API / .exe (PE 格式)      -> POSIX 系统调用 / ELF 格式 (BusyBox, 已做)
UAC (用户账户控制)              -> Unix 权限模型: root(0) 与 gao(1000) (已做)
Explorer.exe (壳/任务栏/桌面)   -> v0.2 图形层路线 (未做, v0.1 是控制台)
DWM (dwm.exe 桌面合成)          -> v0.2 图形层路线 (未做, v0.1 是控制台)
任务管理器 / 控制面板           -> ps / top / /proc / /etc 文本配置 (命令行已做)
Windows Update                  -> 未做 (v0.1 无包管理器, 后续路线)
----------------------------------------------------------------------
说明: v0.1 是控制台系统, 能启动到 shell, 图形桌面留待 v0.2。
EOF
cp "$R/etc/renora/windows-teardown.txt" "$R/etc/renora/拆解对照.txt"

chown -R 1000:1000 "$R/home/gao" 2>/dev/null || echo "note: chown gao skipped (packer assigns uid 1000)"
chown 0:0 "$R/root" "$R/init" "$R/bin/busybox" 2>/dev/null || true

# pack initramfs (python newc writer, injects device nodes)
mkdir -p "$BASE/build"
if [ -n "${OVERLAY:-}" ]; then cp -a --no-preserve=ownership "$OVERLAY"/. "$R"/; echo "overlay applied: $OVERLAY"; fi
OUT="${OUT_CPIO:-$BASE/build/initramfs.cpio.gz}"
python3 "$BASE/pack_initramfs.py" "$R" "${OUT%.gz}"
gzip -9 -f "${OUT%.gz}"
ls -lh "$OUT"
echo "rootfs done: $(find "$R" | wc -l) entries"
