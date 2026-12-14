/*
 * chaipart - ChaiChuang 安装器用的 GPT 分区工具 (自研, 静态)
 * 用法: chaipart /dev/vda
 * 写 GPT: p1 ESP 256MiB (类型 ESP, 名 CHAIESP), p2 其余 (Linux fs, 名 CHAIROOT)
 * 写完发 BLKRRPART 让内核重读分区表。
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <linux/fs.h>
#include <linux/blkpg.h>

static uint32_t crc_table[256];
static void crc_init(void) {
    for (uint32_t i = 0; i < 256; i++) {
        uint32_t c = i;
        for (int k = 0; k < 8; k++) c = (c & 1) ? (0xEDB88320u ^ (c >> 1)) : (c >> 1);
        crc_table[i] = c;
    }
}
static uint32_t crc32_of(const unsigned char *buf, size_t len) {
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < len; i++) c = crc_table[(c ^ buf[i]) & 0xFF] ^ (c >> 8);
    return c ^ 0xFFFFFFFFu;
}

static void put32(unsigned char *p, uint32_t v) { memcpy(p, &v, 4); }
static void put64(unsigned char *p, uint64_t v) { memcpy(p, &v, 8); }

/* GUID 写入 (GPT 混合端序: 前三段小端)
 * v0.1.2: 改显式逐位十六进制解析, 不再依赖 sscanf 宽度解析,
 * 并校验恰为 32 个十六进制位, 解析失败写全零而非未初始化值。 */
static int hexval(char ch) {
    if (ch >= '0' && ch <= '9') return ch - '0';
    if (ch >= 'a' && ch <= 'f') return ch - 'a' + 10;
    if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
    return -1;
}
static void put_guid(unsigned char *p, const char *guid) {
    unsigned char raw[16];
    int nib = 0;
    memset(raw, 0, sizeof(raw));
    for (const char *s = guid; *s; s++) {
        if (*s == '-') continue;
        int v = hexval(*s);
        if (v < 0 || nib >= 32) { memset(p, 0, 16); return; }
        if (nib % 2 == 0) raw[nib / 2] = (unsigned char)(v << 4);
        else raw[nib / 2] |= (unsigned char)v;
        nib++;
    }
    if (nib != 32) { memset(p, 0, 16); return; }
    p[0] = raw[3]; p[1] = raw[2]; p[2] = raw[1]; p[3] = raw[0];
    p[4] = raw[5]; p[5] = raw[4];
    p[6] = raw[7]; p[7] = raw[6];
    memcpy(p + 8, raw + 8, 8);
}

static void rand_guid(unsigned char *p) {
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd >= 0) { ssize_t r = read(fd, p, 16); (void)r; close(fd); }
    else memset(p, 0x42, 16);
    p[6] = (p[6] & 0x0F) | 0x40; /* version 4 */
    p[8] = (p[8] & 0x3F) | 0x80;
}

static void put_name(unsigned char *p, const char *name) {
    /* UTF-16LE, 36 个字符 */
    memset(p, 0, 72);
    for (int i = 0; name[i] && i < 36; i++) { p[i * 2] = name[i]; p[i * 2 + 1] = 0; }
}

