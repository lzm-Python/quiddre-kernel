/* QK 0.3 第三刀：每个任务的 mm 与区间表
 *
 * 以前内核里"这个地址算不算用户的东西"只有一条判据：翻页表、看 PTE_U。
 * 这条判据是对的，但它只说"这一页存在"，说不出这页是代码、栈、堆还是
 * 设备窗口，更说不出"这里本来就该空着、只是缺页还没补"。于是按需分页的
 * 规则散在 idt.c 里，syscall 校验散在各处，CTA 谁也没法把地址空间说清楚。
 *
 * 这一版把三件事收到 mm.c：
 *   1. 区间表：va/len/prot/kind，能回答"这块是什么"
 *   2. 缺页裁决：栈往下长、堆与匿名区往上长、共享页写时复制，都在这里判
 *   3. 记账：faults / grown / fixed / denied，缺页有没有被正确消化，看得见
 *
 * 区间表可以从页表反推（mm_refresh），所以老任务不用补登记，第一次问就重建；
 * 新长出来的页走 vma_grow，就地改区间，不用整张重建。
 */

#include "k.h"

#define MM_PAGE 4096ull

#define MPTE_P   (1ull << 0)
#define MPTE_W   (1ull << 1)
#define MPTE_U   (1ull << 2)
#define MPTE_PS  (1ull << 7)
#define MPTE_NX  (1ull << 63)
#define MADDR    0x000ffffffffff000ull

#define MM_VMA_MAX   32
#define MM_STACK_MAX 0x40000ull /* 栈最多再往下长 256 KiB（原来只有 64 KiB） */

/* 区间的"承诺权限"，和页表里的实际位分开看 */
enum { MM_R = 1, MM_W = 2, MM_X = 4 };

enum { MMK_NONE = 0, MMK_CODE, MMK_DATA, MMK_STACK, MMK_HEAP, MMK_MMAP, MMK_DEV };

struct vma {
    uint64_t va;
    uint64_t len;
    uint32_t prot;
    uint8_t kind;
};

struct mm {
    int used;
    uint64_t pml4;
    int nvma;
    int trunc;
    uint64_t faults;
    uint64_t grown; /* 缺页补出来的页 */
    uint64_t fixed; /* CoW 拆出来的页 */
    uint64_t denied;/* 该杀掉的缺页 */
    struct vma v[MM_VMA_MAX];
};

static struct mm g_mm[SCHED_TASKS];
static uint64_t g_syncs;

static inline uint64_t *mat(uint64_t phys) {
    return (uint64_t *)(phys + hhdm_offset());
}

static void zero_phys(uint64_t phys) {
    uint8_t *p = (uint8_t *)(phys + hhdm_offset());
    for (int i = 0; i < 4096; i++) {
        p[i] = 0;
    }
}

static const char *kind_name(int k) {
    switch (k) {
    case MMK_CODE:  return "code";
    case MMK_DATA:  return "data";
    case MMK_STACK: return "stack";
    case MMK_HEAP:  return "heap";
    case MMK_MMAP:  return "mmap";
    case MMK_DEV:   return "dev";
    default:        return "-";
    }
}

/* 一个页属于哪类区间：先看可执行位，再看它落在哪个预留带里 */
static int kind_of(uint64_t va, uint32_t prot) {
    if (prot & MM_X) {
        return MMK_CODE;
    }
    if (va >= USER_HEAP_BASE && va < USER_HEAP_END) {
        return MMK_HEAP;
    }
    if (va >= USER_MMAP_BASE && va < USER_MMAP_END) {
        return MMK_MMAP;
    }
    if (va >= USER_HI_BAND_BASE && va < USER_VA_LIMIT) {
        return MMK_MMAP; /* b150：高地址段，PE 首选基址落在这 */
    }
    if (va >= USER_ELF_STACK_TOP - MM_STACK_MAX && va < USER_ELF_STACK_TOP) {
        return MMK_STACK;
    }
    if (va >= USER_DEMO_STACK_TOP - MM_STACK_MAX && va < USER_DEMO_STACK_TOP) {
        return MMK_STACK;
    }
    return MMK_DATA;
}

