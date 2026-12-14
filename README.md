# Renora · 混沌

自研操作系统。双线并行：一条能装机上网的桌面系统，一条从零写的纯自研内核。

![Renora 桌面](docs/screenshots/renora-v025-pd.png)

## 两条线

### Renora 桌面系统（Linux 内核线）v0.2.5

自研桌面与系统骨架，基于 Linux 内核（只改配置，未写内核代码）。

- **自研帧缓冲桌面** `renora-desktop`（`src/desktop.c`，单文件 C）：顶栏、Dock、窗口拖拽/焦点、开机菜单、开始菜单、设置（壁纸主题/秒针/Dock 标签/开机秒数，落盘保存）
- **自建浏览器**：不借浏览器内核，自己解析 HTML 渲染正文与链接，地址栏/后退/前进/主页/刷新/历史，关键词自动搜索，链接点行跳转。文本浏览器，无图片/JS/CSS 布局
- **终端**：pty 跑真 shell，CJK 双宽格，UTF-8 解码
- **自研 init**（`src/init.c`，1 号进程）：挂载、中文控制台字体、DHCP 自动联网、横幅、拉起桌面
- **安装器**（`src/install.sh`）：交互装到 NVMe 硬盘，装后断 ISO 硬盘启动，设置持久保存
- **中文子集字体生成器**（`src/make-cjk-font.py`）：从源码收集可见汉字生成 PSF2 字体，控制台版 512 字形、桌面版 700+ 字形
- 界面按屏幕尺寸适配：窗口钳制、浏览器相对尺寸与折行、Dock 缩放，1024×768 到 2560×1440 实测
- agent CLI：`renora-desktop --help/--json/--version/--shot`，安装器 `--json`

借的现成件：Linux 内核 6.12.20、BusyBox、GRUB、Noto Sans CJK 字形（自做子集裁剪）。对外口径就是这一句，不吹纯自研。

### Renora Kernel（纯自研内核线）v0.2

UEFI 直启，**无 Linux / BusyBox / GRUB**。固件只提供 GOP 帧缓冲与输入协议（相当于 BIOS 层），其余全自研（`kernel/kernel.c`，单文件 C）。

![纯自研内核](docs/screenshots/renora-kernel-v02.png)

- 开机菜单、桌面、顶栏时钟、Dock、设置、开始菜单，中文渲染（自研 PSF2 解析）
- 屏幕适配：物理分辨率自动选最高直写模式，逻辑画布双线性缩放，75%–250% UI 缩放
- **BootInfo 交接结构**：帧缓冲/分辨率/内存图/ACPI RSDP/定时器频率开机一次收集
- **自有堆**：16MB arena 自由链表 `kmalloc/kfree`
- **ramfs**：文件表与读写，设置存 `/settings.txt`
- **任务调度**：desktop/clock/idle 三任务协作步进（真栈切换在 Apple Silicon 影子栈校验下 abort，改无栈协程）
- **PCI 扫描**：ACPI MCFG ECAM 找 xHCI 控制器，为 ExitBootServices 全接管铺路
- USB HID 鼠标驱动（EFI_USB_IO 直读 boot 报告）、键盘兜底光标（方向键+回车）

下一层：xHCI 键盘驱动 → ExitBootServices 甩开固件 → 分页/系统调用/硬盘 VFS/网络。

## 版本演进

![各版本截图](docs/screenshots/renora-versions-sheet.png)

v0.1.3 控制台 → v0.1.4 网络+中文 → v0.2.0 图形桌面 → v0.2.1 开机菜单+设置 → v0.2.2 自建浏览器 → v0.2.5 界面适配。纯自研内核 v0.1 开机进桌面 → v0.2 内核层（BootInfo/堆/ramfs/调度/PCI）。

全部版本在 Parallels Desktop（Apple Silicon）真机验收，QEMU 只作开发冒烟。

## 构建

桌面系统线（arm64）：

```sh
./build-arm64.sh      # 编 init/desktop/renorapart，打 initramfs
./build-iso-arm64.sh  # 出 arm64 UEFI ISO
```

依赖：aarch64-linux-gnu-gcc、qemu-user-static（列 BusyBox applet）、xorriso、mtools、dosfstools。Linux 内核源码与 BusyBox 源码不随仓分发，按 `src/kernel-arm64-v014.config` 与 `src/busybox-arm64.config` 自行构建。

纯自研内核线：

```sh
zig cc -target aarch64-uefi -nostdlib -O2 -fno-lto -o BOOTAA64.EFI kernel/kernel.c
# BOOTAA64.EFI 放进 FAT ESP 的 EFI/BOOT/，xorriso 打 ISO
```

## 许可

MIT。Linux 内核、BusyBox、GRUB、Noto Sans CJK 各按其原许可。
