/*
 * Renora Linux v0.1 - 自研 PID 1 (init)
 * 替代 Windows 的 smss.exe / wininit.exe / services.exe (SCM) 这一组。
 * 职责: 挂载伪文件系统、设 hostname、打印拆解横幅、准备用户环境、
 *       回收僵尸、拉起 shell 并在退出后重拉、支持 autotest 自检后关机。
 */
#define _GNU_SOURCE
#ifndef RENORA_VERSION
#define RENORA_VERSION "0.1"
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <signal.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/mount.h>
#include <sys/wait.h>
#include <sys/reboot.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/utsname.h>
#include <sys/ioctl.h>
#include <linux/reboot.h>
#include <dirent.h>
#include <ctype.h>

static volatile sig_atomic_t got_sigchld = 0;
/* BusyBox halt/poweroff/reboot 约定: SIGUSR1=halt, SIGUSR2=poweroff, SIGTERM=reboot
 * (它们不直接调 reboot(), 而是发信号给 PID 1, 由 init 执行关机) */
static volatile sig_atomic_t shutdown_req = 0; /* 1=halt 2=poweroff 3=reboot */

static void on_sigchld(int sig) { (void)sig; got_sigchld = 1; }
static void on_sigint(int sig)  { (void)sig; /* PID1 忽略 Ctrl-C, 交给前台 shell */ }
static void on_shutdown_sig(int sig) {
    if (sig == SIGUSR1) shutdown_req = 1;
    else if (sig == SIGUSR2) shutdown_req = 2;
    else if (sig == SIGTERM) shutdown_req = 3;
}

static void do_shutdown(int req) {
    printf("\n[init] shutdown requested (%s), syncing...\n",
           req == 1 ? "halt" : req == 2 ? "poweroff" : "reboot");
    fflush(stdout);
    sync();
    if (req == 1) reboot(RB_HALT_SYSTEM);
    else if (req == 2) reboot(RB_POWER_OFF);
    else reboot(RB_AUTOBOOT);
    while (1) pause();
}

static void reap_zombies(void) {
    int status;
    while (waitpid(-1, &status, WNOHANG) > 0) { /* 回收所有已退出的子进程 */ }
    got_sigchld = 0;
}

static void do_mount(const char *src, const char *dst, const char *type,
                     unsigned long flags, const char *data) {
    mkdir(dst, 0755);
    if (mount(src, dst, type, flags, data) != 0) {
        fprintf(stderr, "[init] mount %s on %s (%s) failed: %s\n",
                src, dst, type, strerror(errno));
    } else {
        printf("[init] mounted %s on %s\n", type, dst);
    }
}

static int cmdline_has(const char *needle) {
    char buf[4096];
    int fd = open("/proc/cmdline", O_RDONLY);
    if (fd < 0) return 0;
    ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return 0;
    buf[n] = '\0';
    return strstr(buf, needle) != NULL;
}

static void ensure_dir(const char *path, mode_t mode) {
    if (mkdir(path, mode) != 0 && errno != EEXIST)
        fprintf(stderr, "[init] mkdir %s failed: %s\n", path, strerror(errno));
}

static int run_cmd(const char *cmd) {
    printf("\n$ %s\n", cmd);
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
        _exit(127);
    }
    int rc = 127;
    if (pid > 0) {
        int status;
        while (waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
        if (WIFEXITED(status)) rc = WEXITSTATUS(status);
    }
    fflush(stdout);
    return rc;
}

/* 在 /dev 下找卷标为 RENORAROOT 的 ext 文件系统分区 (读 ext 超级块卷标) */
static int is_ext_label(const char *devpath, const char *label) {
    int fd = open(devpath, O_RDONLY);
    if (fd < 0) return 0;
    unsigned char sb[1024 + 256];
    ssize_t n = pread(fd, sb, sizeof(sb), 0);
    close(fd);
    if (n < 1024 + 256) return 0;
    /* ext magic 0xEF53 在超级块偏移 56 (超级块始于 1024) */
    if (!(sb[1024 + 56] == 0x53 && sb[1024 + 57] == 0xEF)) return 0;
    char vol[17];
    memcpy(vol, sb + 1024 + 120, 16);
    vol[16] = '\0';
    return strcmp(vol, label) == 0;
}

static int looks_like_partition(const char *name) {
    /* nvme0n1p2 / mmcblk0p2 / vda2 / sda2 / xvda2 */
    size_t len = strlen(name);
    if (len < 3) return 0;
    if (!isdigit((unsigned char)name[len - 1])) return 0;
    if (strncmp(name, "nvme", 4) == 0 || strncmp(name, "mmcblk", 6) == 0)
        return strchr(name, 'p') != NULL;
    return name[0] == 'v' || name[0] == 's' || name[0] == 'x';
}

