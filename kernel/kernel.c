/* Renora Kernel - 纯自研内核 v0.2
 * UEFI 直启, 无 Linux/BusyBox/GRUB。固件只提供 GOP 帧缓冲与输入协议
 * (相当于 BIOS 层), 桌面/窗口/菜单/设置全部本文件自研。
 * v0.2: BootInfo 交接/自有堆/通用定时器/协作任务/ramfs。下一层: xHCI 驱动后 ExitBootServices。 */
typedef unsigned char u8; typedef unsigned short u16;
typedef unsigned int u32; typedef unsigned long long u64;
typedef long long i64; typedef int i32;
typedef u64 EFI_STATUS; typedef void *EFI_HANDLE;
typedef struct { u32 a; u16 b, c; u8 d[8]; } EFI_GUID;

typedef struct {
    char hdr[24];
    void *raise_tpl, *restore_tpl, *alloc_pages, *free_pages;
    EFI_STATUS (*get_memmap)(u64 *, void *, u64 *, u64 *, u32 *);
    EFI_STATUS (*alloc_pool)(u32, u64, void **);
    void *free_pool;
    EFI_STATUS (*create_event)(u32, u64, void *, void *, void **);
    EFI_STATUS (*set_timer)(void *, u32, u64);
    EFI_STATUS (*wait_event)(u64, void **, u64 *);
    void *signal_event;
    void *close_event;
    EFI_STATUS (*check_event)(void *);
    void *install_proto, *reinstall_proto;
    void *uninstall_proto;
    EFI_STATUS (*handle_proto)(EFI_HANDLE, EFI_GUID *, void **);
    void *reserved, *reg_notify;
    void *locate_handle, *locate_devpath, *install_cfg, *load_image;
    void *start_image, *exit, *unload_image;
    EFI_STATUS (*exit_boot)(EFI_HANDLE, u64);
    void *monotonic;
    EFI_STATUS (*stall)(u64);
    void *watchdog;
    EFI_STATUS (*connect)(EFI_HANDLE, void *, void *, u8);
    void *disconnect;
    EFI_STATUS (*open_proto)(EFI_HANDLE, EFI_GUID *, void **, EFI_HANDLE, EFI_HANDLE, u32);
    void *close_proto;
    void *open_proto_info, *protos_per_handle;
    EFI_STATUS (*locate_handle_buf)(u32, EFI_GUID *, void *, u64 *, EFI_HANDLE **);
    EFI_STATUS (*locate_proto)(EFI_GUID *, void *, void **);
} BootServices;
typedef struct { u16 year; u8 mon, day, hour, min, sec, pad1; u32 nano;
                 i32 tz; u8 daylight, pad2; } EfiTime;
typedef struct { char hdr[24];
    EFI_STATUS (*get_time)(EfiTime *, void *);
} RuntimeServices;
typedef struct {
    void *reset;
    EFI_STATUS (*read_key)(void *, void *);
    void *wait_key;
} ConIn;
typedef struct {
    char hdr[24]; u16 *vendor; u32 rev; u32 pad;
    EFI_HANDLE con_in_handle; ConIn *con_in;
    EFI_HANDLE con_out_handle; struct { void *reset; EFI_STATUS (*out)(void *, u16 *); } *con_out;
    EFI_HANDLE err_handle; void *std_err;
    RuntimeServices *runtime; BootServices *boot;
    u64 num_tables;
    struct { EFI_GUID guid; void *ptr; } *cfg_table;
} SystemTable;

static SystemTable *ST; static BootServices *BS; static EFI_HANDLE img_handle;

/* GOP */
typedef struct { u32 ver, hres, vres, fmt; u32 masks[4]; u32 ppsl; } GopInfo;
typedef struct { u32 max_mode, mode; GopInfo *info; u64 info_size;
                 u64 fb_base, fb_size; } GopMode;
typedef struct { EFI_STATUS (*query)(void *, u32, u64 *, GopInfo **);
    EFI_STATUS (*set)(void *, u32);
    EFI_STATUS (*blt)(void *, void *, u32, u64, u64, u64, u64, u64, u64, u64);
    GopMode *mode; } Gop;
static Gop *gop; static u32 *fb; static int PPSL;
static int PW, PH;          /* 物理分辨率 */
static int W, H;            /* 逻辑分辨率 (UI 坐标系) */
static int S100 = 100;      /* UI 缩放百分比 */
static u32 *canvas;         /* 逻辑画布 */
static u32 *pbuf;           /* 物理上屏缓冲 */

/* 输入协议 */
typedef struct { u64 x, y, z; u32 btn; } AbsState;
typedef struct { u64 min_x, max_x, min_y, max_y, min_z, max_z; u32 attr; } AbsMode;
typedef struct { EFI_STATUS (*reset)(void *, u8);
    EFI_STATUS (*get_state)(void *, AbsState *);
    void *wait; AbsMode *mode; } AbsPtr;
typedef struct { i32 rx, ry, rz; u8 left, right; } SpState;
typedef struct { EFI_STATUS (*reset)(void *, u8);
    EFI_STATUS (*get_state)(void *, SpState *);
    void *wait; void *mode; } SimplePtr;
static AbsPtr *abs_ptr; static SimplePtr *sp_ptr;
static AbsPtr *abs_all[8]; static int n_abs;
static SimplePtr *sp_all[8]; static int n_sp;
static long diag_sp_ok, diag_sp_rx, diag_sp_rc;