static void vma_put(struct mm *m, uint64_t va, uint64_t len, uint32_t prot, int kind) {
    if (!m || len == 0) {
        return;
    }
    if (m->nvma > 0) {
        struct vma *p = &m->v[m->nvma - 1];
        if (p->va + p->len == va && p->prot == prot && p->kind == (uint8_t)kind) {
            p->len += len;
            return;
        }
    }
    if (m->nvma >= MM_VMA_MAX) {
        m->trunc = 1;
        return;
    }
    struct vma *e = &m->v[m->nvma++];
    e->va = va;
    e->len = len;
    e->prot = prot;
    e->kind = (uint8_t)kind;
}

/* 新长出来的页：可能比现有区间低（栈往下长），所以要先找能并的那块 */
static void vma_grow(struct mm *m, uint64_t va, uint64_t len, uint32_t prot, int kind) {
    if (!m || len == 0) {
        return;
    }
    for (int i = 0; i < m->nvma; i++) {
        struct vma *p = &m->v[i];
        if (p->kind != (uint8_t)kind || p->prot != prot) {
            continue;
        }
        if (p->va <= va + len && va <= p->va + p->len) { /* 相邻或重叠 */
            uint64_t lo = p->va < va ? p->va : va;
            uint64_t hi = (p->va + p->len) > (va + len) ? (p->va + p->len) : (va + len);
            p->va = lo;
            p->len = hi - lo;
            return;
        }
    }
    vma_put(m, va, len, prot, kind);
}

/* 从页表反推区间：用户半边按虚拟地址升序扫，连着、权限一样、同类就并成一条 */
int mm_refresh(struct mm *m) {
    if (!m || !m->pml4) {
        return -1;
    }
    uint64_t *pml4 = mat(m->pml4);
    m->nvma = 0;
    m->trunc = 0;
    uint64_t run_start = 0, run_end = 0;
    uint32_t run_prot = 0;
    int run_kind = 0;
    for (int i = 0; i < 256; i++) { /* 只扫用户半边 */
        if (!(pml4[i] & MPTE_P) || (pml4[i] & MPTE_PS)) {
            continue;
        }
        uint64_t *pdpt = mat(pml4[i] & MADDR);
        for (int j = 0; j < 512; j++) {
            uint64_t e1 = pdpt[j];
            if (!(e1 & MPTE_P) || (e1 & MPTE_PS)) {
                continue;
            }
            uint64_t *pd = mat(e1 & MADDR);
            for (int k = 0; k < 512; k++) {
                uint64_t e2 = pd[k];
                if (!(e2 & MPTE_P) || (e2 & MPTE_PS)) {
                    continue;
                }
                uint64_t *pt = mat(e2 & MADDR);
                for (int q = 0; q < 512; q++) {
                    uint64_t pte = pt[q];
                    if (!(pte & MPTE_P) || !(pte & MPTE_U)) {
                        continue;
                    }
                    uint64_t va = ((uint64_t)i << 39) | ((uint64_t)j << 30) |
                                  ((uint64_t)k << 21) | ((uint64_t)q << 12);
                    uint32_t prot = MM_R;
                    if (pte & MPTE_W) {
                        prot |= MM_W;
                    }
                    if (!(pte & MPTE_NX)) {
                        prot |= MM_X;
                    }
                    int kind = kind_of(va, prot);
                    if (run_start && run_end == va && run_prot == prot && run_kind == kind) {
                        run_end = va + MM_PAGE;
                        continue;
                    }
                    if (run_start) {
                        vma_put(m, run_start, run_end - run_start, run_prot, run_kind);
                    }
                    run_start = va;
                    run_end = va + MM_PAGE;
                    run_prot = prot;
                    run_kind = kind;
                }
            }
        }
    }
    if (run_start) {
        vma_put(m, run_start, run_end - run_start, run_prot, run_kind);
    }
    g_syncs++;
    return 0;
}