static int find_renoraroot(char *out, size_t outsz) {
    for (int attempt = 0; attempt < 12; attempt++) {
        DIR *d = opendir("/dev");
        if (d) {
            struct dirent *e;
            while ((e = readdir(d)) != NULL) {
                if (!looks_like_partition(e->d_name)) continue;
                char path[300];
                snprintf(path, sizeof(path), "/dev/%s", e->d_name);
                if (is_ext_label(path, "RENORAROOT")) {
                    snprintf(out, outsz, "%s", path);
                    closedir(d);
                    return 1;
                }
            }
            closedir(d);
        }
        usleep(500000); /* 等块设备驱动探完, 最多约 6 秒 */
    }
    return 0;
}

static int file_exists(const char *path) {
    struct stat st;
    return stat(path, &st) == 0;
}


/* 控制台中文字体: 子集 PSF (系统可见文本汉字), 任意中文待 v0.2 帧缓冲终端 */
static void load_console_font(void) {
    const char *font = "/usr/share/consolefonts/renora-cjk.psf";
    if (!file_exists(font)) return;
    const char *ttys[] = {"/dev/tty1", "/dev/tty0", "/dev/console"};
    for (int i = 0; i < 3; i++) {
        pid_t pid = fork();
        if (pid == 0) {
            int fd = open("/dev/null", O_WRONLY);
            if (fd >= 0) { dup2(fd, 1); }
            execl("/sbin/setfont", "setfont", "-C", ttys[i], font, (char *)NULL);
            _exit(127);
        }
        int status = 0;
        while (pid > 0 && waitpid(pid, &status, 0) < 0 && errno == EINTR) { }
        if (pid > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 0) {
            /* 换字体后旧屏面字形索引会被重解成乱码, 清屏再打横幅 */
            printf("\033[2J\033[H");
            printf("[init] console font loaded (renora-cjk subset)\n");
            return;
        }
    }
    fprintf(stderr, "[init] console font load failed, Chinese may show as boxes\n");
}

/* 网络: 拉起 lo/eth0 并跑 DHCP (udhcpc + default.script 写 /run/renora-net.env) */
static char net_ip[64] = "";

static void start_network(void) {
    pid_t pid = fork();
    if (pid == 0) {
        int fd = open("/dev/null", O_WRONLY);
        if (fd >= 0) { dup2(fd, 1); dup2(fd, 2); }
        execl("/bin/sh", "sh", "-c",
              "ip link set lo up 2>/dev/null; "
              "i=0; while [ ! -e /sys/class/net/eth0 ] && [ $i -lt 5 ]; do sleep 1; i=$((i+1)); done; "
              "[ -e /sys/class/net/eth0 ] || exit 1; "
              "ip link set eth0 up; "
              "exec udhcpc -i eth0 -n -q -t 5 -T 2 -s /usr/share/udhcpc/default.script",
              (char *)NULL);
        _exit(127);
    }
    if (pid < 0) return;
    /* 等租约最多约 8 秒, 拿到 IP 横幅里直接报读数; 超时不堵开机 */
    for (int i = 0; i < 40; i++) {
        FILE *f = fopen("/run/renora-net.env", "r");
        if (f) {
            char line[128];
            while (fgets(line, sizeof(line), f)) {
                if (strncmp(line, "ip=", 3) == 0) {
                    strncpy(net_ip, line + 3, sizeof(net_ip) - 1);
                    net_ip[strcspn(net_ip, "\r\n")] = '\0';
                }
            }
            fclose(f);
            if (net_ip[0]) break;
        }
        int status;
        if (waitpid(pid, &status, WNOHANG) == pid) break;
        usleep(200000);
    }
    reap_zombies();
}

/* 已安装模式: 挂 RENORAROOT 并 switch_root 过去 (改动持久) */
static void try_switch_to_installed(void) {
    if (cmdline_has("renora.live") || cmdline_has(" live")) {
        printf("[init] live mode forced by cmdline, staying in initramfs\n");
        return;
    }
    if (file_exists("/.renora-installed")) {
        printf("[init] installed mode (RENORAROOT root, persistent)\n");
        return;
    }
    char dev[300];
    if (!find_renoraroot(dev, sizeof(dev))) {
        printf("[init] no RENORAROOT found, live mode (initramfs root)\n");
        return;
    }
    printf("[init] found installed root %s, switching...\n", dev);
    ensure_dir("/newroot", 0755);
    if (mount(dev, "/newroot", "ext4", 0, NULL) != 0) {
        fprintf(stderr, "[init] mount %s failed: %s, staying live\n", dev, strerror(errno));
        return;
    }
    if (!file_exists("/newroot/init")) {
        fprintf(stderr, "[init] %s has no /init, staying live\n", dev);
        umount("/newroot");
        return;
    }
    fflush(stdout);
    execl("/bin/switch_root", "switch_root", "/newroot", "/init", (char *)NULL);
    perror("[init] exec switch_root");
    /* switch_root 失败则留在 live */
}