#include "font.h"
/* PSF2 字体解析 */
static const u8 *glyph_data; static u32 glyph_count, glyph_h, glyph_bytes;
static u32 uni_map[8192]; /* codepoint<8192 直接映射, 汉字另查表 */
static u32 *uni_cps; static int uni_n;
static void font_init(void) {
    const u32 *h = (const u32 *)font_psf;
    glyph_count = h[4]; glyph_bytes = h[5]; glyph_h = h[6];
    glyph_data = font_psf + h[2];
    const u8 *p = glyph_data + glyph_count * glyph_bytes;
    const u8 *end = font_psf + sizeof(font_psf);
    static u32 cps[4096]; uni_cps = cps;
    for (u32 g = 0; g < glyph_count && p < end; g++) {
        while (p < end && *p != 0xFF) {
            u32 cp; int n;
            if (*p < 0x80) { cp = *p; n = 1; }
            else if ((*p & 0xE0) == 0xC0) { cp = *p & 0x1F; n = 2; }
            else if ((*p & 0xF0) == 0xE0) { cp = *p & 0x0F; n = 3; }
            else { cp = *p & 0x07; n = 4; }
            for (int i = 1; i < n && p + i < end; i++) cp = (cp << 6) | (p[i] & 0x3F);
            if (cp < 8192) uni_map[cp] = g;
            else if (uni_n < 4096) { cps[uni_n++] = cp; cps[uni_n++] = g; }
            p += n;
        }
        p++;
    }
}
static u32 glyph_of(u32 cp) {
    if (cp < 8192) return uni_map[cp];
    for (int i = 0; i + 1 < uni_n; i += 2) if (uni_cps[i] == cp) return uni_cps[i + 1];
    return 0;
}
static u32 utf8_next(const char **sp) {
    const u8 *s = (const u8 *)*sp; if (!*s) return 0;
    u32 cp; int n;
    if (*s < 0x80) { cp = *s; n = 1; }
    else if ((*s & 0xE0) == 0xC0) { cp = *s & 0x1F; n = 2; }
    else if ((*s & 0xF0) == 0xE0) { cp = *s & 0x0F; n = 3; }
    else { cp = *s & 0x07; n = 4; }
    for (int i = 1; i < n; i++) cp = (cp << 6) | (s[i] & 0x3F);
    *sp += n; return cp;
}

/* 绘图 */
static u32 rgb(int r, int g, int b) { return (r << 16) | (g << 8) | b; }
static void px(int x, int y, u32 c) {
    if (x >= 0 && x < W && y >= 0 && y < H) canvas[y * W + x] = c;
}
static void blend_px(int x, int y, u32 c, int a) {
    if (x < 0 || x >= W || y < 0 || y >= H || a <= 0) return;
    if (a > 255) a = 255;
    u32 d = canvas[y * W + x];
    int r = ((c >> 16 & 255) * a + (d >> 16 & 255) * (255 - a)) / 255;
    int g = ((c >> 8 & 255) * a + (d >> 8 & 255) * (255 - a)) / 255;
    int b = ((c & 255) * a + (d & 255) * (255 - a)) / 255;
    canvas[y * W + x] = rgb(r, g, b);
}
static void recta(int x, int y, int w, int h, u32 c, int a) {
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) blend_px(i, j, c, a);
}
static void rrect(int x, int y, int w, int h, int r, u32 c, int a) {
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
        int dx = i < r ? r - i : (i >= w - r ? i - (w - r - 1) : 0);
        int dy = j < r ? r - j : (j >= h - r ? j - (h - r - 1) : 0);
        if (dx && dy && dx * dx + dy * dy > r * r) continue;
        blend_px(x + i, y + j, c, a);
    }
}
static void circle(int cx, int cy, int r, u32 c, int a) {
    for (int j = -r; j <= r; j++) for (int i = -r; i <= r; i++)
        if (i * i + j * j <= r * r) blend_px(cx + i, cy + j, c, a);
}
static int char_adv(u32 cp) { return cp >= 0x80 ? 18 : 10; }
static void draw_char(int x, int y, u32 cp, u32 c) {
    u32 g = glyph_of(cp); if (!g && cp != ' ') g = 0;
    const u8 *bits = glyph_data + g * glyph_bytes;
    int gw = cp >= 0x80 ? 16 : 10, ox = cp >= 0x80 ? 0 : 3;
    for (u32 j = 0; j < glyph_h && j < 16; j++)
        for (int i = 0; i < 16; i++)
            if (bits[j * 2 + i / 8] & (0x80 >> (i % 8))) {
                int dx = x + i - ox;
                if (dx >= x && dx < x + gw) px(dx, y + j, c);
            }
}
static int text_w(const char *s) { int w = 0; u32 cp;
    while ((cp = utf8_next(&s))) w += char_adv(cp); return w; }
static void draw_text(int x, int y, const char *s, u32 c) { u32 cp;
    while ((cp = utf8_next(&s))) { draw_char(x, y, cp, c); x += char_adv(cp); } }
static void draw_text_c(int cx, int y, const char *s, u32 c) {
    draw_text(cx - text_w(s) / 2, y, s, c); }
static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }
static void fmt_int(char *out, long v) {
    char tmp[24]; int n = 0;
    if (v == 0) { out[0] = '0'; out[1] = 0; return; }
    if (v < 0) { *out++ = '-'; v = -v; }
    while (v) { tmp[n++] = '0' + v % 10; v /= 10; }
    while (n) *out++ = tmp[--n];
    *out = 0;
}
static void fmt2(char *out, int v) { out[0] = '0' + v / 10; out[1] = '0' + v % 10; out[2] = 0; }

/* 状态 */
static int mx = 512, my = 384, mbtn = 0, prev_btn = 0;

