/* Renora Desktop v0.2.0 - 自研帧缓冲图形桌面
 * 直接画 /dev/fb0 (DRM fbdev), evdev 鼠标/键盘, 窗口可拖拽,
 * 内置终端 (pty + shell), 关于/文件窗口, Dock + 顶栏。
 * agent CLI: --help / --json / --version / --shot <file.ppm>
 */
#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <math.h>
#include <poll.h>
#include <dirent.h>
#include <signal.h>
#include <termios.h>
#include <sys/mman.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <sys/utsname.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <linux/kd.h>

#ifndef RENORA_VERSION
#define RENORA_VERSION "0.2.0"
#endif

/* ---------- 画布 ---------- */
static int W = 1280, H = 800;
static uint32_t *canvas;          /* 后缓冲 XRGB */
static uint8_t *fbmem;
static int fb_stride, fb_bpp;
static int shot_mode = 0;

static uint32_t rgb(int r, int g, int b) { return (r << 16) | (g << 8) | b; }
static uint32_t blend(uint32_t dst, uint32_t src, int alpha) { /* alpha 0..255 */
    int r = (((src >> 16) & 255) * alpha + ((dst >> 16) & 255) * (255 - alpha)) / 255;
    int g = (((src >> 8) & 255) * alpha + ((dst >> 8) & 255) * (255 - alpha)) / 255;
    int b = ((src & 255) * alpha + (dst & 255) * (255 - alpha)) / 255;
    return rgb(r, g, b);
}
static void px(int x, int y, uint32_t c) {
    if (x >= 0 && x < W && y >= 0 && y < H) canvas[y * W + x] = c;
}
static void pxa(int x, int y, uint32_t c, int a) {
    if (x >= 0 && x < W && y >= 0 && y < H) canvas[y * W + x] = blend(canvas[y * W + x], c, a);
}
static void rect(int x, int y, int w, int h, uint32_t c) {
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) px(i, j, c);
}
static void recta(int x, int y, int w, int h, uint32_t c, int a) {
    for (int j = y; j < y + h; j++) for (int i = x; i < x + w; i++) pxa(i, j, c, a);
}
static void rrect(int x, int y, int w, int h, int r, uint32_t c, int a) {
    for (int j = 0; j < h; j++) for (int i = 0; i < w; i++) {
        int dx = i < r ? r - i : (i >= w - r ? i - (w - r - 1) : 0);
        int dy = j < r ? r - j : (j >= h - r ? j - (h - r - 1) : 0);
        if (dx * dx + dy * dy <= r * r) pxa(x + i, y + j, c, a);
    }
}
static void circle(int cx, int cy, int r, uint32_t c, int a) {
    for (int j = -r; j <= r; j++) for (int i = -r; i <= r; i++)
        if (i * i + j * j <= r * r) pxa(cx + i, cy + j, c, a);
}

/* ---------- PSF 字体 ---------- */
static uint8_t *glyphs;           /* 512 * 32 字节, 16x16 */
static int nglyphs = 0;
static struct { uint32_t cp; int glyph; } unimap[1024];
static int nunimap = 0;

static int load_font(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return -1;
    uint8_t hdr[32];
    if (fread(hdr, 1, 32, f) != 32) { fclose(f); return -1; }
    uint32_t magic, ver, hsize, flags, len, charsize, height, width;
    memcpy(&magic, hdr, 4); memcpy(&ver, hdr + 4, 4); memcpy(&hsize, hdr + 8, 4);
    memcpy(&flags, hdr + 12, 4); memcpy(&len, hdr + 16, 4); memcpy(&charsize, hdr + 20, 4);
    memcpy(&height, hdr + 24, 4); memcpy(&width, hdr + 28, 4);
    (void)ver; (void)height; (void)width;
    if (magic != 0x864ab572) { fclose(f); return -1; }
    nglyphs = len;
    glyphs = malloc(len * charsize);
    fseek(f, hsize, SEEK_SET);
    if (fread(glyphs, 1, len * charsize, f) != len * charsize) { fclose(f); return -1; }
    if (flags & 1) { /* unicode 表: UTF-8 串, 0xFF 分隔 */
        uint8_t buf[65536];
        size_t n = fread(buf, 1, sizeof(buf), f);
        size_t i = 0; int g = 0;
        while (i < n && g < nglyphs) {
            if (buf[i] == 0xFF) { g++; i++; continue; }
            uint32_t cp; int adv;
            uint8_t c = buf[i];
            if (c < 0x80) { cp = c; adv = 1; }
            else if (c < 0xE0) { cp = ((c & 0x1F) << 6) | (buf[i+1] & 0x3F); adv = 2; }
            else if (c < 0xF0) { cp = ((c & 0x0F) << 12) | ((buf[i+1] & 0x3F) << 6) | (buf[i+2] & 0x3F); adv = 3; }
            else { cp = ((c & 7) << 18) | ((buf[i+1] & 0x3F) << 12) | ((buf[i+2] & 0x3F) << 6) | (buf[i+3] & 0x3F); adv = 4; }
            if (nunimap < 1024) { unimap[nunimap].cp = cp; unimap[nunimap].glyph = g; nunimap++; }
            i += adv;
        }
    }
    fclose(f);
    return 0;
}
static int glyph_of(uint32_t cp) {
    for (int i = 0; i < nunimap; i++) if (unimap[i].cp == cp) return unimap[i].glyph;
    return 0; /* 方框 */
}
static uint32_t utf8_next(const char **sp) {
    const uint8_t *s = (const uint8_t *)*sp;
    if (!*s) return 0;
    uint32_t cp; int adv;
    if (*s < 0x80) { cp = *s; adv = 1; }
    else if (*s < 0xE0) { cp = ((*s & 0x1F) << 6) | (s[1] & 0x3F); adv = 2; }
    else if (*s < 0xF0) { cp = ((*s & 0x0F) << 12) | ((s[1] & 0x3F) << 6) | (s[2] & 0x3F); adv = 3; }
    else { cp = ((*s & 7) << 18) | ((s[1] & 0x3F) << 12) | ((s[2] & 0x3F) << 6) | (s[3] & 0x3F); adv = 4; }
    *sp += adv;
    return cp;
}
static int char_adv(uint32_t cp) { return cp < 0x80 ? 10 : 16; }
static int text_w(const char *s) {
    int w = 0; uint32_t cp;
    while ((cp = utf8_next(&s))) w += char_adv(cp);
    return w;
}
static void draw_char(int x, int y, uint32_t cp, uint32_t c) {
    if (!glyphs) return;
    int g = glyph_of(cp);
    const uint8_t *bm = glyphs + g * 32;
    int off = cp < 0x80 ? -3 : 0;
    for (int j = 0; j < 16; j++) {
        uint16_t row = (bm[j * 2] << 8) | bm[j * 2 + 1];
        for (int i = 0; i < 16; i++)
            if (row & (0x8000 >> i)) px(x + off + i, y + j, c);
    }
}
static void draw_text(int x, int y, const char *s, uint32_t c) {
    uint32_t cp;
    while ((cp = utf8_next(&s))) { draw_char(x, y, cp, c); x += char_adv(cp); }
}
static void draw_text_c(int cx, int y, const char *s, uint32_t c) {
    draw_text(cx - text_w(s) / 2, y, s, c);
}

