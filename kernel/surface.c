#include "k.h"


/*
 * QK 0.2 第十一批：给 ring3 一块画布
 *
 * 这是"图形也搬出去"的第一步：内核把一块像素内存映射进调用者的地址空间，
 * 程序直接往里写 32 位像素，合成器（现在还在内核里）逐帧把它贴到屏幕上。
 *
 * 约定：surface 固定映射在 0x7000000，宽高由 sys_surface 给，行宽 = 宽 * 4。
 */

#define SURF_VA      0x7000000ull
#define SURF_MAX_PGS 256 /* 1 MiB，够浏览器 640x400 */

struct surface {
    int used;
    int w, h;
    int pages;
    uint64_t phys[SURF_MAX_PGS];
};

static struct surface g_surf[SCHED_TASKS];

uint64_t surface_va(void) { return SURF_VA; }

/* b167：画布事件。屏幕属主（dsk）把发生在别人画布上的点击投递进来，
 * 画布所有者自己取走。就一条 8 格的小环，够点按钮用。
 * 约定 kind：1 = 左键按下，2 = 左键抬起，3 = 右键按下。 */
struct sev {
    short x, y, kind;
};
static struct sev g_ev[SCHED_TASKS][8];
static int g_evh[SCHED_TASKS], g_evt[SCHED_TASKS];

int surface_event_post(int tid, int x, int y, int kind) {
    if (tid < 0 || tid >= SCHED_TASKS) {
        return -1;
    }
    int t = g_evt[tid];
    g_ev[tid][t].x = (short)x;
    g_ev[tid][t].y = (short)y;
    g_ev[tid][t].kind = (short)kind;
    g_evt[tid] = (t + 1) % 8;
    if (g_evt[tid] == g_evh[tid]) {
        g_evh[tid] = (g_evh[tid] + 1) % 8;   /* 满 8 格丢最老的 */
    }
    return 0;
}

int surface_event_fetch(int tid, int *buf, int max) {
    if (tid < 0 || tid >= SCHED_TASKS || !buf || max <= 0) {
        return -1;
    }
    int n = 0;
    while (g_evh[tid] != g_evt[tid] && n < max) {
        int h = g_evh[tid];
        buf[n * 3 + 0] = (int)g_ev[tid][h].x;
        buf[n * 3 + 1] = (int)g_ev[tid][h].y;
        buf[n * 3 + 2] = (int)g_ev[tid][h].kind;
        g_evh[tid] = (h + 1) % 8;
        n++;
    }
    return n;
}

int surface_create(int tid, int w, int h) {
    if (tid < 0 || tid >= SCHED_TASKS) {
        return -1;
    }
    if (w <= 0 || h <= 0 || w > 1024 || h > 1024) {
        return -2;
    }
    uint64_t bytes = (uint64_t)w * (uint64_t)h * 4ull;
    int pages = (int)((bytes + 4095) / 4096);
    if (pages > SURF_MAX_PGS) {
        return -3;
    }
    struct surface *s = &g_surf[tid];
    if (s->used) {
        return -4; /* 一个任务一块，够用 */
    }
    uint64_t pml4 = sched_cr3(tid);
    if (!pml4) {
        return -5;
    }
    for (int i = 0; i < pages; i++) {
        uint64_t phys = pmm_alloc_page();
        if (!phys) {
            for (int k = 0; k < i; k++) {
                pmm_free_page(s->phys[k]);
            }
            return -6;
        }
        uint8_t *p = (uint8_t *)(phys + hhdm_offset());
        for (int k = 0; k < 4096; k++) {
            p[k] = 0;
        }
        s->phys[i] = phys;
        vmm_map_user_at(pml4, SURF_VA + (uint64_t)i * 4096, phys);
    }
    s->used = 1;
    s->w = w;
    s->h = h;
    s->pages = pages;
    return 0;
}

uint32_t *surface_row(int tid, int y, int *w_out) {
    if (tid < 0 || tid >= SCHED_TASKS || !g_surf[tid].used) {
        return 0;
    }
    struct surface *s = &g_surf[tid];
    if (y < 0 || y >= s->h) {
        return 0;
    }
    uint32_t off = (uint32_t)y * (uint32_t)s->w * 4;
    int pg = (int)(off / 4096);
    if (pg >= s->pages) {
        return 0;
    }
    if (w_out) {
        *w_out = s->w;
    }
    return (uint32_t *)(s->phys[pg] + hhdm_offset() + (off % 4096));
}

