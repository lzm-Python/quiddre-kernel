#include "k.h"
#include <limine.h>

/*
 * 显存只归 ring3 用。
 *
 * 内核这里只做四件事：找到帧缓冲、报尺寸、报物理范围（给 screen.c 映射）、
 * 开机把屏幕刷成底色。一个像素都不画字——界面全部在 wm.qe / dsk.qe 里。
 *
 * b59 起显存可以从外面接管：SVGA II 驱动把模式设好之后，用 fb_override()
 * 把画布换成显卡 VRAM 里的那一块，尺寸、行距、物理地址全部跟着换。
 */

extern volatile uint64_t limine_base_revision[3];

static volatile struct limine_framebuffer_request fb_request = {
    .id = LIMINE_FRAMEBUFFER_REQUEST_ID,
    .revision = 0,
};

/* 下面这几项是"当前画布"的唯一真相来源：limine 交的，或者 SVGA 接管后的 */
static uint32_t *g_px;
static uint64_t g_phys;
static uint64_t g_w, g_h;
static uint64_t g_pitch;     /* 字节 */
static uint64_t g_pitch_px;
static uint64_t g_bytes;
static int g_ready;
static int g_ext;            /* 1 = 已被显卡驱动接管 */

int fb_ready(void) {
    return g_ready;
}

int fb_is_ext(void) {
    return g_ext;
}

int fb_phys_range(uint64_t *start, uint64_t *len) {
    if (!g_ready || start == NULL || len == NULL) {
        return 0;
    }
    /* screen.c 期待 HHDM 虚拟地址，自己会减 hhdm_offset() */
    *start = g_phys + hhdm_offset();
    *len = g_bytes;
    return 1;
}

void fb_get_screen(uint32_t **px, uint64_t *w, uint64_t *h, uint64_t *pitch_px) {
    if (px) { *px = g_px; }
    if (w) { *w = g_w; }
    if (h) { *h = g_h; }
    if (pitch_px) { *pitch_px = g_pitch_px; }
}

void fb_clear(void) {
    if (!g_ready) {
        return;
    }
    for (uint64_t y = 0; y < g_h; y++) {
        uint32_t *row = (uint32_t *)((uint8_t *)g_px + y * g_pitch);
        for (uint64_t x = 0; x < g_w; x++) {
            row[x] = 0x000A101E;
        }
    }
}

/* 显卡驱动接管：把画布换成 VRAM 里的缓冲 */
int fb_override(uint64_t phys, uint32_t w, uint32_t h, uint32_t pitch_bytes) {
    if (!phys || w == 0 || h == 0 || pitch_bytes < w * 4) {
        return -1;
    }
    if ((uint64_t)pitch_bytes * h > (uint64_t)64 * 1024 * 1024) {
        return -2;
    }
    g_phys = phys;
    g_w = w;
    g_h = h;
    g_pitch = pitch_bytes;
    g_pitch_px = pitch_bytes / 4;
    g_bytes = (uint64_t)pitch_bytes * h;
    g_px = (uint32_t *)(phys + hhdm_offset());
    g_ext = 1;
    g_ready = 1;
    return 0;
}

void fb_init(void) {
    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) {
        return;
    }
    if (fb_request.response == NULL || fb_request.response->framebuffer_count < 1) {
        return;
    }
    struct limine_framebuffer *f = fb_request.response->framebuffers[0];
    if (f->bpp != 32) {
        return;
    }
    g_phys = (uint64_t)f->address - hhdm_offset();
    g_px = (uint32_t *)f->address;
    g_w = f->width;
    g_h = f->height;
    g_pitch = f->pitch;
    g_pitch_px = f->pitch / 4;
    g_bytes = (uint64_t)f->pitch * f->height;
    g_ext = 0;
    g_ready = 1;
    fb_clear();
}

const uint8_t *fb_edid(uint64_t *len)
{
    if (len) *len = 0;
    if (fb_request.response == NULL || fb_request.response->framebuffer_count < 1) return 0;
    struct limine_framebuffer *f = fb_request.response->framebuffers[0];
    if (len) *len = f->edid_size;
    return (const uint8_t *)f->edid;
}

int fb_modes(int *out, int max)
{
    if (fb_request.response == NULL || fb_request.response->framebuffer_count < 1) return 0;
    struct limine_framebuffer *f = fb_request.response->framebuffers[0];
    int n = 0;
    for (uint64_t i = 0; i < f->mode_count && n < max; i++) {
        struct limine_video_mode *m = f->modes[i];
        if (!m) continue;
        out[n * 3 + 0] = (int)m->width;
        out[n * 3 + 1] = (int)m->height;
        out[n * 3 + 2] = (int)m->bpp;
        n++;
    }
    return n;
}