/* ---------- 窗口 ---------- */
enum { WIN_TERM, WIN_ABOUT, WIN_FILES, WIN_POWER, WIN_SETTINGS, WIN_BROWSER };
#define MAXWIN 8
#define TERM_COLS 72
#define TERM_ROWS 26
typedef struct {
    int used, type, x, y, w, h;
    char title[64];
    /* terminal */
    int pty;
    uint32_t grid[TERM_ROWS][TERM_COLS];
    int cx, cy, esc;
} Win;
static Win wins[MAXWIN];
static int focus_win = -1;
static int mx = 640, my = 400, mbtn = 0;
static int drag_win = -1, drag_dx, drag_dy;
static char net_ip[64] = "";
static int running = 1;
static int start_menu_open = 0;
static int boot_menu = 0, boot_sel = 0;
static time_t boot_deadline = 0;
/* 设置: 主题 0深蓝 1紫霞 2青冥; 顶栏秒针; Dock 标签; 开机菜单秒数 */
static int cfg_theme = 0, cfg_seconds = 1, cfg_dock_labels = 1, cfg_boot_secs = 5;
static const char *theme_names[] = {"深蓝", "紫霞", "青冥"};
static void cfg_load(void) {
    FILE *f = fopen("/root/.renora-desktop.conf", "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f)) {
        int v;
        if (sscanf(line, "theme=%d", &v) == 1 && v >= 0 && v < 3) cfg_theme = v;
        else if (sscanf(line, "seconds=%d", &v) == 1) cfg_seconds = !!v;
        else if (sscanf(line, "dock_labels=%d", &v) == 1) cfg_dock_labels = !!v;
        else if (sscanf(line, "boot_secs=%d", &v) == 1 && v >= 0 && v <= 30) cfg_boot_secs = v;
    }
    fclose(f);
}
static void cfg_save(void) {
    FILE *f = fopen("/root/.renora-desktop.conf", "w");
    if (!f) return;
    fprintf(f, "theme=%d\nseconds=%d\ndock_labels=%d\nboot_secs=%d\n",
            cfg_theme, cfg_seconds, cfg_dock_labels, cfg_boot_secs);
    fclose(f);
}

static void term_putc(Win *w, uint32_t cp) {
    if (w->esc == 1) { if (cp == '[') { w->esc = 2; return; } w->esc = 0; return; }
    if (w->esc == 2) { if (cp >= 0x40 && cp <= 0x7E) w->esc = 0; return; }
    if (cp == 0x1B) { w->esc = 1; return; }
    if (cp == '\r') { w->cx = 0; return; }
    if (cp == '\n') { w->cx = 0; w->cy++; }
    else if (cp == 8 || cp == 0x7F) { if (w->cx > 0) w->cx--; return; }
    else if (cp == '\t') { w->cx = (w->cx + 8) & ~7; }
    else if (cp >= 0x20) {
        int wide = cp >= 0x80 ? 2 : 1;
        if (w->cx + wide > TERM_COLS) { w->cx = 0; w->cy++; }
        if (w->cy < TERM_ROWS) w->grid[w->cy][w->cx] = cp;
        w->cx += wide;
    } else return;
    if (w->cy >= TERM_ROWS) {
        memmove(w->grid, w->grid + 1, sizeof(w->grid) - sizeof(w->grid[0]));
        memset(w->grid[TERM_ROWS - 1], 0, sizeof(w->grid[0]));
        w->cy = TERM_ROWS - 1;
    }
}
static void term_feed(Win *w, const char *buf, int n) {
    const char *p = buf, *end = buf + n;
    while (p < end) {
        const char *save = p;
        uint32_t cp = utf8_next(&p);
        if (p > end) { p = save; break; }
        term_putc(w, cp);
    }
}
static int spawn_term(Win *w) {
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    if (master < 0) return -1;
    grantpt(master); unlockpt(master);
    char *slave = ptsname(master);
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        int s = open(slave, O_RDWR);
        ioctl(s, TIOCSCTTY, 0);
        dup2(s, 0); dup2(s, 1); dup2(s, 2);
        if (s > 2) close(s);
        setenv("TERM", "linux", 1);
        setenv("HOME", "/root", 1);
        chdir("/root");
        execl("/bin/sh", "-sh", NULL);
        _exit(127);
    }
    fcntl(master, F_SETFL, O_NONBLOCK);
    w->pty = master;
    return 0;
}
static Win *open_win(int type, const char *title, int w, int h) {
    for (int i = 0; i < MAXWIN; i++) if (wins[i].used && wins[i].type == type) {
        focus_win = i; return &wins[i];
    }
    for (int i = 0; i < MAXWIN; i++) if (!wins[i].used) {
        Win *win = &wins[i];
        memset(win, 0, sizeof(*win));
        if (w > W - 48) w = W - 48;
        if (h > H - 150) h = H - 150;
        if (w < 320) w = 320;
        if (h < 240) h = 240;
        win->used = 1; win->type = type; win->w = w; win->h = h; win->pty = -1;
        win->x = (W - w) / 2 + i * 28; win->y = (H - h) / 2 - 20 + i * 22;
        if (win->x < 12) win->x = 12;
        if (win->x + w > W - 12) win->x = W - 12 - w;
        if (win->y < 36) win->y = 36;
        if (win->y + h > H - 104) win->y = H - 104 - h;
        snprintf(win->title, sizeof(win->title), "%s", title);
        if (type == WIN_TERM) spawn_term(win);
        focus_win = i;
        return win;
    }
    return NULL;
}
static void close_win(int i) {
    if (wins[i].pty >= 0) close(wins[i].pty);
    wins[i].used = 0; wins[i].pty = -1;
    if (focus_win == i) {
        focus_win = -1;
        for (int j = MAXWIN - 1; j >= 0; j--) if (wins[j].used) { focus_win = j; break; }
    }
}