int surface_size(int tid, int *w, int *h) {
    if (tid < 0 || tid >= SCHED_TASKS || !g_surf[tid].used) {
        return 0;
    }
    if (w) {
        *w = g_surf[tid].w;
    }
    if (h) {
        *h = g_surf[tid].h;
    }
    return 1;
}

/* 合成器用：找到第一块活着的画布 */
int surface_first(void) {
    for (int i = 0; i < SCHED_TASKS; i++) {
        if (g_surf[i].used && sched_state(i) != 0) {
            return i;
        }
    }
    return -1;
}

/* 桌面用：把一块画布的像素抄进调用者的缓冲区。
 * QK 0.3 里屏幕归 ring3 的 dsk.qe，内核不再合成画面；dsk 要显示别人的画布，
 * 只能由内核代抄（不共享映射，免得对方退出后留悬空页）。
 * uva/cap 是调用者的缓冲，cap 是字节数；info 收 {tid,w,h,拷贝行数} 四个 int。
 * 返回拷贝到的行数，0 表示成功但一行都没抄，负数表示错。 */
int surface_grab(int caller, int want, uint64_t uva, int cap, int *info) {
    info[0] = -1;
    info[1] = 0;
    info[2] = 0;
    info[3] = 0;
    /* b168：want < 0 还是"第一块活着的画布"，want >= 0 就按 tid 点名抄。
       桌面要同屏摆好几块画布，必须能指定是谁的；点名的任务已经退了也当没画布，
       免得把死进程留下的残留像素一直贴在屏上。 */
    int tid = want;
    if (tid < 0) {
        tid = surface_first();
    } else if (tid >= SCHED_TASKS || !g_surf[tid].used || sched_state(tid) == 0) {
        tid = -1;
    }
    if (tid < 0) {
        return 0;
    }
    int w = 0, h = 0;
    if (!surface_size(tid, &w, &h) || w <= 0 || h <= 0) {
        return 0;
    }
    int rowb = w * 4;
    int rows = cap / rowb;
    if (rows > h) {
        rows = h;
    }
    if (rows <= 0) {
        info[0] = tid;
        info[1] = w;
        info[2] = h;
        return 0;
    }
    uint64_t pml4 = sched_cr3(caller);
    if (!pml4) {
        return -1;
    }
    int done = 0;
    for (int y = 0; y < rows; y++) {
        int ww = 0;
        uint32_t *src = surface_row(tid, y, &ww);
        if (!src) {
            break;
        }
        if (vmm_copy_to_user(pml4, uva + (uint64_t)y * (uint64_t)rowb, src, (uint32_t)rowb) < 0) {
            break;
        }
        done++;
    }
    info[0] = tid;
    info[1] = w;
    info[2] = h;
    info[3] = done;
    return done;
}

/* b151：88 号要的清单。一行一个「tid w h」，给桌面列一遍谁有画布。
 * 缓冲区由调用者给（内核侧临时数组，抄回用户态由 proc.c 负责）。 */
int surface_list(int caller, char *buf, int max) {
    (void)caller;
    int n = 0;
    for (int tid = 0; tid < SCHED_TASKS; tid++) {
        if (!g_surf[tid].used) {
            continue;
        }
        int w = 0, h = 0;
        if (!surface_size(tid, &w, &h) || w <= 0 || h <= 0) {
            continue;
        }
        char line[32];
        int k = 0;
        int vals[3];
        vals[0] = tid;
        vals[1] = w;
        vals[2] = h;
        for (int v = 0; v < 3; v++) {
            int x = vals[v];
            char t[8];
            int d = 0;
            if (x == 0) {
                t[d++] = '0';
            }
            while (x > 0) {
                t[d++] = (char)('0' + x % 10);
                x /= 10;
            }
            while (d > 0) {
                line[k++] = t[--d];
            }
            line[k++] = (v == 2) ? '\n' : ' ';
        }
        if (n + k > max) {
            break;
        }
        for (int i = 0; i < k; i++) {
            buf[n++] = line[i];
        }
    }
    return n;
}

void surface_drop(int tid) {
    if (tid < 0 || tid >= SCHED_TASKS) {
        return;
    }
    g_surf[tid].used = 0; /* 页本身由 vmm_destroy_space 按 OWN 位回收 */
}