/* USB HID 鼠标驱动 (EFI_USB_IO_PROTOCOL 直读, 绕开 SimplePointer) */
typedef struct { u8 type, req; u16 val, idx, len; } UsbSetup;
typedef struct {
    EFI_STATUS (*control)(void *, UsbSetup *, u32, u32, void *, u64, u32 *);
    EFI_STATUS (*bulk)(void *, u8, void *, u64 *, u64, u32 *);
    void *async_intr;
    EFI_STATUS (*sync_intr)(void *, u8, void *, u64 *, u64, u32 *);
    void *isoc, *async_isoc;
    EFI_STATUS (*dev_desc)(void *, void *);
    EFI_STATUS (*cfg_desc)(void *, void *);
    EFI_STATUS (*if_desc)(void *, void *);
    EFI_STATUS (*ep_desc)(void *, u8, void *);
    void *str_desc, *langs, *port_reset;
} UsbIo;
static UsbIo *usb_mouse; static u8 usb_ep; static int n_usb;
static long diag_usb_ok, diag_usb_mv;
static void usb_mouse_init(void) {
    EFI_GUID usb_guid = {0x2b2f68d6, 0x0cd2, 0x44cf, {0x8e,0x8b,0xbb,0xa2,0x0b,0x1b,0x5b,0x75}};
    u64 nh = 0; EFI_HANDLE *handles = 0;
    if (BS->locate_handle_buf(2, &usb_guid, 0, &nh, &handles) != 0) return;
    for (u64 i = 0; i < nh; i++) {
        UsbIo *io = 0;
        if (BS->handle_proto(handles[i], &usb_guid, (void **)&io) != 0 || !io) continue;
        u8 ifd[9];
        if (io->if_desc(io, ifd) != 0) continue;
        /* bInterfaceClass=3 HID, SubClass=1 boot, Protocol=2 mouse */
        if (ifd[5] != 3 || ifd[6] != 1 || ifd[7] != 2) continue;
        n_usb++;
        /* 找中断 IN 端点 */
        for (u8 e = 0; e < ifd[4]; e++) {
            u8 epd[7];
            if (io->ep_desc(io, e, epd) != 0) continue;
            if ((epd[2] & 0x80) && (epd[3] & 3) == 3) { usb_ep = epd[2]; break; }
        }
        if (!usb_ep) continue;
        /* SET_PROTOCOL boot(0), SET_IDLE 0 */
        UsbSetup sp = {0x21, 0x0B, 0, ifd[2], 0};
        u32 st = 0;
        io->control(io, &sp, 0 /*EfiUsbNoData*/, 1000, 0, 0, &st);
        UsbSetup si = {0x21, 0x0A, 0, ifd[2], 0};
        io->control(io, &si, 0, 1000, 0, 0, &st);
        usb_mouse = io;
        return;
    }
}
static void usb_mouse_poll(void) {
    if (!usb_mouse) return;
    u8 buf[8]; u64 len = 8; u32 st = 0;
    if (usb_mouse->sync_intr(usb_mouse, usb_ep, buf, &len, 1, &st) == 0 && len >= 3) {
        diag_usb_ok++;
        int dx = (signed char)buf[1], dy = (signed char)buf[2];
        diag_usb_mv += dx + dy;
        mx += dx * 2; my += dy * 2;
        if (mx < 0) mx = 0; if (mx >= W) mx = W - 1;
        if (my < 0) my = 0; if (my >= H) my = H - 1;
        mbtn = (buf[0] & 1) ? 1 : 0;
    }
}


/* ===== v0.2 内核层: BootInfo / 堆 / 定时器 / 任务 / ramfs ===== */
typedef struct {
    u32 magic;              /* 'RNRA' */
    u32 *fb; int pw, ph, ppsl;
    u64 ram_mb; u64 memmap_entries; void *rsdp;
    u64 timer_freq;
} BootInfo;
static BootInfo boot_info;

/* 自有堆: 16MB arena 自由链表 */
typedef struct Block { u64 size; struct Block *next; int free; int pad; } Block; /* 32B 头, 数据 16 对齐 */
static u8 *heap_base; static Block *heap_head;
static long heap_used_kb, heap_total_kb;
static void heap_init(void *mem, u64 size) {
    heap_base = mem; heap_total_kb = size / 1024;
    heap_head = (Block *)mem;
    heap_head->size = size - sizeof(Block);
    heap_head->next = 0; heap_head->free = 1;
}
static void *kmalloc(u64 n) {
    n = (n + 15) & ~15ULL;
    for (Block *b = heap_head; b; b = b->next) {
        if (!b->free || b->size < n) continue;
        if (b->size > n + sizeof(Block) + 64) {
            Block *nb = (Block *)((u8 *)b + sizeof(Block) + n);
            nb->size = b->size - n - sizeof(Block);
            nb->next = b->next; nb->free = 1;
            b->next = nb; b->size = n;
        }
        b->free = 0; heap_used_kb += (n + sizeof(Block)) / 1024 + 1;
        return (u8 *)b + sizeof(Block);
    }
    return 0;
}
static void kfree(void *ptr) {
    if (!ptr) return;
    Block *b = (Block *)((u8 *)ptr - sizeof(Block));
    b->free = 1; heap_used_kb -= (b->size + sizeof(Block)) / 1024 + 1;
    if (b->next && b->next->free) { b->size += sizeof(Block) + b->next->size; b->next = b->next->next; }
}

/* 通用定时器 (ARM generic timer, 不靠固件) */
static u64 timer_freq_hz, timer_start;
static u64 rd_cntpct(void) { u64 v; __asm__ volatile("mrs %0, cntpct_el0" : "=r"(v)); return v; }
static u64 rd_cntfrq(void) { u64 v; __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v)); return v; }
static u64 timer_ms(void) {
    if (!timer_freq_hz) return 0;
    return (rd_cntpct() - timer_start) * 1000 / timer_freq_hz;
}

/* ramfs */
typedef struct { char name[32]; u8 *data; u64 len; int used; } RamFile;
static RamFile ramfs[16]; static int ramfs_n;
static int ramfs_write(const char *name, const char *data) {
    u64 len = 0; while (data[len]) len++;
    for (int i = 0; i < 16; i++) if (ramfs[i].used) {
        int eq = 1; for (int k = 0; name[k] || ramfs[i].name[k]; k++)
            if (name[k] != ramfs[i].name[k]) { eq = 0; break; }
        if (eq) { kfree(ramfs[i].data); ramfs[i].data = kmalloc(len + 1);
            for (u64 k = 0; k <= len; k++) ramfs[i].data[k] = data[k];
            ramfs[i].len = len; return 0; }
    }
    for (int i = 0; i < 16; i++) if (!ramfs[i].used) {
        int k = 0; while (name[k] && k < 31) { ramfs[i].name[k] = name[k]; k++; }
        ramfs[i].name[k] = 0;
        ramfs[i].data = kmalloc(len + 1);
        for (u64 j = 0; j <= len; j++) ramfs[i].data[j] = data[j];
        ramfs[i].len = len; ramfs[i].used = 1; ramfs_n++;
        return 0;
    }
    return -1;
}