/* ---------- 绘制 ---------- */
static void draw_wallpaper(void) {
    for (int y = 0; y < H; y++) {
        int t = y * 255 / H;
        uint32_t c = cfg_theme == 1 ? rgb(28 + t / 5, 12 + t / 10, 48 + t / 4)
                   : cfg_theme == 2 ? rgb(6 + t / 12, 34 + t / 4, 40 + t / 6)
                   : rgb(10 + t / 8, 24 + t / 5, 52 + t / 3);
        for (int x = 0; x < W; x++) canvas[y * W + x] = c;
    }
    /* 混沌光晕 */
    int glow = (W < H ? W : H) * 42 / 100;
    for (int r = glow; r > 0; r -= 8) {
        int a = 3 + (glow - r) / 14;
        circle(W * 3 / 4, H / 3, r, cfg_theme == 1 ? rgb(190, 80, 160) : cfg_theme == 2 ? rgb(40, 200, 170) : rgb(40, 140, 190), a > 26 ? 26 : a);
        circle(W / 5, H * 3 / 4, r * 2 / 3, cfg_theme == 1 ? rgb(240, 140, 80) : cfg_theme == 2 ? rgb(60, 140, 220) : rgb(120, 60, 170), a > 18 ? 18 : a);
    }
    draw_text_c(W / 2, H / 2 - 60, "Renora", rgb(235, 245, 255));
    draw_text_c(W / 2, H / 2 - 36, "混沌 · 自研操作系统", rgb(170, 205, 235));
}
static const char *dock_labels[] = {"终端", "文件", "设置", "关于", "电源", "浏览器"};
static int dock_x0, dock_y, dock_w, dock_iw = 76;
static void draw_dock(void) {
    int n = 6, iw = H >= 1000 ? 88 : (H <= 700 ? 64 : 76); dock_iw = iw;
    dock_w = n * iw + 24; dock_x0 = (W - dock_w) / 2; dock_y = H - 92;
    rrect(dock_x0, dock_y, dock_w, 76, 20, rgb(18, 28, 44), 185);
    rrect(dock_x0, dock_y, dock_w, 2, 1, rgb(160, 210, 255), 90);
    for (int i = 0; i < n; i++) {
        int cx = dock_x0 + 12 + i * iw + iw / 2;
        int hover = mx >= cx - 34 && mx < cx + 34 && my >= dock_y && my < dock_y + 76;
        if (hover) rrect(cx - 34, dock_y + 6, 68, 64, 16, rgb(255, 255, 255), 36);
        uint32_t cols[] = {rgb(30, 160, 110), rgb(240, 180, 60), rgb(150, 110, 220), rgb(80, 140, 240), rgb(230, 90, 90), rgb(40, 170, 200)};
        rrect(cx - 20, dock_y + 10, 40, 36, 10, cols[i], 235);
        if (i == 0) draw_text_c(cx, dock_y + 20, ">_", rgb(255, 255, 255));
        if (i == 1) { recta(cx - 13, dock_y + 22, 26, 16, rgb(255, 255, 255), 220); }
        if (i == 2) { circle(cx, dock_y + 28, 11, rgb(255, 255, 255), 230); circle(cx, dock_y + 28, 5, cols[i], 255); }
        if (i == 3) draw_text_c(cx, dock_y + 20, "R", rgb(255, 255, 255));
        if (i == 4) { circle(cx, dock_y + 28, 10, rgb(255, 255, 255), 230); circle(cx, dock_y + 28, 6, cols[i], 255); recta(cx - 2, dock_y + 15, 4, 12, rgb(255, 255, 255), 255); }
        if (i == 5) { circle(cx, dock_y + 28, 12, rgb(255, 255, 255), 230); circle(cx, dock_y + 28, 9, cols[i], 255); recta(cx - 9, dock_y + 27, 18, 2, rgb(255, 255, 255), 220); }
        if (cfg_dock_labels) draw_text_c(cx, dock_y + 52, dock_labels[i], rgb(225, 238, 250));
    }
}
static void draw_topbar(void) {
    recta(0, 0, W, 30, rgb(10, 18, 32), 200);
    draw_text(14, 7, "Renora · 混沌", rgb(235, 245, 255));
    char buf[128];
    time_t t = time(NULL); struct tm *tm = localtime(&t);
    if (cfg_seconds) {
        if (net_ip[0]) snprintf(buf, sizeof(buf), "%s   %02d:%02d:%02d", net_ip, tm->tm_hour, tm->tm_min, tm->tm_sec);
        else snprintf(buf, sizeof(buf), "未联网   %02d:%02d:%02d", tm->tm_hour, tm->tm_min, tm->tm_sec);
    } else {
        if (net_ip[0]) snprintf(buf, sizeof(buf), "%s   %02d:%02d", net_ip, tm->tm_hour, tm->tm_min);
        else snprintf(buf, sizeof(buf), "未联网   %02d:%02d", tm->tm_hour, tm->tm_min);
    }
    draw_text(W - text_w(buf) - 14, 7, buf, rgb(200, 225, 248));
}

