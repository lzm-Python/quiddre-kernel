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

void surface_drop(int tid) {
    if (tid < 0 || tid >= SCHED_TASKS) {
        return;
    }
    g_surf[tid].used = 0; /* 页本身由 vmm_destroy_space 按 OWN 位回收 */
}