/* 协作任务调度 (无栈协程: PD 影子栈校验下切栈 abort, 步进式真调度) */
#define MAXTASK 8
typedef struct { int state; const char *name; long yields; void (*step)(void); } Task;
static Task tasks[MAXTASK]; static int n_tasks, cur_task;
static int task_create(const char *name, void (*step)(void)) {
    if (n_tasks >= MAXTASK) return -1;
    Task *t = &tasks[n_tasks];
    t->name = name; t->state = 1; t->yields = 0; t->step = step;
    return n_tasks++;
}
static void sched_run(void) {
    for (int i = 1; i < n_tasks; i++)
        if (tasks[i].state == 1 && tasks[i].step) {
            cur_task = i; tasks[i].yields++; tasks[i].step();
        }
    cur_task = 0;
}
static long clock_task_ticks, idle_task_ticks;
static void clock_task(void) { clock_task_ticks++; }
static void idle_task(void) { idle_task_ticks++; }


/* PCI 扫描 (ACPI MCFG ECAM) 找 xHCI */
static u64 ecam_base; static int xhci_bus = -1, xhci_dev, xhci_fn;
static u64 xhci_bar;
static u32 pci_cfg32(int bus, int dev, int fn, int off) {
    volatile u32 *a = (volatile u32 *)(ecam_base + ((u64)bus << 20) +
                      ((u64)dev << 15) + ((u64)fn << 12) + off);
    return *a;
}
static void pci_scan_xhci(void) {
    if (!boot_info.rsdp) return;
    u8 *rsdp = boot_info.rsdp;
    u64 xsdt = *(u64 *)(rsdp + 24);
    if (!xsdt) return;
    u8 *x = (u8 *)xsdt;
    u32 len = *(u32 *)(x + 4);
    for (u32 off = 36; off + 8 <= len; off += 8) {
        u8 *t = (u8 *)(*(u64 *)(x + off));
        if (t[0]=='M' && t[1]=='C' && t[2]=='F' && t[3]=='G') {
            ecam_base = *(u64 *)(t + 44);
            break;
        }
    }
    if (!ecam_base) return;
    for (int bus = 0; bus < 8 && xhci_bus < 0; bus++)
        for (int dev = 0; dev < 32 && xhci_bus < 0; dev++)
            for (int fn = 0; fn < 8; fn++) {
                u32 id = pci_cfg32(bus, dev, fn, 0);
                if ((id & 0xffff) == 0xffff) continue;
                u32 cls = pci_cfg32(bus, dev, fn, 8) >> 8;
                if (cls == 0x0C0330) {
                    xhci_bus = bus; xhci_dev = dev; xhci_fn = fn;
                    u32 bar_lo = pci_cfg32(bus, dev, fn, 0x10);
                    u32 bar_hi = pci_cfg32(bus, dev, fn, 0x14);
                    xhci_bar = ((u64)bar_hi << 32) | (bar_lo & ~0xFULL);
                    break;
                }
            }
}

static void kernel_layer_init(void) {
    void *arena = 0;
    BS->alloc_pool(2, 16 * 1024 * 1024, &arena);
    heap_init(arena, 16 * 1024 * 1024);
    timer_freq_hz = 0; timer_start = 0; /* PD cntpct 疑陷阱, 先关 */
    /* BootInfo: 内存图 + ACPI RSDP */
    boot_info.magic = 0x524E5241; /* RNRA */
    boot_info.fb = fb; boot_info.pw = PW; boot_info.ph = PH; boot_info.ppsl = PPSL;
    boot_info.timer_freq = timer_freq_hz;
    {
        static u8 mm[16384]; u64 mmsz = sizeof(mm), key = 0, dsz = 0; u32 dver = 0;
        if (BS->get_memmap(&mmsz, mm, &key, &dsz, &dver) == 0 && dsz) {
            u64 total = 0, cnt = 0;
            for (u64 off = 0; off + dsz <= mmsz; off += dsz) {
                u32 type = *(u32 *)(mm + off);
                u64 pages = *(u64 *)(mm + off + 24);
                if (type == 7) total += pages * 4096; /* EfiConventionalMemory */
                cnt++;
            }
            boot_info.ram_mb = total / 1048576;
            boot_info.memmap_entries = cnt;
        }
        EFI_GUID acpi20 = {0x8868e871, 0xe4f1, 0x11d3, {0xbc,0x22,0x00,0x80,0xc7,0x3c,0x88,0x81}};
        for (u64 i = 0; i < ST->num_tables; i++) {
            EFI_GUID *g = &ST->cfg_table[i].guid;
            if (g->a == acpi20.a && g->b == acpi20.b && g->c == acpi20.c)
                boot_info.rsdp = ST->cfg_table[i].ptr;
        }
    }
    pci_scan_xhci();
    ramfs_write("/readme.txt", "Renora ramfs");
    ramfs_write("/settings.txt", "theme=0");
    /* 主任务登记 + 两个后台任务 */
    tasks[0].name = "desktop"; tasks[0].state = 1; n_tasks = 1; cur_task = 0;
    task_create("clock", clock_task);
    task_create("idle", idle_task);
}


static int theme = 0, show_seconds = 1, dock_labels = 1, boot_secs = 5;
static int boot_menu = 1, boot_sel = 0, start_open = 0, settings_open = 0;
static u64 tick_ms = 0, boot_deadline_ms = 5000;
static const char *theme_names[] = {"深蓝", "紫霞", "青冥"};