struct mm *mm_for(int tid) {
    if (tid < 0 || tid >= SCHED_TASKS) {
        return 0;
    }
    struct mm *m = &g_mm[tid];
    uint64_t pml4 = sched_cr3(tid);
    if (!pml4) {
        return 0;
    }
    if (!m->used || m->pml4 != pml4) {
        m->used = 1;
        m->pml4 = pml4;
        m->nvma = 0;
        m->trunc = 0;
        m->faults = 0;
        m->grown = 0;
        m->fixed = 0;
        m->denied = 0;
        mm_refresh(m);
    }
    return m;
}

struct mm *mm_for_pml4(uint64_t pml4) {
    if (!pml4) {
        return 0;
    }
    for (int i = 0; i < SCHED_TASKS; i++) {
        if (g_mm[i].used && g_mm[i].pml4 == pml4) {
            return &g_mm[i];
        }
    }
    return 0;
}

void mm_drop(int tid) {
    if (tid < 0 || tid >= SCHED_TASKS) {
        return;
    }
    g_mm[tid].used = 0;
    g_mm[tid].pml4 = 0;
    g_mm[tid].nvma = 0;
}

const struct vma *mm_find(struct mm *m, uint64_t va) {
    if (!m) {
        return 0;
    }
    for (int i = 0; i < m->nvma; i++) {
        struct vma *p = &m->v[i];
        if (va >= p->va && va < p->va + p->len) {
            return p;
        }
    }
    return 0;
}

/* 这一类地址本来就该空着、缺页了才补：栈带、堆带、匿名映射带 */
static int growable(uint64_t va) {
    if (va < USER_ELF_STACK_TOP && va + MM_STACK_MAX >= USER_ELF_STACK_TOP) {
        return MMK_STACK;
    }
    if (va < USER_DEMO_STACK_TOP && va + MM_STACK_MAX >= USER_DEMO_STACK_TOP) {
        return MMK_STACK;
    }
    if (va >= USER_HEAP_BASE && va < USER_HEAP_END) {
        return MMK_HEAP;
    }
    if (va >= USER_MMAP_BASE && va < USER_MMAP_END) {
        return MMK_MMAP;
    }
    return MMK_NONE;
}

/* 用户态缺页的裁决：返回 0 = 处理完了（回去重跑那条指令），-1 = 该杀了 */
int mm_fault(uint64_t pml4, uint64_t cr2, uint64_t err) {
    uint64_t page = cr2 & ~0xFFFull;
    struct mm *m = mm_for_pml4(pml4);
    if (m) {
        m->faults++;
    }
    if (err & 1) {
        /* 页在、权限不对：写一个共享页就是 CoW，先复制一页再让它写 */
        if ((err & 2) && cow_break_virt(pml4, page) == 0) {
            if (m) {
                m->fixed++;
            }
            return 0;
        }
        if (m) {
            m->denied++;
        }
        return -1;
    }
    int kind = growable(cr2);
    if (!kind) {
        if (m) {
            m->denied++;
        }
        return -1;
    }
    if (vmm_user_phys_at(pml4, page) != 0) {
        return 0; /* 已经在了，可能是 TLB 旧账，重跑即可 */
    }
    uint64_t phys = pmm_alloc_page();
    if (!phys) {
        if (m) {
            m->denied++;
        }
        return -1;
    }
    zero_phys(phys);
    vmm_map_user_flags(pml4, page, phys, VMM_UP_RW | VMM_UP_NX);
    if (m) {
        m->grown++;
        vma_grow(m, page, MM_PAGE, MM_R | MM_W, kind);
    }
    return 0;
}

/* ---------- 往用户缓冲写字符串的小工具 ---------- */

