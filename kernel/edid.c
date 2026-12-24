#include "k.h"

/*
 * 显示屏 EDID（第二十四批）。
 *
 * 数据来源：limine 在引导阶段从固件（BIOS 的 VBE 0x4F15 / UEFI GOP）把
 * 显示器那块 128 字节 EEPROM 原样搬进 framebuffer 响应，这里只做解析：
 * 不写任何显卡寄存器、不改显示模式，所以既不会黑屏也不会把画面搞乱。
 * 解析出来的东西给 ring3 用（syscall 57），内核自己只打一行日志。
 */

static struct edid_info g_edid;

const struct edid_info *edid_get(void) { return &g_edid; }

static unsigned be16(const unsigned char *p) { return ((unsigned)p[0] << 8) | p[1]; }
static unsigned le16(const unsigned char *p) { return ((unsigned)p[1] << 8) | p[0]; }

/* 18 字节描述符：像素时钟为 0 是"显示器描述"，否则是详细时序 */
static void parse_desc(const unsigned char *d)
{
    if (d[0] == 0 && d[1] == 0) {
        unsigned tag = d[3];
        if (tag == 0xFC) {                 /* 显示器名，13 字节，可能带换行 */
            int i = 0;
            for (; i < 13; i++) {
                unsigned char c = d[5 + i];
                if (c == 0x0A || c == 0) break;
                g_edid.name[i] = (char)c;
            }
            g_edid.name[i] = 0;
        } else if (tag == 0xFD) {           /* 频率范围 */
            g_edid.vmin = (int)d[5];
            g_edid.vmax = (int)d[6];
            g_edid.hmax_khz = (int)d[7] * 10;
        }
        return;
    }

    /* 详细时序：像素时钟 10kHz 为单位 */
    unsigned pclk_khz = be16(d) * 10;
    unsigned hact   = (unsigned)d[2] | ((unsigned)(d[4] & 0xF0) << 4);
    unsigned hblank = (unsigned)d[3] | ((unsigned)(d[4] & 0x0F) << 8);
    unsigned vact   = (unsigned)d[5] | ((unsigned)(d[7] & 0xF0) << 4);
    unsigned vblank = (unsigned)d[6] | ((unsigned)(d[7] & 0x0F) << 8);
    unsigned hmm    = (unsigned)d[12] | ((unsigned)(d[14] & 0xF0) << 4);
    unsigned vmm    = (unsigned)d[13] | ((unsigned)(d[14] & 0x0F) << 8);
    unsigned total = (hact + hblank) * (vact + vblank);

    if (g_edid.native_w == 0 && hact > 0 && vact > 0) {
        g_edid.native_w = (int)hact;
        g_edid.native_h = (int)vact;
        if (total > 0 && pclk_khz > 0)
            g_edid.refresh = (int)((pclk_khz * 1000u) / total);
        if (g_edid.phys_w_mm == 0 && hmm > 0) g_edid.phys_w_mm = (int)hmm;
        if (g_edid.phys_h_mm == 0 && vmm > 0) g_edid.phys_h_mm = (int)vmm;
    }
}

void edid_probe(void)
{
    uint64_t len = 0;
    const unsigned char *p = fb_edid(&len);

    if (!p || len < 128) {
        kprintf("[edid] firmware gave no edid, keep current mode\n");
        return;
    }
    static const unsigned char magic[8] = { 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x00 };
    for (int i = 0; i < 8; i++) {
        if (p[i] != magic[i]) {
            kprintf("[edid] header mismatch, ignore\n");
            return;
        }
    }

    unsigned m = be16(p + 8);
    for (int i = 0; i < 3; i++) {
        int c = (int)((m >> (10 - i * 5)) & 0x1F);
        g_edid.vendor[i] = (char)(c >= 1 && c <= 26 ? 'A' + c - 1 : '?');
    }
    g_edid.vendor[3] = 0;
    g_edid.product = (int)le16(p + 10);
    g_edid.week = (int)p[16];
    g_edid.year = 1990 + (int)p[17];
    /* 21/22 是最大图像尺寸，单位厘米 */
    if (p[21] && p[22]) {
        g_edid.phys_w_mm = (int)p[21] * 10;
        g_edid.phys_h_mm = (int)p[22] * 10;
    }

    for (int i = 0; i < 4; i++) parse_desc(p + 54 + i * 18);

    g_edid.valid = 1;
    kprintf("[edid] %s %d  %dx%dmm  native %dx%d @ %dHz  made %d w%d  ext %d\n",
            g_edid.vendor, g_edid.product,
            g_edid.phys_w_mm, g_edid.phys_h_mm,
            g_edid.native_w, g_edid.native_h, g_edid.refresh,
            g_edid.year, g_edid.week, (int)p[126]);
    if (g_edid.name[0])
        kprintf("[edid] name: %s\n", g_edid.name);
}

/* 横向像素密度：PPI = 像素宽 / (物理宽 mm / 25.4) */
int edid_ppi(void)
{
    if (!g_edid.valid || g_edid.phys_w_mm <= 0 || g_edid.native_w <= 0) return 0;
    return (int)(((unsigned)g_edid.native_w * 254u) / ((unsigned)g_edid.phys_w_mm * 10u));
}