static void wallpaper(void) {
    for (int y = 0; y < H; y++) {
        int t = y * 255 / H;
        u32 c = theme == 1 ? rgb(28 + t / 5, 12 + t / 10, 48 + t / 4)
              : theme == 2 ? rgb(6 + t / 12, 34 + t / 4, 40 + t / 6)
              : rgb(10 + t / 8, 24 + t / 5, 52 + t / 3);
        for (int x = 0; x < W; x++) canvas[y * W + x] = c;
    }
    int gr = (W < H ? W : H) * 3 / 8;
    for (int r = gr; r > 0; r -= 8) {
        int a = 3 + (gr - r) / 14; if (a > 26) a = 26;
        circle(W * 3 / 4, H / 3, r,
               theme == 1 ? rgb(190, 80, 160) : theme == 2 ? rgb(40, 200, 170) : rgb(40, 140, 190), a);
        circle(W / 5, H * 3 / 4, r * 2 / 3,
               theme == 1 ? rgb(240, 140, 80) : theme == 2 ? rgb(60, 140, 220) : rgb(120, 60, 170), a > 18 ? 18 : a);
    }
    draw_text_c(W / 2, H / 2 - 60, "Renora", rgb(235, 245, 255));
    draw_text_c(W / 2, H / 2 - 36, "混沌 · 纯自研内核", rgb(170, 205, 235));
}
static void cursor(void) {
    for (int j = 0; j < 18; j++) {
        int w = j < 12 ? j * 2 / 3 + 2 : 10 - (j - 12);
        for (int i = 0; i < w; i++)
            px(mx + i, my + j, (i == 0 || j == 17) ? rgb(20, 30, 45) : rgb(255, 255, 255));
    }
}
static const char *boot_items[] = {"进入桌面", "设置", "重启提示", "关于内核"};
static void draw_boot(void) {
    wallpaper();
    int mw = 420, mh = 4 * 56 + 130, x = (W - mw) / 2, y = (H - mh) / 2;
    rrect(x + 6, y + 10, mw, mh, 18, rgb(0, 0, 0), 90);
    rrect(x, y, mw, mh, 18, rgb(20, 30, 48), 246);
    draw_text_c(W / 2, y + 22, "Renora · 混沌", rgb(238, 246, 255));
    char num[24]; long left = (long)((boot_deadline_ms - tick_ms + 999) / 1000);
    if (left < 0) left = 0;
    fmt_int(num, left);
    draw_text_c(W / 2 - 60, y + 48, "开机菜单  内核 v0.2  ", rgb(165, 200, 235));
    draw_text(W / 2 + 52, y + 48, num, rgb(165, 200, 235));
    draw_text(W / 2 + 66, y + 48, "秒后自动进入桌面", rgb(165, 200, 235));
    for (int i = 0; i < 4; i++) {
        int oy = y + 86 + i * 56;
        int hover = mx >= x + 24 && mx < x + mw - 24 && my >= oy && my < oy + 46;
        if (i == boot_sel || hover)
            rrect(x + 24, oy, mw - 48, 46, 12, rgb(70, 140, 230), i == boot_sel ? 200 : 110);
        else rrect(x + 24, oy, mw - 48, 46, 12, rgb(255, 255, 255), 22);
        draw_text_c(W / 2, oy + 15, boot_items[i], rgb(238, 246, 255));
    }
    draw_text_c(W / 2, y + mh - 34, "上下键选择  回车确认  也可点鼠标", rgb(150, 185, 220));
    cursor();
}
static const char *dock_labels_s[] = {"设置", "关于", "菜单", "电源"};
static int dock_x0, dock_y, dock_w;
static void draw_desktop(void) {
    wallpaper();
    /* 顶栏 */
    recta(0, 0, W, 30, rgb(10, 18, 32), 200);
    draw_text(14, 7, "Renora · 混沌", rgb(235, 245, 255));
    EfiTime tm; char buf[64]; int bi = 0;
    const char *pre = "纯自研内核  ";
    for (int i = 0; pre[i]; i++) buf[bi++] = pre[i];
    if (ST->runtime->get_time(&tm, 0) == 0) {
        char n[4];
        fmt2(n, tm.hour); buf[bi++] = n[0]; buf[bi++] = n[1]; buf[bi++] = ':';
        fmt2(n, tm.min); buf[bi++] = n[0]; buf[bi++] = n[1];
        if (show_seconds) { buf[bi++] = ':'; fmt2(n, tm.sec); buf[bi++] = n[0]; buf[bi++] = n[1]; }
    }
    buf[bi] = 0;
    draw_text(W - text_w(buf) - 14, 7, buf, rgb(200, 225, 248));
    /* Dock */
    int n = 4, iw = 76;
    dock_w = n * iw + 24; dock_x0 = (W - dock_w) / 2; dock_y = H - 92;
    rrect(dock_x0, dock_y, dock_w, 76, 20, rgb(18, 28, 44), 185);
    u32 cols[] = {rgb(150, 110, 220), rgb(80, 140, 240), rgb(30, 160, 110), rgb(230, 90, 90)};
    for (int i = 0; i < n; i++) {
        int cx = dock_x0 + 12 + i * iw + iw / 2;
        int hover = mx >= cx - 34 && mx < cx + 34 && my >= dock_y && my < dock_y + 76;
        if (hover) rrect(cx - 34, dock_y + 6, 68, 64, 16, rgb(255, 255, 255), 36);
        rrect(cx - 20, dock_y + 10, 40, 36, 10, cols[i], 235);
        if (i == 0) { circle(cx, dock_y + 28, 11, rgb(255, 255, 255), 230); circle(cx, dock_y + 28, 5, cols[i], 255); }
        if (i == 1) draw_text_c(cx, dock_y + 20, "R", rgb(255, 255, 255));
        if (i == 2) draw_text_c(cx, dock_y + 20, "≡", rgb(255, 255, 255));
        if (i == 3) { circle(cx, dock_y + 28, 10, rgb(255, 255, 255), 230); circle(cx, dock_y + 28, 6, cols[i], 255); recta(cx - 2, dock_y + 15, 4, 12, rgb(255, 255, 255), 255); }
        if (dock_labels) draw_text_c(cx, dock_y + 52, dock_labels_s[i], rgb(225, 238, 250));
    }
    /* 设置窗 */
    if (settings_open) {
        int w = 720, h = 420, x = (W - w) / 2, y = (H - h) / 2 - 20;
        rrect(x + 6, y + 10, w, h, 14, rgb(0, 0, 0), 90);
        rrect(x, y, w, h, 14, rgb(24, 34, 52), 242);
        rrect(x, y, w, 34, 14, rgb(255, 255, 255), 30);
        circle(x + 20, y + 17, 7, rgb(238, 96, 90), 255);
        draw_text(x + 38, y + 9, "设置", rgb(235, 245, 255));
        char rows[6][96]; char num[24];
        /* 行文本手工拼 */
        const char *labels[6] = {"壁纸主题: ", "顶栏秒针: ", "Dock 标签: ", "开机菜单: ", "显示: ", "内核: "};
        const char *vals[6];
        char v3[32], v4[48];
        vals[0] = theme_names[theme];
        vals[1] = show_seconds ? "开" : "关";
        vals[2] = dock_labels ? "显示" : "隐藏";
        fmt_int(num, boot_secs);
        int vi = 0; for (int i = 0; num[i]; i++) v3[vi++] = num[i];
        const char *suf = " 秒 (点加5秒)";
        for (int i = 0; suf[i]; i++) v3[vi++] = suf[i]; v3[vi] = 0;
        vals[3] = v3;
        char nw[16], nh[16]; fmt_int(nw, PW); fmt_int(nh, PH);
        vi = 0; for (int i = 0; nw[i]; i++) v4[vi++] = nw[i];
        v4[vi++] = 'x'; for (int i = 0; nh[i]; i++) v4[vi++] = nh[i];
        const char *ss = " 缩放 "; for (int i = 0; ss[i]; i++) v4[vi++] = ss[i];
        char ns[16]; fmt_int(ns, S100); for (int i = 0; ns[i]; i++) v4[vi++] = ns[i];
        v4[vi++] = '%'; v4[vi] = 0;
        vals[4] = v4;
        char v5[160]; int v5i = 0;
        const char *kpre = "Renora Kernel v0.2 abs:";
        for (int i = 0; kpre[i]; i++) v5[v5i++] = kpre[i];
        char na[8], nsp[8]; fmt_int(na, n_abs); fmt_int(nsp, n_sp);
        for (int i = 0; na[i]; i++) v5[v5i++] = na[i];
        const char *kmid = " sp:";
        for (int i = 0; kmid[i]; i++) v5[v5i++] = kmid[i];
        for (int i = 0; nsp[i]; i++) v5[v5i++] = nsp[i];
        const char *kmid2 = " ok:";
        for (int i = 0; kmid2[i]; i++) v5[v5i++] = kmid2[i];
        char nok[16]; fmt_int(nok, diag_sp_ok);
        for (int i = 0; nok[i]; i++) v5[v5i++] = nok[i];
        const char *kmid3 = " usb:";
        for (int i = 0; kmid3[i]; i++) v5[v5i++] = kmid3[i];
        char nmv[16]; fmt_int(nmv, n_usb);
        for (int i = 0; nmv[i]; i++) v5[v5i++] = nmv[i];
        const char *kmid4 = " heap:";
        for (int i = 0; kmid4[i]; i++) v5[v5i++] = kmid4[i];
        char nhp[16]; fmt_int(nhp, heap_used_kb);
        for (int i = 0; nhp[i]; i++) v5[v5i++] = nhp[i];
        v5[v5i++] = '/';
        char nht[16]; fmt_int(nht, heap_total_kb);
        for (int i = 0; nht[i]; i++) v5[v5i++] = nht[i];
        v5[v5i++] = 'K';
        const char *kmid5 = " ram:";
        for (int i = 0; kmid5[i]; i++) v5[v5i++] = kmid5[i];
        char nrm[16]; fmt_int(nrm, (long)boot_info.ram_mb);
        for (int i = 0; nrm[i]; i++) v5[v5i++] = nrm[i];
        v5[v5i++] = 'M';
        const char *kmid6 = " task:";
        for (int i = 0; kmid6[i]; i++) v5[v5i++] = kmid6[i];
        char ntk[8]; fmt_int(ntk, n_tasks);
        for (int i = 0; ntk[i]; i++) v5[v5i++] = ntk[i];
        const char *kmid7 = " xhci:";
        for (int i = 0; kmid7[i]; i++) v5[v5i++] = kmid7[i];
        char nxh[8]; fmt_int(nxh, xhci_bus);
        for (int i = 0; nxh[i]; i++) v5[v5i++] = nxh[i];
        v5[v5i++] = '.';
        char nxd[8]; fmt_int(nxd, xhci_dev);
        for (int i = 0; nxd[i]; i++) v5[v5i++] = nxd[i];
        v5[v5i] = 0;
        vals[5] = v5;
        for (int i = 0; i < 6; i++) {
            int ri = 0;
            for (int k = 0; labels[i][k]; k++) rows[i][ri++] = labels[i][k];
            for (int k = 0; vals[i][k]; k++) rows[i][ri++] = vals[i][k];
            rows[i][ri] = 0;
            int oy = y + 52 + i * 46;
            int hover = i < 4 && mx >= x + 26 && mx < x + w - 26 && my >= oy && my < oy + 38;
            rrect(x + 26, oy, w - 52, 38, 10, rgb(255, 255, 255), hover ? 46 : (i < 4 ? 24 : 10));
            draw_text(x + 42, oy + 11, rows[i], rgb(228, 240, 252));
        }
        draw_text(x + 42, y + h - 40, "设置存 ramfs /settings.txt, 硬盘驱动下一层", rgb(150, 185, 220));
    }
    /* 开始菜单 */
    if (start_open) {
        int mw = 260, mh = 4 * 48 + 64, x = 12, y = 38;
        rrect(x + 5, y + 8, mw, mh, 16, rgb(0, 0, 0), 90);
        rrect(x, y, mw, mh, 16, rgb(22, 32, 50), 246);
        draw_text(x + 20, y + 14, "Renora · 混沌", rgb(235, 245, 255));
        draw_text(x + 20, y + 36, "纯自研内核 v0.2", rgb(160, 195, 230));
        const char *items[] = {"设置", "关于内核", "开机菜单", "关机提示"};
        u32 cols2[] = {rgb(150, 110, 220), rgb(80, 140, 240), rgb(30, 160, 110), rgb(230, 90, 90)};
        for (int i = 0; i < 4; i++) {
            int oy = y + 60 + i * 48;
            int hover = mx >= x + 10 && mx < x + mw - 10 && my >= oy && my < oy + 42;
            if (hover) rrect(x + 10, oy, mw - 20, 42, 10, rgb(255, 255, 255), 40);
            rrect(x + 20, oy + 6, 30, 30, 8, cols2[i], 235);
            draw_text(x + 64, oy + 13, items[i], rgb(232, 242, 252));
        }
    }
    cursor();
}
static void present(void) {
    /* 逻辑画布双线性缩放到物理分辨率 */
    for (int y = 0; y < PH; y++) {
        int sy = (int)((long)y * (H - 1) * 256 / (PH > 1 ? PH - 1 : 1));
        int y0 = sy >> 8, fy = sy & 255;
        int y1 = y0 + 1 < H ? y0 + 1 : y0;
        u32 *row0 = canvas + y0 * W, *row1 = canvas + y1 * W;
        u32 *dst = pbuf + y * PW;
        for (int x = 0; x < PW; x++) {
            int sx = (int)((long)x * (W - 1) * 256 / (PW > 1 ? PW - 1 : 1));
            int x0 = sx >> 8, fx = sx & 255;
            int x1 = x0 + 1 < W ? x0 + 1 : x0;
            u32 c00 = row0[x0], c10 = row0[x1], c01 = row1[x0], c11 = row1[x1];
            int r = (int)(((c00>>16&255)*(256-fx)*(256-fy) + (c10>>16&255)*fx*(256-fy) +
                           (c01>>16&255)*(256-fx)*fy + (c11>>16&255)*fx*fy) >> 16);
            int g = (int)(((c00>>8&255)*(256-fx)*(256-fy) + (c10>>8&255)*fx*(256-fy) +
                           (c01>>8&255)*(256-fx)*fy + (c11>>8&255)*fx*fy) >> 16);
            int b = (int)(((c00&255)*(256-fx)*(256-fy) + (c10&255)*fx*(256-fy) +
                           (c01&255)*(256-fx)*fy + (c11&255)*fx*fy) >> 16);
            dst[x] = rgb(r, g, b);
        }
    }
    if (fb) {
        for (int y = 0; y < PH; y++) {
            u32 *dst = fb + y * PPSL;
            u32 *src = pbuf + y * PW;
            for (int x = 0; x < PW; x++) dst[x] = src[x];
        }
    } else {
        gop->blt(gop, pbuf, 2, 0, 0, 0, 0, PW, PH, 0);
    }
}
static void on_click(int x, int y) {
    if (boot_menu) {
        int mw = 420, mh = 4 * 56 + 130, bx = (W - mw) / 2, by = (H - mh) / 2;
        for (int i = 0; i < 4; i++) {
            int oy = by + 86 + i * 56;
            if (x >= bx + 24 && x < bx + mw - 24 && y >= oy && y < oy + 46) {
                boot_menu = 0;
                if (i == 1) settings_open = 1;
                if (i == 2 || i == 3) start_open = 1;
                return;
            }
        }
        return;
    }
    if (y < 30 && x < 190) { start_open = !start_open; return; }
    if (start_open) {
        int mw = 260, mh = 4 * 48 + 64, sx = 12, sy = 38;
        if (x >= sx && x < sx + mw && y >= sy && y < sy + mh) {
            for (int i = 0; i < 4; i++) {
                int oy = sy + 60 + i * 48;
                if (y >= oy && y < oy + 42) {
                    start_open = 0;
                    if (i == 0) settings_open = 1;
                    if (i == 2) { boot_menu = 1; boot_deadline_ms = tick_ms + boot_secs * 1000; }
                    return;
                }
            }
            return;
        }
        start_open = 0;
    }
    if (settings_open) {
        int w = 720, h = 420, wx = (W - w) / 2, wy = (H - h) / 2 - 20;
        if (x >= wx + 12 && x <= wx + 28 && y >= wy + 9 && y <= wy + 25) { settings_open = 0; return; }
        for (int i = 0; i < 4; i++) {
            int oy = wy + 52 + i * 46;
            if (x >= wx + 26 && x < wx + w - 26 && y >= oy && y < oy + 38) {
                if (i == 0) theme = (theme + 1) % 3;
                else if (i == 1) show_seconds = !show_seconds;
                else if (i == 2) dock_labels = !dock_labels;
                else boot_secs = boot_secs >= 30 ? 0 : boot_secs + 5;
                { char sb[64]; int si = 0; const char *sp2 = "theme=";
                  for (int k = 0; sp2[k]; k++) sb[si++] = sp2[k];
                  sb[si++] = '0' + theme; sb[si] = 0;
                  ramfs_write("/settings.txt", sb); }
                return;
            }
        }
    }
    if (y >= dock_y && y < dock_y + 76 && x >= dock_x0 && x < dock_x0 + dock_w) {
        int idx = (x - dock_x0 - 12) / 76;
        if (idx == 0) settings_open = 1;
        else if (idx == 2) start_open = !start_open;
        else if (idx == 1 || idx == 3) start_open = 1;
    }
}
static void on_key(u16 scan, u16 uni) {
    if (boot_menu) {
        if (scan == 0x01) boot_sel = (boot_sel + 3) % 4;       /* Up */
        else if (scan == 0x02) boot_sel = (boot_sel + 1) % 4;  /* Down */
        else if (uni == '\r') {
            boot_menu = 0;
            if (boot_sel == 1) settings_open = 1;
            if (boot_sel == 2 || boot_sel == 3) start_open = 1;
        } else if (scan == 0x17) boot_menu = 0;                /* Esc */
        return;
    }
    if (scan == 0x0B) start_open = !start_open;                /* F1 */
    else if (scan == 0x0C) settings_open = 1;                  /* F2 */
    else if (scan == 0x17) { start_open = 0; settings_open = 0; }
    /* 键盘兜底光标: 方向键移动, 回车点击 (鼠标协议不报数时可用) */
    else if (scan == 0x01) { my -= 28; if (my < 0) my = 0; }
    else if (scan == 0x02) { my += 28; if (my >= H) my = H - 1; }
    else if (scan == 0x03) { mx += 28; if (mx >= W) mx = W - 1; }
    else if (scan == 0x04) { mx -= 28; if (mx < 0) mx = 0; }
    else if (uni == '\r') on_click(mx, my);
}