static int s_put(char *b, int n, int max, const char *s) {
    for (int i = 0; s[i] && n < max - 1; i++) {
        b[n++] = s[i];
    }
    return n;
}

static int s_dec(char *b, int n, int max, uint64_t v) {
    char rev[24];
    int r = 0;
    if (v == 0) {
        rev[r++] = '0';
    }
    while (v > 0 && r < 24) {
        rev[r++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (r > 0 && n < max - 1) {
        b[n++] = rev[--r];
    }
    return n;
}

static int s_hex(char *b, int n, int max, uint64_t v) {
    const char *d = "0123456789abcdef";
    n = s_put(b, n, max, "0x");
    int started = 0;
    for (int sh = 60; sh >= 0; sh -= 4) {
        uint32_t nib = (uint32_t)((v >> sh) & 0xF);
        if (!started && nib == 0 && sh > 0) {
            continue;
        }
        started = 1;
        if (n < max - 1) {
            b[n++] = d[nib];
        }
    }
    return n;
}

int mm_info(char *b, int max) {
    if (!b || max < 64) {
        return -1;
    }
    struct mm *m = mm_for(sched_current());
    if (!m) {
        return -1;
    }
    int n = 0;
    n = s_put(b, n, max, "regions ");
    n = s_dec(b, n, max, (uint64_t)m->nvma);
    n = s_put(b, n, max, " trunc ");
    n = s_dec(b, n, max, (uint64_t)m->trunc);
    n = s_put(b, n, max, " faults ");
    n = s_dec(b, n, max, m->faults);
    n = s_put(b, n, max, " grown ");
    n = s_dec(b, n, max, m->grown);
    n = s_put(b, n, max, " fixed ");
    n = s_dec(b, n, max, m->fixed);
    n = s_put(b, n, max, " deny ");
    n = s_dec(b, n, max, m->denied);
    n = s_put(b, n, max, " sync ");
    n = s_dec(b, n, max, g_syncs);
    n = s_put(b, n, max, "\n");
    for (int i = 0; i < m->nvma && n < max - 1; i++) {
        struct vma *p = &m->v[i];
        n = s_dec(b, n, max, (uint64_t)i);
        n = s_put(b, n, max, " va ");
        n = s_hex(b, n, max, p->va);
        n = s_put(b, n, max, " len ");
        n = s_hex(b, n, max, p->len);
        n = s_put(b, n, max, " prot ");
        if (p->prot & MM_R) n = s_put(b, n, max, "r"); else n = s_put(b, n, max, "-");
        if (p->prot & MM_W) n = s_put(b, n, max, "w"); else n = s_put(b, n, max, "-");
        if (p->prot & MM_X) n = s_put(b, n, max, "x"); else n = s_put(b, n, max, "-");
        n = s_put(b, n, max, " ");
        n = s_put(b, n, max, kind_name(p->kind));
        n = s_put(b, n, max, "\n");
    }
    b[n < max ? n : max - 1] = 0;
    return n;
}

/* 开机自检用：给第 0 个用户任务做一张区间表并打一行 */
void mm_boot_report(void) {
    kprintf("[mm] 区间表就绪：按页表反推，缺页裁决在 mm_fault（栈 %lu KiB / 堆 %lu KiB / 匿名 %lu MiB）\n",
            (unsigned long)(MM_STACK_MAX / 1024),
            (unsigned long)((USER_HEAP_END - USER_HEAP_BASE) / 1024),
            (unsigned long)((USER_MMAP_END - USER_MMAP_BASE) / 1048576));
}

/* 装载器用：刚建好一个地址空间，先把区间表做出来并报一行，后面 syscall 直接查 */
void mm_report(int tid) {
    struct mm *m = mm_for(tid);
    if (!m) {
        return;
    }
    kprintf("[mm] %s: %d 个区间（任务 %d，页表 %p）\n", sched_name(tid), m->nvma, tid,
            (void *)m->pml4);
}