static int write_all(int fd, const void *buf, size_t len) {
    const unsigned char *p = buf;
    while (len) {
        ssize_t w = write(fd, p, len);
        if (w < 0) { if (errno == EINTR) continue; return -1; }
        p += w; len -= w;
    }
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 2) { fprintf(stderr, "usage: chaipart <disk>\n"); return 2; }
    const char *dev = argv[1];
    crc_init();

    int fd = open(dev, O_RDWR);
    if (fd < 0) { perror("open disk"); return 1; }
    uint64_t disk_bytes = 0;
    struct stat st;
    if (fstat(fd, &st) == 0 && S_ISBLK(st.st_mode)) {
        if (ioctl(fd, BLKGETSIZE64, &disk_bytes) != 0 || disk_bytes == 0) {
            perror("BLKGETSIZE64"); return 1;
        }
    } else {
        /* 普通文件 (宿主机测试): 用文件大小 */
        off_t end = lseek(fd, 0, SEEK_END);
        if (end <= 0) { perror("lseek size"); return 1; }
        disk_bytes = (uint64_t)end;
    }
    fprintf(stderr, "[chaipart] disk_bytes=%llu\n", (unsigned long long)disk_bytes);
    const uint64_t SECT = 512;
    uint64_t total_sectors = disk_bytes / SECT;
    if (total_sectors < 1024 * 1024) { fprintf(stderr, "disk too small\n"); return 1; }

    const uint64_t esp_sectors = 256ull * 1024 * 1024 / SECT; /* 256MiB */
    const uint64_t align = 2048; /* 1MiB */
    uint64_t p1_start = align;
    uint64_t p1_end = p1_start + esp_sectors - 1;
    uint64_t p2_start = p1_end + 1;
    uint64_t last_usable = total_sectors - 34; /* 备份 GPT 占 33 扇区 */
    uint64_t p2_end = last_usable;
    if (p2_end <= p2_start) { fprintf(stderr, "disk too small for layout\n"); return 1; }

    printf("[chaipart] %s: %llu MiB total\n", dev,
           (unsigned long long)(disk_bytes / 1048576));
    printf("[chaipart] p1 ESP      : sectors %llu-%llu (256 MiB)\n",
           (unsigned long long)p1_start, (unsigned long long)p1_end);
    printf("[chaipart] p2 CHAIROOT : sectors %llu-%llu (%llu MiB)\n",
           (unsigned long long)p2_start, (unsigned long long)p2_end,
           (unsigned long long)((p2_end - p2_start + 1) * SECT / 1048576));

    /* 分区条目: 128 条 * 128 字节 = 32 扇区 */
    unsigned char entries[128 * 128];
    memset(entries, 0, sizeof(entries));
    /* p1 ESP */
    put_guid(entries + 0, "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"); /* EFI System */
    rand_guid(entries + 16);
    put64(entries + 32, p1_start); put64(entries + 40, p1_end);
    put64(entries + 48, 0);
    put_name(entries + 56, "CHAIESP");
    /* p2 Linux filesystem */
    put_guid(entries + 128, "0FC63DAF-8483-4772-8E79-3D69D8477DE4");
    rand_guid(entries + 128 + 16);
    put64(entries + 128 + 32, p2_start); put64(entries + 128 + 40, p2_end);
    put64(entries + 128 + 48, 0);
    put_name(entries + 128 + 56, "CHAIROOT");
    uint32_t entries_crc = crc32_of(entries, sizeof(entries));

    unsigned char disk_guid[16];
    rand_guid(disk_guid);

    /* GPT 头 (92 字节有效, 放在一个扇区里) */
    unsigned char hdr[512];
    memset(hdr, 0, sizeof(hdr));
    memcpy(hdr, "EFI PART", 8);
    put32(hdr + 8, 0x00010000); /* revision 1.0 */
    put32(hdr + 12, 92);        /* header size */
    put64(hdr + 24, 1);         /* current LBA */
    put64(hdr + 32, total_sectors - 1); /* backup LBA */
    put64(hdr + 40, 34);        /* first usable */
    put64(hdr + 48, last_usable);
    memcpy(hdr + 56, disk_guid, 16);
    put64(hdr + 72, 2);         /* entries LBA */
    put32(hdr + 80, 128);
    put32(hdr + 84, 128);
    put32(hdr + 88, entries_crc);
    put32(hdr + 16, crc32_of(hdr, 92));

    /* 保护性 MBR */
    unsigned char mbr[512];
    memset(mbr, 0, sizeof(mbr));
    mbr[446 + 4] = 0xEE;
    put32(mbr + 446 + 8, 1);
    uint32_t mbr_size = total_sectors - 1 > 0xFFFFFFFFull ? 0xFFFFFFFFu : (uint32_t)(total_sectors - 1);
    put32(mbr + 446 + 12, mbr_size);
    mbr[510] = 0x55; mbr[511] = 0xAA;

    /* 写主表: MBR, 头(LBA1), 条目(LBA2..33) */
    if (pwrite(fd, mbr, 512, 0) != 512) { perror("write mbr"); return 1; }
    if (pwrite(fd, hdr, 512, SECT) != 512) { perror("write hdr"); return 1; }
    if (pwrite(fd, entries, sizeof(entries), 2 * SECT) != (ssize_t)sizeof(entries)) {
        perror("write entries"); return 1;
    }
    /* 备份表: 条目在倒数 33 扇区, 头在最后一扇区 */
    unsigned char bhdr[512];
    memcpy(bhdr, hdr, 512);
    put32(bhdr + 16, 0);
    put64(bhdr + 24, total_sectors - 1);
    put64(bhdr + 32, 1);
    put64(bhdr + 72, total_sectors - 33);
    put32(bhdr + 16, crc32_of(bhdr, 92));
    if (pwrite(fd, entries, sizeof(entries), (total_sectors - 33) * SECT) != (ssize_t)sizeof(entries)) {
        perror("write backup entries"); return 1;
    }
    if (pwrite(fd, bhdr, 512, (total_sectors - 1) * SECT) != 512) {
        perror("write backup hdr"); return 1;
    }
    fsync(fd);

    /* 让内核重读分区表 */
    if (ioctl(fd, BLKRRPART, 0) != 0)
        fprintf(stderr, "[chaipart] BLKRRPART failed (%s), partitions may need rescan\n",
                strerror(errno));
    close(fd);
    printf("[chaipart] GPT written OK\n");
    return 0;
}