/* ---------- 自建浏览器: wget 抓取 + HTML 文本渲染 + 链接 ---------- */
static char br_url[512] = "https://example.com";
static char br_status[128] = "输入网址回车打开, 上下键滚动";
static char br_hist[32][512]; static int br_nhist = 0, br_hist_pos = -1;
static char *br_lines[2000]; static int br_nlines = 0, br_scroll = 0;
static int br_wrap = 700;
static char br_links[64][512]; static int br_nlinks = 0;
static void br_clear(void) {
    for (int i = 0; i < br_nlines; i++) free(br_lines[i]);
    br_nlines = 0; br_nlinks = 0; br_scroll = 0;
}
static void br_add_line(const char *t) {
    if (br_nlines >= 2000) return;
    /* 按显示宽度折行 (ASCII 8px, 汉字 16px, 窗宽约 760) */
    char buf[512]; int bi = 0, width = 0;
    const char *p = t;
    while (*p) {
        const char *save = p;
        uint32_t cp = utf8_next(&p);
        int adv = cp < 128 ? 10 : 16;
        if (width + adv > br_wrap && bi > 0) {
            buf[bi] = 0; br_lines[br_nlines++] = strdup(buf);
            if (br_nlines >= 2000) return;
            bi = 0; width = 0;
        }
        while (save < p && bi < 500) buf[bi++] = *save++;
        width += adv;
    }
    buf[bi] = 0;
    if (bi > 0 || br_nlines == 0) br_lines[br_nlines++] = strdup(buf);
}
static void br_parse(char *html) {
    br_clear();
    char text[65536]; int ti = 0;
    int in_script = 0, in_style = 0;
    for (char *p = html; *p && ti < 65000; ) {
        if (*p == '<') {
            char *gt = strchr(p, '>');
            if (!gt) break;
            char tag[512]; int tl = gt - p - 1; if (tl > 500) tl = 500;
            memcpy(tag, p + 1, tl); tag[tl] = 0;
            for (int i = 0; tag[i]; i++) if (tag[i] >= 'A' && tag[i] <= 'Z') tag[i] += 32;
            if (strncmp(tag, "script", 6) == 0) in_script = 1;
            else if (strncmp(tag, "/script", 7) == 0) in_script = 0;
            else if (strncmp(tag, "style", 5) == 0) in_style = 1;
            else if (strncmp(tag, "/style", 6) == 0) in_style = 0;
            else if (!in_script && !in_style) {
                if (tag[0] == 'a' && (tag[1] == ' ' || tag[1] == '\t')) {
                    char *h = strstr(tag, "href=\"");
                    if (h && br_nlinks < 64) {
                        h += 6; char *q = strchr(h, '"');
                        if (q && q - h < 500) {
                            memcpy(br_links[br_nlinks], h, q - h);
                            br_links[br_nlinks][q - h] = 0;
                            char mark[16]; snprintf(mark, sizeof(mark), "[%d] ", br_nlinks + 1);
                            for (int i = 0; mark[i] && ti < 65000; i++) text[ti++] = mark[i];
                            br_nlinks++;
                        }
                    }
                }
                const char *blocks[] = {"p", "/p", "div", "/div", "br", "li", "/li",
                    "h1", "/h1", "h2", "/h2", "h3", "/h3", "tr", "/tr", "title", "/title", NULL};
                for (int i = 0; blocks[i]; i++) {
                    int bl = strlen(blocks[i]);
                    if (strncmp(tag, blocks[i], bl) == 0 &&
                        (tag[bl] == 0 || tag[bl] == ' ' || tag[bl] == '/')) {
                        if (ti > 0 && text[ti - 1] != '\n') text[ti++] = '\n';
                        break;
                    }
                }
            }
            p = gt + 1;
        } else if (!in_script && !in_style) {
            if (strncmp(p, "&amp;", 5) == 0) { text[ti++] = '&'; p += 5; }
            else if (strncmp(p, "&lt;", 4) == 0) { text[ti++] = '<'; p += 4; }
            else if (strncmp(p, "&gt;", 4) == 0) { text[ti++] = '>'; p += 4; }
            else if (strncmp(p, "&quot;", 6) == 0) { text[ti++] = '"'; p += 6; }
            else if (strncmp(p, "&nbsp;", 6) == 0) { text[ti++] = ' '; p += 6; }
            else if (strncmp(p, "&#39;", 5) == 0) { text[ti++] = '\''; p += 5; }
            else text[ti++] = *p++;
        } else p++;
    }
    text[ti] = 0;
    /* 按行切分, 压空白 */
    char *save = NULL;
    for (char *line = strtok_r(text, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        char clean[1024]; int ci = 0, last_space = 1;
        for (int i = 0; line[i] && ci < 1000; i++) {
            char c = line[i];
            if (c == ' ' || c == '\t' || c == '\r') {
                if (!last_space) clean[ci++] = ' ';
                last_space = 1;
            } else { clean[ci++] = c; last_space = 0; }
        }
        while (ci > 0 && clean[ci - 1] == ' ') ci--;
        clean[ci] = 0;
        if (ci > 0) br_add_line(clean);
    }
    if (br_nlines == 0) br_add_line("(页面无文本内容)");
}
static int br_no_hist = 0;
static void br_fetch(const char *url) {
    char full[600];
    if (strncmp(url, "http://", 7) == 0 || strncmp(url, "https://", 8) == 0)
        snprintf(full, sizeof(full), "%s", url);
    else if (url[0] == '/') {
        /* 相对链接: 拼当前域名 */
        char host[256] = "";
        const char *h = strstr(br_url, "://");
        if (h) { h += 3; const char *sl = strchr(h, '/');
                 int hl = sl ? sl - h : (int)strlen(h);
                 if (hl > 250) hl = 250;
                 memcpy(host, h, hl); host[hl] = 0; }
        snprintf(full, sizeof(full), "https://%s%s", host, url);
    } else if (!strchr(url, '.')) {
        char q[400]; int qi = 0;
        for (int i = 0; url[i] && qi < 390; i++)
            q[qi++] = url[i] == ' ' ? '+' : url[i];
        q[qi] = 0;
        snprintf(full, sizeof(full), "https://www.bing.com/search?q=%s", q);
    } else snprintf(full, sizeof(full), "https://%s", url);
    snprintf(br_url, sizeof(br_url), "%s", full);
    if (!br_no_hist && (br_hist_pos < 0 || strcmp(br_hist[br_hist_pos], full) != 0)) {
        if (br_nhist < 32) { snprintf(br_hist[br_nhist], 512, "%s", full); br_hist_pos = br_nhist++; }
    }
    br_no_hist = 0;
    snprintf(br_status, sizeof(br_status), "加载中 %s", full);
    char cmd[1400];
    snprintf(cmd, sizeof(cmd),
             "wget -q -T 15 -O /tmp/renora-page.html '%s' 2>/tmp/renora-page.err; echo $?",
             full);
    FILE *pp = popen(cmd, "r");
    char rcbuf[32] = ""; if (pp) { if (!fgets(rcbuf, sizeof(rcbuf), pp)) rcbuf[0] = 0; pclose(pp); }
    FILE *f = fopen("/tmp/renora-page.html", "rb");
    if (!f) {
        br_clear(); br_add_line("加载失败: 抓不到页面");
        br_add_line("检查网络, 或换 http:// 地址再试");
        snprintf(br_status, sizeof(br_status), "失败 rc=%s", rcbuf);
        return;
    }
    fseek(f, 0, SEEK_END); long sz = ftell(f); fseek(f, 0, SEEK_SET);
    if (sz > 2000000) sz = 2000000;
    char *html = malloc(sz + 1);
    size_t rd = fread(html, 1, sz, f); html[rd] = 0; fclose(f);
    br_parse(html);
    free(html);
    snprintf(br_status, sizeof(br_status), "%ld 字节 %d 行 %d 链接", sz, br_nlines, br_nlinks);
}

static void draw_win(Win *w, int focused) {
    /* 阴影 + 玻璃窗体 */
    rrect(w->x + 6, w->y + 10, w->w, w->h, 14, rgb(0, 0, 0), 90);
    rrect(w->x, w->y, w->w, w->h, 14, focused ? rgb(24, 34, 52) : rgb(20, 28, 42), 242);
    rrect(w->x, w->y, w->w, 34, 14, rgb(255, 255, 255), focused ? 30 : 16);
    recta(w->x, w->y + 20, w->w, 14, rgb(255, 255, 255), focused ? 30 : 16);
    circle(w->x + 20, w->y + 17, 7, rgb(238, 96, 90), 255);
    draw_text(w->x + 38, w->y + 9, w->title, rgb(235, 245, 255));
    int bx = w->x + 12, by = w->y + 42, bw = w->w - 24, bh = w->h - 54;
    if (w->type == WIN_TERM) {
        rrect(bx, by, bw, bh, 8, rgb(8, 12, 20), 255);
        for (int r = 0; r < TERM_ROWS; r++)
            for (int c = 0; c < TERM_COLS; c++) {
                uint32_t cp = w->grid[r][c];
                if (cp) draw_char(bx + 8 + c * 10, by + 6 + r * 17, cp, rgb(205, 235, 215));
            }
        if (focused && (time(NULL) % 2 == 0))
            recta(bx + 8 + w->cx * 10, by + 6 + w->cy * 17 + 14, 9, 2, rgb(120, 255, 170), 255);
    } else if (w->type == WIN_ABOUT) {
        struct utsname un; uname(&un);
        char lines[8][128];
        snprintf(lines[0], 128, "Renora · 混沌 v%s", RENORA_VERSION);
        snprintf(lines[1], 128, "内核: %s %s", un.sysname, un.release);
        snprintf(lines[2], 128, "架构: %s", un.machine);
        snprintf(lines[3], 128, "模式: %s", access("/.renora-installed", F_OK) == 0 ? "已安装" : "Live");
        snprintf(lines[4], 128, "网络: %s", net_ip[0] ? net_ip : "未获取地址");
        snprintf(lines[5], 128, "桌面: 自研帧缓冲桌面 (fb0 + evdev)");
        snprintf(lines[6], 128, "自研操作系统");
        snprintf(lines[7], 128, "桌面/浏览器/终端全自研。");
        for (int i = 0; i < 8; i++) draw_text(bx + 16, by + 14 + i * 26, lines[i], rgb(220, 235, 250));
    } else if (w->type == WIN_FILES) {
        DIR *d = opendir("/");
        struct dirent *e; int row = 0;
        draw_text(bx + 16, by + 8, "/", rgb(160, 205, 245));
        if (d) {
            while ((e = readdir(d)) && row < 16) {
                if (e->d_name[0] == '.') continue;
                char p[300]; snprintf(p, sizeof(p), "/%s", e->d_name);
                struct stat st; stat(p, &st);
                circle(bx + 24, by + 40 + row * 24, 6, S_ISDIR(st.st_mode) ? rgb(240, 180, 60) : rgb(140, 180, 230), 255);
                draw_text(bx + 40, by + 32 + row * 24, e->d_name, rgb(225, 238, 250));
                row++;
            }
            closedir(d);
        }
    } else if (w->type == WIN_SETTINGS) {
        char rows[7][128];
        struct utsname un; uname(&un);
        snprintf(rows[0], 128, "壁纸主题: %s  (点这里换)", theme_names[cfg_theme]);
        snprintf(rows[1], 128, "顶栏秒针: %s", cfg_seconds ? "开" : "关");
        snprintf(rows[2], 128, "Dock 标签: %s", cfg_dock_labels ? "显示" : "隐藏");
        snprintf(rows[3], 128, "开机菜单: %d 秒后自动进桌面 (点加5秒)", cfg_boot_secs);
        snprintf(rows[4], 128, "网络: %s", net_ip[0] ? net_ip : "未获取地址");
        snprintf(rows[5], 128, "显示: %dx%d  内核: %s", W, H, un.release);
        snprintf(rows[6], 128, "模式: %s  设置存 /root/.renora-desktop.conf",
                 access("/.renora-installed", F_OK) == 0 ? "已安装" : "Live(重启不保留)");
        for (int i = 0; i < 7; i++) {
            int oy = by + 10 + i * 46;
            int hover = i < 4 && mx >= bx + 14 && mx < bx + bw - 14 && my >= oy && my < oy + 38;
            rrect(bx + 14, oy, bw - 28, 38, 10, rgb(255, 255, 255), hover ? 46 : (i < 4 ? 24 : 10));
            draw_text(bx + 30, oy + 11, rows[i], rgb(228, 240, 252));
        }
    } else if (w->type == WIN_BROWSER) {
        rrect(bx + 10, by + 8, bw - 20, 34, 10, rgb(255, 255, 255), 30);
        draw_text(bx + 22, by + 17, br_url, rgb(235, 245, 255));
        if (focused && (time(NULL) % 2 == 0))
            recta(bx + 24 + text_w(br_url), by + 17, 2, 16, rgb(120, 255, 170), 255);
        const char *tools[] = {"后退", "前进", "主页", "刷新"};
        for (int i = 0; i < 4; i++) {
            int tx = bx + 10 + i * 86;
            int hov = mx >= tx && mx < tx + 78 && my >= by + 46 && my < by + 72;
            rrect(tx, by + 46, 78, 26, 8, rgb(255,255,255), hov ? 52 : 26);
            draw_text_c(tx + 39, by + 51, tools[i], rgb(230, 242, 252));
        }
        draw_text(bx + 360, by + 51, br_status, rgb(150, 190, 225));
        rrect(bx + 10, by + 78, bw - 20, bh - 88, 8, rgb(10, 16, 28), 255);
        int rows = (bh - 100) / 22;
        for (int r = 0; r < rows; r++) {
            int li = br_scroll + r;
            if (li >= br_nlines) break;
            int is_link = br_lines[li][0] == '[';
            draw_text(bx + 24, by + 88 + r * 22, br_lines[li],
                      is_link ? rgb(120, 200, 255) : rgb(222, 236, 250));
        }
    } else if (w->type == WIN_POWER) {
        const char *opts[] = {"关机", "重启", "退出到控制台"};
        for (int i = 0; i < 3; i++) {
            int oy = by + 16 + i * 52;
            int hover = mx >= bx + 20 && mx < bx + bw - 20 && my >= oy && my < oy + 42;
            rrect(bx + 20, oy, bw - 40, 42, 12, rgb(255, 255, 255), hover ? 52 : 26);
            draw_text_c(w->x + w->w / 2, oy + 13, opts[i], rgb(235, 245, 255));
        }
    }
}
static void draw_cursor(void) {
    for (int j = 0; j < 18; j++) {
        int wdt = j < 12 ? j * 2 / 3 + 2 : 10 - (j - 12);
        for (int i = 0; i < wdt; i++) {
            uint32_t c = (i == 0 || j == 17) ? rgb(20, 30, 45) : rgb(255, 255, 255);
            px(mx + i, my + j, c);
        }
    }
}
static const char *start_items[] = {"终端", "文件", "设置", "关于 Renora", "电源", "浏览器"};
static void draw_start_menu(void) {
    int mw = 260, mh = 6 * 48 + 64, x = 12, y = 38;
    rrect(x + 5, y + 8, mw, mh, 16, rgb(0, 0, 0), 90);
    rrect(x, y, mw, mh, 16, rgb(22, 32, 50), 246);
    draw_text(x + 20, y + 14, "Renora · 混沌", rgb(235, 245, 255));
    char sub[96];
    snprintf(sub, sizeof(sub), "v%s  %s", RENORA_VERSION, net_ip[0] ? net_ip : "未联网");
    draw_text(x + 20, y + 36, sub, rgb(160, 195, 230));
    for (int i = 0; i < 5; i++) {
        int oy = y + 60 + i * 48;
        int hover = mx >= x + 10 && mx < x + mw - 10 && my >= oy && my < oy + 42;
        if (hover) rrect(x + 10, oy, mw - 20, 42, 10, rgb(255, 255, 255), 40);
        uint32_t cols[] = {rgb(30, 160, 110), rgb(240, 180, 60), rgb(150, 110, 220), rgb(80, 140, 240), rgb(230, 90, 90), rgb(40, 170, 200)};
        rrect(x + 20, oy + 6, 30, 30, 8, cols[i], 235);
        draw_text(x + 64, oy + 13, start_items[i], rgb(232, 242, 252));
    }
}
static const char *boot_items[] = {"进入桌面", "控制台 (shell)", "安装到硬盘", "重启", "关机"};
static void draw_boot_menu(void) {
    draw_wallpaper();
    int mw = 420, mh = 5 * 56 + 130, x = (W - mw) / 2, y = (H - mh) / 2;
    rrect(x + 6, y + 10, mw, mh, 18, rgb(0, 0, 0), 90);
    rrect(x, y, mw, mh, 18, rgb(20, 30, 48), 246);
    draw_text_c(W / 2, y + 22, "Renora · 混沌", rgb(238, 246, 255));
    char sub[128];
    long left = (long)(boot_deadline - time(NULL));
    if (left < 0) left = 0;
    snprintf(sub, sizeof(sub), "开机菜单  v%s  %s  %ld 秒后自动进入桌面",
             RENORA_VERSION, net_ip[0] ? net_ip : "未联网", left);
    draw_text_c(W / 2, y + 48, sub, rgb(165, 200, 235));
    for (int i = 0; i < 5; i++) {
        int oy = y + 86 + i * 56;
        int hover = mx >= x + 24 && mx < x + mw - 24 && my >= oy && my < oy + 46;
        if (i == boot_sel || hover)
            rrect(x + 24, oy, mw - 48, 46, 12, rgb(70, 140, 230), i == boot_sel ? 200 : 110);
        else
            rrect(x + 24, oy, mw - 48, 46, 12, rgb(255, 255, 255), 22);
        draw_text_c(W / 2, oy + 15, boot_items[i], rgb(238, 246, 255));
    }
    draw_text_c(W / 2, y + mh - 34, "上下键选择  回车确认  也可点鼠标", rgb(150, 185, 220));
}
static void render(void) {
    if (boot_menu) { draw_boot_menu(); draw_cursor(); return; }
    draw_wallpaper();
    for (int i = 0; i < MAXWIN; i++)
        if (wins[i].used && i != focus_win) draw_win(&wins[i], 0);
    if (focus_win >= 0 && wins[focus_win].used) draw_win(&wins[focus_win], 1);
    draw_topbar();
    draw_dock();
    if (start_menu_open) draw_start_menu();
    draw_cursor();
}
static void present(void) {
    if (shot_mode || !fbmem) return;
    for (int y = 0; y < H; y++) {
        uint8_t *dst = fbmem + y * fb_stride;
        if (fb_bpp == 32) memcpy(dst, canvas + y * W, W * 4);
        else if (fb_bpp == 16) {
            uint16_t *d = (uint16_t *)dst;
            for (int x = 0; x < W; x++) {
                uint32_t c = canvas[y * W + x];
                d[x] = (((c >> 19) & 31) << 11) | (((c >> 10) & 63) << 5) | ((c >> 3) & 31);
            }
        }
    }
}

/* ---------- 输入 ---------- */
static int ev_fds[16], ev_is_mouse[16], ev_is_kbd[16], ev_abs[16];
static int abs_minx, abs_maxx, abs_miny, abs_maxy;
static int shift_down = 0;
static const char keymap[] = /* evdev keycode -> char (无 shift) */
    "\0\0" "1234567890-=" "\0\0" "qwertyuiop[]" "\0\0" "asdfghjkl;'`" "\0" "\\"
    "zxcvbnm,./" "\0\0\0" " ";
static const char keymap_shift[] =
    "\0\0" "!@#$%^&*()_+" "\0\0" "QWERTYUIOP{}" "\0\0" "ASDFGHJKL:\"~" "\0" "|"
    "ZXCVBNM<>?" "\0\0\0" " ";

static void boot_choose(int i) {
    boot_menu = 0;
    if (i == 0) return;
    if (i == 1) { running = 0; return; }
    if (i == 2) {
        Win *w = open_win(WIN_TERM, "终端", 760, 500);
        if (w && w->pty >= 0) { ssize_t r = write(w->pty, "install\n", 8); (void)r; }
        return;
    }
    sync();
    execl(i == 3 ? "/bin/reboot" : "/bin/poweroff", i == 3 ? "reboot" : "poweroff", "-f", NULL);
}
static void open_app(int idx) {
    start_menu_open = 0;
    if (idx == 0) open_win(WIN_TERM, "终端", 760, 500);
    else if (idx == 1) open_win(WIN_FILES, "文件", 460, 470);
    else if (idx == 2) open_win(WIN_SETTINGS, "设置", 560, 420);
    else if (idx == 3) open_win(WIN_ABOUT, "关于 Renora", 500, 300);
    else if (idx == 4) open_win(WIN_POWER, "电源", 360, 250);
    else if (idx == 5) {
        int bw2 = W * 82 / 100; if (bw2 > 1080) bw2 = 1080;
        int bh2 = H * 78 / 100; if (bh2 > 720) bh2 = 720;
        Win *bw = open_win(WIN_BROWSER, "浏览器 · 自建", bw2, bh2);
        if (bw) br_wrap = bw->w - 90;
        if (br_nlines == 0) br_fetch(br_url);
    }
}
static void on_click(int x, int y) {
    if (boot_menu) {
        int mw = 420, mh = 5 * 56 + 130, bx0 = (W - mw) / 2, by0 = (H - mh) / 2;
        for (int i = 0; i < 5; i++) {
            int oy = by0 + 86 + i * 56;
            if (x >= bx0 + 24 && x < bx0 + mw - 24 && y >= oy && y < oy + 46) { boot_choose(i); return; }
        }
        return;
    }
    /* 顶栏左: 开始菜单 */
    if (y < 30 && x < 190) { start_menu_open = !start_menu_open; return; }
    if (start_menu_open) {
        int mw = 260, mh = 6 * 48 + 64, sx = 12, sy = 38;
        if (x >= sx && x < sx + mw && y >= sy && y < sy + mh) {
            for (int i = 0; i < 6; i++) {
                int oy = sy + 60 + i * 48;
                if (y >= oy && y < oy + 42) { open_app(i); return; }
            }
            return;
        }
        start_menu_open = 0;
    }
    /* Dock */
    if (y >= dock_y && y < dock_y + 76 && x >= dock_x0 && x < dock_x0 + dock_w) {
        int idx = (x - dock_x0 - 12) / dock_iw;
        if (idx >= 0 && idx < 6) open_app(idx);
        return;
    }
    /* 窗口: 焦点窗优先 */
    int order[MAXWIN], n = 0;
    if (focus_win >= 0) order[n++] = focus_win;
    for (int i = MAXWIN - 1; i >= 0; i--) if (i != focus_win) order[n++] = i;
    for (int k = 0; k < n; k++) {
        int i = order[k]; Win *w = &wins[i];
        if (!w->used) continue;
        if (x < w->x || x >= w->x + w->w || y < w->y || y >= w->y + w->h) continue;
        focus_win = i;
        int dx = x - (w->x + 20), dy = y - (w->y + 17);
        if (dx * dx + dy * dy <= 100) { close_win(i); return; }
        if (y < w->y + 34) { drag_win = i; drag_dx = x - w->x; drag_dy = y - w->y; return; }
        if (w->type == WIN_SETTINGS) {
            int bx = w->x + 12, by = w->y + 42, bw = w->w - 24;
            for (int o = 0; o < 4; o++) {
                int oy = by + 10 + o * 46;
                if (x >= bx + 14 && x < bx + bw - 14 && y >= oy && y < oy + 38) {
                    if (o == 0) cfg_theme = (cfg_theme + 1) % 3;
                    else if (o == 1) cfg_seconds = !cfg_seconds;
                    else if (o == 2) cfg_dock_labels = !cfg_dock_labels;
                    else cfg_boot_secs = cfg_boot_secs >= 30 ? 0 : cfg_boot_secs + 5;
                    cfg_save();
                }
            }
        }
        if (w->type == WIN_BROWSER) {
            int bx = w->x + 12, by = w->y + 42;
            if (y >= by + 46 && y < by + 72) {
                int ti = (x - (bx + 10)) / 86;
                if (ti == 0 && br_hist_pos > 0) { br_no_hist = 1; br_fetch(br_hist[--br_hist_pos]); }
                else if (ti == 1 && br_hist_pos < br_nhist - 1) { br_no_hist = 1; br_fetch(br_hist[++br_hist_pos]); }
                else if (ti == 2) br_fetch("https://example.com");
                else if (ti == 3) { br_no_hist = 1; br_fetch(br_url); }
                return;
            }
            int row = (y - (by + 88)) / 22;
            int li = br_scroll + row;
            if (row >= 0 && li >= 0 && li < br_nlines && br_lines[li][0] == '[') {
                int n = atoi(br_lines[li] + 1);
                if (n >= 1 && n <= br_nlinks) br_fetch(br_links[n - 1]);
            }
        }
        if (w->type == WIN_POWER) {
            int bx = w->x + 12, by = w->y + 42, bw = w->w - 24;
            for (int o = 0; o < 3; o++) {
                int oy = by + 16 + o * 52;
                if (x >= bx + 20 && x < bx + bw - 20 && y >= oy && y < oy + 42) {
                    if (o == 0) { sync(); execl("/bin/poweroff", "poweroff", "-f", NULL); }
                    if (o == 1) { sync(); execl("/bin/reboot", "reboot", "-f", NULL); }
                    running = 0;
                }
            }
        }
        return;
    }
}
static void handle_key(int code, int value) {
    if (code == KEY_LEFTSHIFT || code == KEY_RIGHTSHIFT) { shift_down = value != 0; return; }
    if (value != 1 && value != 2) return;
    if (boot_menu) {
        if (code == KEY_UP) boot_sel = (boot_sel + 4) % 5;
        else if (code == KEY_DOWN) boot_sel = (boot_sel + 1) % 5;
        else if (code == KEY_ENTER) boot_choose(boot_sel);
        else if (code == KEY_ESC) boot_menu = 0;
        return;
    }
    if (code == KEY_F1) { start_menu_open = !start_menu_open; return; }
    if (code == KEY_F2) { open_app(2); return; }
    if (code == KEY_F3) { open_app(5); return; }
    if (focus_win >= 0 && wins[focus_win].used && wins[focus_win].type == WIN_BROWSER) {
        if (code == KEY_ENTER) br_fetch(br_url);
        else if (code == KEY_BACKSPACE) {
            int l = strlen(br_url); if (l > 0) br_url[l - 1] = 0;
        }
        else if (code == KEY_UP) { br_scroll -= 3; if (br_scroll < 0) br_scroll = 0; }
        else if (code == KEY_DOWN) {
            br_scroll += 3;
            if (br_scroll > br_nlines - 1) br_scroll = br_nlines > 0 ? br_nlines - 1 : 0;
        }
        else if (code < (int)(sizeof(keymap) - 1)) {
            char c = shift_down ? keymap_shift[code] : keymap[code];
            int l = strlen(br_url);
            if (c && l < 500) { br_url[l] = c; br_url[l + 1] = 0; }
        }
        return;
    }
    if (focus_win < 0 || !wins[focus_win].used || wins[focus_win].type != WIN_TERM) return;
    int fd = wins[focus_win].pty;
    if (fd < 0) return;
    char buf[8]; int n = 0;
    if (code == KEY_ENTER) buf[n++] = '\n';
    else if (code == KEY_BACKSPACE) buf[n++] = 0x7F;
    else if (code == KEY_TAB) buf[n++] = '\t';
    else if (code == KEY_ESC) buf[n++] = 0x1B;
    else if (code == KEY_UP) { memcpy(buf, "\033[A", 3); n = 3; }
    else if (code == KEY_DOWN) { memcpy(buf, "\033[B", 3); n = 3; }
    else if (code == KEY_LEFT) { memcpy(buf, "\033[D", 3); n = 3; }
    else if (code == KEY_RIGHT) { memcpy(buf, "\033[C", 3); n = 3; }
    else if (code < (int)(sizeof(keymap) - 1)) {
        char c = shift_down ? keymap_shift[code] : keymap[code];
        if (c) buf[n++] = c;
    }
    if (n) { ssize_t r = write(fd, buf, n); (void)r; }
}
static void scan_input(void) {
    for (int i = 0; i < 16; i++) {
        if (ev_fds[i] >= 0) continue;
        char path[64]; snprintf(path, sizeof(path), "/dev/input/event%d", i);
        int fd = open(path, O_RDONLY | O_NONBLOCK);
        if (fd < 0) continue;
        unsigned long bits[(EV_MAX + 63) / 64] = {0};
        ioctl(fd, EVIOCGBIT(0, sizeof(bits)), bits);
        int has_rel = (bits[EV_REL / 64] >> (EV_REL % 64)) & 1;
        int has_abs = (bits[EV_ABS / 64] >> (EV_ABS % 64)) & 1;
        int has_key = (bits[EV_KEY / 64] >> (EV_KEY % 64)) & 1;
        unsigned long kbits[(KEY_MAX + 63) / 64] = {0};
        if (has_key) ioctl(fd, EVIOCGBIT(EV_KEY, sizeof(kbits)), kbits);
        int has_a = (kbits[KEY_A / 64] >> (KEY_A % 64)) & 1;
        int has_btn = ((kbits[BTN_LEFT / 64] >> (BTN_LEFT % 64)) & 1) || ((kbits[BTN_TOUCH / 64] >> (BTN_TOUCH % 64)) & 1);
        ev_is_mouse[i] = (has_rel || has_abs) && has_btn;
        ev_is_kbd[i] = has_key && has_a;
        ev_abs[i] = has_abs;
        if (ev_abs[i]) {
            struct input_absinfo ax, ay;
            if (ioctl(fd, EVIOCGABS(ABS_X), &ax) == 0) { abs_minx = ax.minimum; abs_maxx = ax.maximum; }
            if (ioctl(fd, EVIOCGABS(ABS_Y), &ay) == 0) { abs_miny = ay.minimum; abs_maxy = ay.maximum; }
        }
        if (ev_is_mouse[i] || ev_is_kbd[i]) {
            ev_fds[i] = fd;
        } else close(fd);
    }
}
static void read_net_ip(void) {
    FILE *f = fopen("/run/renora-net.env", "r");
    if (!f) return;
    char line[128];
    while (fgets(line, sizeof(line), f))
        if (strncmp(line, "ip=", 3) == 0) {
            snprintf(net_ip, sizeof(net_ip), "%s", line + 3);
            net_ip[strcspn(net_ip, "\n")] = 0;
        }
    fclose(f);
}

int main(int argc, char **argv) {
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0) {
            printf("Renora Desktop v%s - 自研帧缓冲图形桌面\n"
                   "用法: renora-desktop [--json] [--version] [--shot <file.ppm>]\n"
                   "  无参数: 启动桌面 (fb0 + evdev), 电源菜单可退出到控制台\n", RENORA_VERSION);
            return 0;
        }
        if (strcmp(argv[i], "--version") == 0) { printf("Renora Desktop v%s\n", RENORA_VERSION); return 0; }
        if (strcmp(argv[i], "--json") == 0) {
            read_net_ip();
            cfg_load();
            printf("{\"name\":\"Renora Desktop\",\"version\":\"%s\",\"mode\":\"%s\",\"ip\":\"%s\",\"theme\":%d,\"boot_secs\":%d}\n",
                   RENORA_VERSION, access("/.renora-installed", F_OK) == 0 ? "installed" : "live", net_ip, cfg_theme, cfg_boot_secs);
            return 0;
        }
        if (strcmp(argv[i], "--shot") == 0 && i + 1 < argc) {
            shot_mode = 1;
            const char *sw = getenv("RENORA_SHOT_W"), *sh = getenv("RENORA_SHOT_H");
            if (sw) W = atoi(sw);
            if (sh) H = atoi(sh);
            canvas = calloc(W * H, 4);
            load_font("/usr/share/consolefonts/renora-cjk-full.psf");
            if (!glyphs) load_font("src/renora-cjk-full.psf");
            read_net_ip();
            open_win(WIN_TERM, "终端", 760, 500);
            if (wins[focus_win].pty >= 0) {
                const char *demo = "Renora Linux v" RENORA_VERSION "\nrenora:~# uname -a\nLinux renora 6.12.20-renora aarch64\nrenora:~# ";
                term_feed(&wins[focus_win], demo, strlen(demo));
            }
            const char *variant = getenv("RENORA_SHOT");
            if (variant && strcmp(variant, "boot") == 0) { boot_menu = 1; boot_deadline = time(NULL) + 5; }
            else if (variant && strcmp(variant, "settings") == 0) open_win(WIN_SETTINGS, "设置", 560, 420);
            else if (variant && strcmp(variant, "start") == 0) start_menu_open = 1;
            else if (variant && strcmp(variant, "browser") == 0) {
                int bw2 = W * 82 / 100; if (bw2 > 1080) bw2 = 1080;
                int bh2 = H * 78 / 100; if (bh2 > 720) bh2 = 720;
                Win *bw = open_win(WIN_BROWSER, "浏览器 · 自建", bw2, bh2);
                if (bw) br_wrap = bw->w - 90;
                br_fetch(br_url);
            }
            render();
            FILE *o = fopen(argv[i + 1], "wb");
            if (!o) return 1;
            fprintf(o, "P6\n%d %d\n255\n", W, H);
            for (int p = 0; p < W * H; p++) {
                uint8_t rgb3[3] = {(canvas[p] >> 16) & 255, (canvas[p] >> 8) & 255, canvas[p] & 255};
                fwrite(rgb3, 1, 3, o);
            }
            fclose(o);
            printf("shot %s %dx%d\n", argv[i + 1], W, H);
            return 0;
        }
    }

    load_font("/usr/share/consolefonts/renora-cjk-full.psf");
    if (!glyphs) load_font("/usr/share/consolefonts/renora-cjk.psf");
    read_net_ip();
    cfg_load();

    int fb = open("/dev/fb0", O_RDWR);
    if (fb < 0) { fprintf(stderr, "renora-desktop: 无 /dev/fb0: %s\n", strerror(errno)); return 1; }
    struct fb_var_screeninfo var; struct fb_fix_screeninfo fix;
    ioctl(fb, FBIOGET_VSCREENINFO, &var);
    ioctl(fb, FBIOGET_FSCREENINFO, &fix);
    W = var.xres; H = var.yres; fb_bpp = var.bits_per_pixel; fb_stride = fix.line_length;
    fbmem = mmap(NULL, fix.smem_len, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
    if (fbmem == MAP_FAILED) { fprintf(stderr, "renora-desktop: mmap fb 失败\n"); return 1; }
    canvas = calloc(W * H, 4);
    mx = W / 2; my = H / 2;

    /* 占住 tty1 图形模式, 防控制台文字刷屏 */
    int tty = open("/dev/tty1", O_RDWR);
    if (tty >= 0) ioctl(tty, KDSETMODE, KD_GRAPHICS);

    for (int i = 0; i < 16; i++) ev_fds[i] = -1;
    scan_input();
    open_win(WIN_TERM, "终端", 760, 500);
    if (cfg_boot_secs > 0) { boot_menu = 1; boot_deadline = time(NULL) + cfg_boot_secs; }

    int last_sec = -1;
    time_t last_scan = 0;
    while (running) {
        if (time(NULL) - last_scan >= 2) { scan_input(); last_scan = time(NULL); }
        if (boot_menu && time(NULL) >= boot_deadline) boot_menu = 0;
        struct pollfd pfds[24]; int np = 0;
        int map_kind[24], map_idx[24];
        for (int i = 0; i < 16; i++) if (ev_fds[i] >= 0) {
            pfds[np].fd = ev_fds[i]; pfds[np].events = POLLIN;
            map_kind[np] = 0; map_idx[np] = i; np++;
        }
        for (int i = 0; i < MAXWIN; i++) if (wins[i].used && wins[i].pty >= 0) {
            pfds[np].fd = wins[i].pty; pfds[np].events = POLLIN;
            map_kind[np] = 1; map_idx[np] = i; np++;
        }
        int r = poll(pfds, np, 50);
        if (r > 0) for (int k = 0; k < np; k++) {
            if (!(pfds[k].revents & POLLIN)) continue;
            if (map_kind[k] == 1) {
                char buf[4096];
                int n = read(pfds[k].fd, buf, sizeof(buf));
                if (n > 0) term_feed(&wins[map_idx[k]], buf, n);
                continue;
            }
            struct input_event ev[32];
            int n = read(pfds[k].fd, ev, sizeof(ev));
            for (int e = 0; e < n / (int)sizeof(struct input_event); e++) {
                if (ev[e].type == EV_REL) {
                    if (ev[e].code == REL_X) mx += ev[e].value;
                    if (ev[e].code == REL_Y) my += ev[e].value;
                } else if (ev[e].type == EV_ABS) {
                    if (ev[e].code == ABS_X && abs_maxx > abs_minx)
                        mx = (ev[e].value - abs_minx) * (W - 1) / (abs_maxx - abs_minx);
                    if (ev[e].code == ABS_Y && abs_maxy > abs_miny)
                        my = (ev[e].value - abs_miny) * (H - 1) / (abs_maxy - abs_miny);
                } else if (ev[e].type == EV_KEY) {
                    if (ev[e].code == BTN_LEFT || ev[e].code == BTN_TOUCH) {
                        if (ev[e].value == 1 && !mbtn) { mbtn = 1; on_click(mx, my); }
                        if (ev[e].value == 0) { mbtn = 0; drag_win = -1; }
                    } else handle_key(ev[e].code, ev[e].value);
                }
            }
            if (mx < 0) mx = 0; if (mx >= W) mx = W - 1;
            if (my < 0) my = 0; if (my >= H) my = H - 1;
            if (drag_win >= 0 && mbtn) {
                wins[drag_win].x = mx - drag_dx;
                wins[drag_win].y = my - drag_dy;
                if (wins[drag_win].y < 30) wins[drag_win].y = 30;
            }
        }
        /* 回收子进程 */
        while (waitpid(-1, NULL, WNOHANG) > 0) {}
        int sec = time(NULL) % 60;
        (void)last_sec; last_sec = sec;
        render();
        present();
    }
    if (tty >= 0) { ioctl(tty, KDSETMODE, KD_TEXT); close(tty); }
    return 0;
}