static void poweroff_now(void) {
    printf("[init] syncing and powering off...\n");
    fflush(stdout);
    sync();
    reboot(RB_POWER_OFF);
    /* 若 reboot 失败, 退回 halt */
    reboot(RB_HALT_SYSTEM);
    while (1) pause();
}

static void run_autotest(void) {
    printf("\n========== Renora autotest begin ==========\n");
    run_cmd("uname -a");
    run_cmd("cat /etc/os-release");
    run_cmd("ls -la /");
    run_cmd("id");
    run_cmd("cat /proc/cmdline");
    run_cmd("cat /proc/mounts");
    run_cmd("ls -la /home/gao /root");
    run_cmd("ls /sys/block");
    run_cmd("cat /proc/partitions");
    run_cmd("ls -l /bin/install /usr/bin/install /usr/bin/renora-install");
    run_cmd("command -v install");
    run_cmd("install --version");
    run_cmd("ls -l /usr/share/consolefonts/renora-cjk.psf /usr/share/udhcpc/default.script");
    run_cmd("setfont -C /dev/tty1 /usr/share/consolefonts/renora-cjk.psf; echo setfont_rc=$?");
    run_cmd("cat /run/renora-net.env; ip addr show eth0; ip route; cat /etc/resolv.conf");
    run_cmd("GW=$(sed -n 's/^router=//p' /run/renora-net.env); echo gateway=$GW; "
            "ping -c 1 -W 3 $GW && echo RENORA_NET_OK || echo RENORA_NET_FAIL");
    run_cmd("ls -l /dev/fb0 /dev/input/ 2>&1; cat /proc/bus/input/devices");
    run_cmd("renora-desktop --json; renora-desktop --help | head -2");
    run_cmd("cat /etc/renora/windows-teardown.txt");
    printf("\nRENORA_BOOT_OK\n");
    printf("========== Renora autotest end ==========\n");
    fflush(stdout);
    /* 保险: 标志串再直写串口一份 (x86 ttyS0 / arm64 ttyAMA0), 保证无头日志必能抓到 */
    const char *serials[] = {"/dev/ttyS0", "/dev/ttyAMA0"};
    for (int i = 0; i < 2; i++) {
        int sfd = open(serials[i], O_WRONLY);
        if (sfd >= 0) {
            const char *marker = "RENORA_BOOT_OK (via serial)\n";
            ssize_t wr = write(sfd, marker, strlen(marker)); (void)wr;
            close(sfd);
        }
    }
    poweroff_now();
}

static void run_autotest_install(void) {
    printf("\n========== Renora autotest-install begin ==========\n");
    int rc = run_cmd("/usr/bin/install --auto");
    if (rc == 0) {
        printf("\nRENORA_INSTALL_OK\n");
    } else {
        printf("\nRENORA_INSTALL_FAIL rc=%d\n", rc);
    }
    printf("========== Renora autotest-install end ==========\n");
    fflush(stdout);
    poweroff_now();
}

static pid_t spawn_shell(void) {
    pid_t pid = fork();
    if (pid < 0) {
        perror("[init] fork shell");
        return -1;
    }
    if (pid == 0) {
        /* 子进程: 新会话, 绑定控制台 */
        setsid();
        int fd = open("/dev/console", O_RDWR);
        if (fd >= 0) {
            ioctl(fd, TIOCSCTTY, 0); /* 控制终端: 作业控制/Ctrl-C 才正常 */
            dup2(fd, 0); dup2(fd, 1); dup2(fd, 2);
            if (fd > 2) close(fd);
        }
        setenv("PATH", "/bin:/sbin:/usr/bin:/usr/sbin", 1);
        setenv("HOME", "/root", 1);
        setenv("USER", "root", 1);
        setenv("LOGNAME", "root", 1);
        setenv("TERM", "linux", 1);
        setenv("SHELL", "/bin/sh", 1);
        setenv("PS1", "renora:\\w\\$ ", 1);
        chdir("/root");
        execl("/bin/sh", "-sh", (char *)NULL);
        perror("[init] exec /bin/sh");
        _exit(127);
    }
    return pid;
}

