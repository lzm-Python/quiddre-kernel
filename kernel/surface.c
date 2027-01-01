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
#define SURF_MAX_PGS 512 /* 2 MiB：1024x512 或 800x600 都能开；映射区 0x7000000 到 0x8000000 有 16 MiB，够 */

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


/* 1.9.9：把某块画布的物理页「共享」映射进调用者的地址空间（不是拷一份）。
 * 有了它，dsk 就能直接读画布、也能直接往画布上写东西 —— 事件写在画布的
 * 最后一个像素里，.qe 自己读，完全绕开 syscall 回写那条不靠谱的通道。
 * uva 必须页对齐；返回映射了多少页，<0 是错。 */
int surface_share(int tid, uint64_t uva) {
    if (tid < 0 || tid >= SCHED_TASKS || !g_surf[tid].used) {
        return -1;
    }
    if (uva & 0xFFF) {
        return -2;
    }
    if (uva >= 0x0000800000000000ull) {
        return -3;
    }
    struct surface *s = &g_surf[tid];
    uint64_t pml4 = sched_cr3((int)sched_current()); /* 调用者（dsk）的地址空间 */
    if (!pml4) {
        return -4;
    }
    for (int i = 0; i < s->pages; i++) {
        vmm_map_user_at(pml4, uva + (uint64_t)i * 4096, s->phys[i]);
    }
    return s->pages;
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
 * tid < 0 表示「第一块活着的画布」；tid >= 0 指定任务。
 * uva/cap 是调用者的缓冲，cap 是字节数；info 收 {tid,w,h,拷贝行数} 四个 int。
 * 返回拷贝到的行数，0 表示成功但一行都没抄，负数表示错。 */
int surface_grab(int caller, int tid, uint64_t uva, int cap, int *info) {
    info[0] = -1;
    info[1] = 0;
    info[2] = 0;
    info[3] = 0;
    if (tid < 0) {
        tid = surface_first();
        if (tid < 0) {
            return 0;
        }
    } else if (tid >= SCHED_TASKS || !g_surf[tid].used || sched_state(tid) == 0) {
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

/* 桌面用：把「谁开着画布、多大」列成文本，一行一个 "tid w h"。
 * buf 必须是**内核**缓冲（caller 传它自己那张也就越界了，所以这里只填内核内存，
 * 由 proc.c 再用 user_mem_out 抄给用户）。返回写进去的字节数。 */
int surface_list(int caller, char *buf, int max) {
    (void)caller;
    if (max <= 0 || !buf) {
        return -1;
    }
    char *tmp = buf;
    int n = 0;
    for (int i = 0; i < SCHED_TASKS && n < max - 24; i++) {
        if (!g_surf[i].used || sched_state(i) == 0) {
            continue;
        }
        char num[12];
        /* tid */
        int v = i, k = 0;
        if (v == 0) {
            num[k++] = '0';
        }
        while (v > 0) {
            num[k++] = (char)('0' + v % 10);
            v /= 10;
        }
        for (int j = k - 1; j >= 0; j--) {
            tmp[n++] = num[j];
        }
        tmp[n++] = ' ';
        /* w */
        int wv = g_surf[i].w;
        k = 0;
        if (wv == 0) {
            num[k++] = '0';
        }
        while (wv > 0) {
            num[k++] = (char)('0' + wv % 10);
            wv /= 10;
        }
        for (int j = k - 1; j >= 0; j--) {
            tmp[n++] = num[j];
        }
        tmp[n++] = ' ';
        /* h */
        int hv = g_surf[i].h;
        k = 0;
        if (hv == 0) {
            num[k++] = '0';
        }
        while (hv > 0) {
            num[k++] = (char)('0' + hv % 10);
            hv /= 10;
        }
        for (int j = k - 1; j >= 0; j--) {
            tmp[n++] = num[j];
        }
        tmp[n++] = '\n';
    }
    if (n > max) {
        n = max;
    }
    return n;
}

void surface_drop(int tid) {
    if (tid < 0 || tid >= SCHED_TASKS) {
        return;
    }
    g_surf[tid].used = 0; /* 页本身由 vmm_destroy_space 按 OWN 位回收 */
}