static void dbg(const char *m) { u16 b[64]; int i=0; while(m[i]&&i<60){b[i]=m[i];i++;} b[i]='\r'; b[i+1]='\n'; b[i+2]=0; ST->con_out->out(ST->con_out,b); }
static void uart(const char *m){ volatile unsigned int *u=(volatile unsigned int*)0x09000000; while(*m){ *u=*m++; } *u='\n'; }
EFI_STATUS EfiMain(EFI_HANDLE image, SystemTable *st) {
    img_handle = image;
    ST = st; BS = st->boot;
    EFI_GUID gop_guid = {0x9042a9de, 0x23dc, 0x4a38, {0x96,0xfb,0x7a,0xde,0xd0,0x80,0x51,0x6a}};
    if (BS->locate_proto(&gop_guid, 0, (void **)&gop) != 0) { dbg("no gop"); return 1; }
    /* 模式选择: 直写帧缓冲优先, 像素最多者 (上限 2560x1440), 无直写则 BltOnly 最大 */
    {
        int best = -1; long best_px = -1;
        int best_blt = -1; long best_blt_px = -1;
        for (u32 m = 0; m < gop->mode->max_mode; m++) {
            u64 sz; GopInfo *info;
            if (gop->query(gop, m, &sz, &info) != 0) continue;
            if (info->hres > 2560 || info->vres > 1440) continue;
            long px = (long)info->hres * info->vres;
            if (info->fmt == 3) { if (px > best_blt_px) { best_blt_px = px; best_blt = (int)m; } }
            else if (px > best_px) { best_px = px; best = (int)m; }
        }
        if (best >= 0) gop->set(gop, (u32)best);
        else if (best_blt >= 0) gop->set(gop, (u32)best_blt);
    }
    PW = gop->mode->info->hres; PH = gop->mode->info->vres;
    PPSL = gop->mode->info->ppsl;
    fb = (u32 *)(u64)gop->mode->fb_base;
    /* UI 缩放: 以 800 逻辑高为基准, 75%..250% */
    S100 = PH * 100 / 800;
    if (S100 < 75) S100 = 75;
    if (S100 > 250) S100 = 250;
    W = PW * 100 / S100; H = PH * 100 / S100;
    if (BS->alloc_pool(2, (u64)W * H * 4, (void **)&canvas) != 0) return 1;
    if (BS->alloc_pool(2, (u64)PW * PH * 4, (void **)&pbuf) != 0) return 1;

    kernel_layer_init();
    font_init();
    mx = W / 2; my = H / 2;
    /* 鼠标: AbsolutePointer 优先, SimplePointer 兜底 */
    EFI_GUID abs_guid = {0x8d59d32b, 0xc655, 0x4ae9, {0x9b,0x15,0xf2,0x59,0x07,0x42,0x44,0x1b}};
    EFI_GUID sp_guid = {0x31878c87, 0x0b75, 0x11d5, {0x9a,0x4f,0x00,0x90,0x27,0x3f,0xc1,0x4d}};
    u64 nh = 0; EFI_HANDLE *handles = 0;
    if (BS->locate_handle_buf(2, &abs_guid, 0, &nh, &handles) == 0) {
        for (u64 i = 0; i < nh && n_abs < 8; i++) {
            AbsPtr *cand = 0;
            if (BS->handle_proto(handles[i], &abs_guid, (void **)&cand) == 0 &&
                cand && cand->mode && cand->mode->max_x > cand->mode->min_x)
                abs_all[n_abs++] = cand;
        }
        if (n_abs) abs_ptr = abs_all[0];
    }
    nh = 0; handles = 0;
    if (BS->locate_handle_buf(2, &sp_guid, 0, &nh, &handles) == 0) {
        for (u64 i = 0; i < nh && n_sp < 8; i++) {
            SimplePtr *cand = 0;
            if (BS->handle_proto(handles[i], &sp_guid, (void **)&cand) == 0 && cand)
                sp_all[n_sp++] = cand;
        }
        if (n_sp) sp_ptr = sp_all[0];
    }
    /* 不 Reset 鼠标: PD 的 SimplePointer Reset 后不再报数 */
    {
        u64 na = 0; EFI_HANDLE *all = 0;
        if (BS->locate_handle_buf(0 /*AllHandles*/, 0, 0, &na, &all) == 0)
            for (u64 i = 0; i < na; i++) BS->connect(all[i], 0, 0, 1);
    }
    usb_mouse_init();
    boot_deadline_ms = boot_secs * 1000;
    void *timer_ev = 0;
    BS->create_event(0x80000000u /*EVT_TIMER*/, 8, 0, 0, &timer_ev);
    BS->set_timer(timer_ev, 1 /*Periodic*/, 160000); /* 16ms, 单位100ns */
    for (;;) {
        BS->stall(16000);
        /* 键盘 */
        struct { u16 scan, uni; } key;
        while (BS->check_event(ST->con_in->wait_key) == 0 &&
               ST->con_in->read_key(ST->con_in, &key) == 0) on_key(key.scan, key.uni);
        /* 鼠标: 每帧直轮询 (固件事件在 PD 不信号, 门控会冻死) */
        {
            int got = 0;
            for (int i = 0; i < n_abs; i++) {
                AbsPtr *ap = abs_all[i]; AbsState s;
                if (ap->get_state(ap, &s) == 0) {
                    int nx = (int)((s.x - ap->mode->min_x) * (u64)W /
                                   (ap->mode->max_x - ap->mode->min_x));
                    int ny = (int)((s.y - ap->mode->min_y) * (u64)H /
                                   (ap->mode->max_y - ap->mode->min_y));
                    if (nx != mx || ny != my || (s.btn & 1)) got = 1;
                    mx = nx; my = ny;
                    mbtn = (s.btn & 1) ? 1 : 0;
                }
            }
            if (!got) for (int i = 0; i < n_sp; i++) {
                SpState s;
                EFI_STATUS r = sp_all[i]->get_state(sp_all[i], &s);
                diag_sp_rc = (long)(r & 0xff);
                if (r == 0) { diag_sp_ok++; diag_sp_rx += s.rx + s.ry;
                    mx += s.rx; my += s.ry;
                    if (mx < 0) mx = 0; if (mx >= W) mx = W - 1;
                    if (my < 0) my = 0; if (my >= H) my = H - 1;
                    if (s.left) mbtn = 1;
                }
            }
        }
        usb_mouse_poll();
        if (mbtn && !prev_btn) on_click(mx, my);
        prev_btn = mbtn;
        if (boot_menu && tick_ms >= boot_deadline_ms) boot_menu = 0;
        /* 脏帧才重绘: 鼠标动/每250ms(时钟与倒计时) */
        static int pmx = -1, pmy = -1; static u64 last_draw = 0;
        if (mx != pmx || my != pmy || tick_ms - last_draw >= 250 || tick_ms == 0) {
            if (boot_menu) draw_boot(); else draw_desktop();
            present();
            pmx = mx; pmy = my; last_draw = tick_ms;
        }
        tick_ms += 16;
        sched_run();
    }
    return 0;
}