int main(void) {
    /* PID 1 的信号语义: 未显式处理的信号会被内核忽略, 必须自己装 handler */
    struct sigaction sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigchld;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = SA_NOCLDSTOP;
    sigaction(SIGCHLD, &sa, NULL);

    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_sigint;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGINT, &sa, NULL);

    /* 关机信号: 不设 SA_RESTART, 让 waitpid 被打断后在主循环执行关机 */
    memset(&sa, 0, sizeof(sa));
    sa.sa_handler = on_shutdown_sig;
    sigemptyset(&sa.sa_mask);
    sa.sa_flags = 0;
    sigaction(SIGUSR1, &sa, NULL);
    sigaction(SIGUSR2, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);

    printf("\n[init] Renora init (PID 1) starting...\n");

    /* 挂载伪文件系统: 替代 Windows 的对象管理器命名空间/注册表运行时视图 */
    do_mount("proc", "/proc", "proc", 0, NULL);
    do_mount("sysfs", "/sys", "sysfs", 0, NULL);
    do_mount("devtmpfs", "/dev", "devtmpfs", 0, NULL);
    ensure_dir("/dev/pts", 0755);
    do_mount("devpts", "/dev/pts", "devpts", 0, NULL);
    do_mount("tmpfs", "/tmp", "tmpfs", 0, "mode=1777");
    ensure_dir("/run", 0755);
    do_mount("tmpfs", "/run", "tmpfs", 0, NULL);

    /* hostname: 替代 Windows 计算机名 */
    if (sethostname("renora", 6) != 0)
        fprintf(stderr, "[init] sethostname failed: %s\n", strerror(errno));

    /* 已安装模式: 有 RENORAROOT 且非 live 时 switch_root 过去 */
    try_switch_to_installed();

    /* 到这里是最终根 (Live 或已装): 上中文字体, 拉网 (装机自检不需要网) */
    load_console_font();
    if (!cmdline_has("autotest-install"))
        start_network();

    /* 用户环境: root 家目录 + 普通用户 gao (条目在 /etc/passwd, 这里保底建目录) */
    ensure_dir("/root", 0700);
    ensure_dir("/home", 0755);
    ensure_dir("/home/gao", 0755);
    chown("/home/gao", 1000, 1000);

    struct utsname un;
    uname(&un);

    printf("\n");
    printf("============================================================\n");
    printf("  Renora · 混沌 v" RENORA_VERSION "\n");
    printf("  自研操作系统, 桌面/浏览器/终端全自研。\n");
    printf("============================================================\n");
    printf("  Kernel : %s %s (%s)\n", un.sysname, un.release, un.machine);
    printf("  Host   : renora\n");
    printf("  Init   : 自研 PID 1 (init.c), 非 busybox init\n");
    printf("------------------------------------------------------------\n");
    if (file_exists("/.renora-installed"))
        printf("  模式: 已安装 (硬盘根分区, 改动持久保存)\n");
    else
        printf("  模式: Live (内存根, 重启不保留改动)  安装到硬盘: install (或 renora-install)\n");
    if (net_ip[0])
        printf("  网络: eth0 DHCP %s\n", net_ip);
    else
        printf("  网络: 未获取地址 (无网卡或 DHCP 超时)\n");
    printf("  关机: poweroff    重启: reboot\n");
    printf("============================================================\n\n");
    fflush(stdout);

    if (cmdline_has("autotest-install")) {
        run_autotest_install();
    }
    if (cmdline_has("autotest")) {
        run_autotest();
    }

    /* 图形桌面: 有 fb0 且非 autotest/console 时先进桌面, 退出后落 shell */
    if (!cmdline_has("autotest") && !cmdline_has("renora.console") &&
        file_exists("/dev/fb0") && file_exists("/usr/bin/renora-desktop")) {
        printf("[init] starting Renora Desktop (电源菜单可退出到控制台)...\n");
        fflush(stdout);
        pid_t desk = fork();
        if (desk == 0) {
            int fd = open("/dev/tty1", O_RDWR);
            if (fd >= 0) { dup2(fd, 0); dup2(fd, 1); dup2(fd, 2); }
            execl("/usr/bin/renora-desktop", "renora-desktop", NULL);
            _exit(127);
        }
        if (desk > 0) {
            int status;
            while (waitpid(desk, &status, 0) < 0 && errno == EINTR) {
                if (shutdown_req) do_shutdown(shutdown_req);
                reap_zombies();
            }
            printf("\n[init] desktop exited, dropping to shell. 再进桌面: renora-desktop\n");
            fflush(stdout);
        }
    }

    /* 主循环: 拉起 shell, 退出后重拉; 期间持续回收僵尸 */
    for (;;) {
        pid_t shell = spawn_shell();
        if (shell < 0) { sleep(1); continue; }
        int status;
        pid_t w;
        while ((w = waitpid(shell, &status, 0)) < 0 && errno == EINTR) {
            if (shutdown_req) do_shutdown(shutdown_req);
            reap_zombies();
        }
        if (shutdown_req) do_shutdown(shutdown_req);
        reap_zombies();
        printf("\n[init] shell exited (status=%d), respawning in 1s... "
               "(poweroff to shut down)\n", status);
        fflush(stdout);
        sleep(1);
    }
    return 0;
}
