/* QK 0.3 第三刀（骨架）：写时复制 + fork
 *
 * fork 不复制内存，只复制页表：父子都一样指向同一批物理页，两边都把手写掉，
 * 给页打上 COW 标记。谁先写谁触发缺页，那时候才真的复制一页——这就是 CoW。
 *
 * 记数放在一张按物理页编号的引用表里，只在"共享"的页上有非零值：
 *   0     = 没共享，谁拆谁自己还
 *   n>=1  = 还有 n 份映射看着这一页，最后一份才真还
 * 表是按内存大小一次性从物理页里切出来的，不动态增长，也就没有扩容失败这种事。
 */

#include "k.h"

#define COW_PTE_P   (1ull << 0)
#define COW_PTE_W   (1ull << 1)
#define COW_PTE_U   (1ull << 2)
#define COW_PTE_PS  (1ull << 7)
#define COW_PTE_OWN (1ull << 9)
#define COW_PTE_COW (1ull << 10)
#define COW_ADDR    0x000ffffffffff000ull

#define COW_MAX_TRACK (1u << 20) /* 最多跟到 4 GiB */

static uint8_t *g_ref;
static int g_refn;
static uint64_t g_shares;
static uint64_t g_breaks;
static uint64_t g_copies;
static uint64_t g_skipped;

static inline uint8_t *refp(uint64_t phys) {
    int i = (int)(phys >> 12);
    if (!g_ref || i < 0 || i >= g_refn) {
        return 0;
    }
    return &g_ref[i];
}

static inline void flush_one(uint64_t v) {
    __asm__ volatile("invlpg (%0)" : : "r"(v) : "memory");
}

/* 把父进程的 TLB 整片刷掉：光改页表不刷 TLB，父进程会拿着旧的"可写"条目
 * 继续写那条共享页，子进程看到的就是父进程后来的内容（踩过这个坑）。 */
static inline void flush_all(void) {
    uint64_t c;
    __asm__ volatile("mov %%cr3, %0" : "=r"(c));
    __asm__ volatile("mov %0, %%cr3" : : "r"(c) : "memory");
}

static inline uint64_t *tat(uint64_t phys) {
    return (uint64_t *)(phys + hhdm_offset());
}

static int ref_get(uint64_t phys) {
    uint8_t *p = refp(phys);
    return p ? (int)*p : 0;
}

static void ref_set(uint64_t phys, int v) {
    uint8_t *p = refp(phys);
    if (p) {
        *p = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
    }
}

/* 开机一次：按最高可用物理页切出一张字节表 */
int cow_init(void) {
    uint64_t top = pmm_highest_usable();
    uint64_t pages = top / 4096;
    if (pages == 0) {
        pages = pmm_total_pages();
    }
    if (pages > COW_MAX_TRACK) {
        pages = COW_MAX_TRACK;
    }
    uint64_t bytes = pages; /* 一页一个字节 */
    uint64_t npages = (bytes + 4095) / 4096;
    uint64_t phys = pmm_alloc_contig(npages);
    if (!phys) {
        kprintf("[cow] 拿不到引用表（%lu 页），CoW 关闭，fork 走整页复制\n",
                (unsigned long)npages);
        g_ref = 0;
        g_refn = 0;
        return -1;
    }
    g_ref = (uint8_t *)tat(phys);
    g_refn = (int)pages;
    for (int i = 0; i < g_refn; i++) {
        g_ref[i] = 0;
    }
    kprintf("[cow] 引用表 %d 页，跟 %lu 个物理页（%lu MiB 上限）\n",
            (int)npages, (unsigned long)pages, (unsigned long)(pages / 256));
    return 0;
}

uint64_t cow_shares(void) { return g_shares; }
uint64_t cow_breaks(void) { return g_breaks; }
uint64_t cow_copies(void) { return g_copies; }

/* 拆掉一份映射时调用：返回 1 = 还有人看着，别还；0 = 该还了 */
int cow_release_page(uint64_t phys) {
    int c = ref_get(phys);
    if (c == 0) {
        return 0;
    }
    c--;
    ref_set(phys, c);
    return c > 0 ? 1 : 0;
}

/* ---------- 私有页表助手（vmm.c 里的 at/alloc_table 是 static） ---------- */

static uint64_t new_table(void) {
    uint64_t p = pmm_alloc_page();
    if (!p) {
        return 0;
    }
    uint64_t *t = tat(p);
    for (int i = 0; i < 512; i++) {
        t[i] = 0;
    }
    return p;
}

static uint64_t pte_get(uint64_t pml4, uint64_t virt, int *found) {
    *found = 0;
    uint64_t *p = tat(pml4);
    uint64_t e = p[(virt >> 39) & 511];
    if (!(e & COW_PTE_P)) {
        return 0;
    }
    uint64_t *d = tat(e & COW_ADDR);
    e = d[(virt >> 30) & 511];
    if (!(e & COW_PTE_P)) {
        return 0;
    }
    uint64_t *pd = tat(e & COW_ADDR);
    e = pd[(virt >> 21) & 511];
    if (!(e & COW_PTE_P)) {
        return 0;
    }
    uint64_t *pt = tat(e & COW_ADDR);
    e = pt[(virt >> 12) & 511];
    if (!(e & COW_PTE_P)) {
        return 0;
    }
    *found = 1;
    return e;
}

static void pte_put(uint64_t pml4, uint64_t virt, uint64_t v) {
    uint64_t *p = tat(pml4);
    uint64_t *d = tat(p[(virt >> 39) & 511] & COW_ADDR);
    uint64_t *pd = tat(d[(virt >> 30) & 511] & COW_ADDR);
    uint64_t *pt = tat(pd[(virt >> 21) & 511] & COW_ADDR);
    pt[(virt >> 12) & 511] = v;
}

/* 一页要复制了：新页拿到手，老页的引用减一 */
static uint64_t break_page(uint64_t old) {
    uint64_t np = pmm_alloc_page();
    if (!np) {
        return 0;
    }
    const uint8_t *s = (const uint8_t *)tat(old);
    uint8_t *d = (uint8_t *)tat(np);
    for (int i = 0; i < 4096; i++) {
        d[i] = s[i];
    }
    g_copies++;
    return np;
}

/* 父地址空间 -> 子地址空间：页表重造，叶子页共享后打 COW */
static int share_level2(uint64_t psrc, uint64_t pdst) {
    uint64_t *s = tat(psrc);
    uint64_t *d = tat(pdst);
    for (int i = 0; i < 512; i++) {
        uint64_t pte = s[i];
        if (!(pte & COW_PTE_P) || !(pte & COW_PTE_U)) {
            continue;
        }
        if (pte & COW_PTE_OWN) {
            uint64_t phys = pte & COW_ADDR;
            int c = ref_get(phys);
            if (c == 0) {
                ref_set(phys, 2); /* 父 + 子 */
            } else {
                ref_set(phys, c + 1);
            }
            g_shares++;
            /* 两边都改成只读 + COW：谁写谁缺页 */
            s[i] = (pte & ~COW_PTE_W) | COW_PTE_COW;
            d[i] = s[i];
        } else {
            /* 共享内存、MMIO 窗、帧缓冲这些"别人的页"不继承：它们不是
             * 拿 pmm 的页，没进引用表，照着打 COW 只会让子进程以为能拆，
             * 拆出来的是别人还在用的那份。子进程要就自己去映射。 */
            g_skipped++;
        }
    }
    return 0;
}

static int share_level1(uint64_t psrc, uint64_t pdst) {
    uint64_t *s = tat(psrc);
    uint64_t *d = tat(pdst);
    for (int i = 0; i < 512; i++) {
        uint64_t pde = s[i];
        if (!(pde & COW_PTE_P) || (pde & COW_PTE_PS)) {
            continue;
        }
        uint64_t nt = new_table();
        if (!nt) {
            return -1;
        }
        d[i] = nt | COW_PTE_P | COW_PTE_W | COW_PTE_U;
        share_level2(pde & COW_ADDR, nt);
    }
    return 0;
}

static int share_level0(uint64_t psrc, uint64_t pdst) {
    uint64_t *s = tat(psrc);
    uint64_t *d = tat(pdst);
    for (int i = 0; i < 512; i++) {
        uint64_t pde = s[i];
        if (!(pde & COW_PTE_P) || (pde & COW_PTE_PS)) {
            continue;
        }
        uint64_t nt = new_table();
        if (!nt) {
            return -1;
        }
        d[i] = nt | COW_PTE_P | COW_PTE_W | COW_PTE_U;
        share_level1(pde & COW_ADDR, nt);
    }
    return 0;
}

/* 造一个子地址空间：内核那半边照抄，用户那半边逐级重建、叶子共享 */
uint64_t cow_fork_space(uint64_t parent) {
    uint64_t child = vmm_new_space();
    if (!child) {
        return 0;
    }
    uint64_t *pp = tat(parent);
    uint64_t *cp = tat(child);
    for (int i = 0; i < 256; i++) { /* 只扫用户半边 */
        uint64_t pe = pp[i];
        if (!(pe & COW_PTE_P) || (pe & COW_PTE_PS)) {
            continue;
        }
        uint64_t nt = new_table();
        if (!nt) {
            return 0;
        }
        cp[i] = nt | COW_PTE_P | COW_PTE_W | COW_PTE_U;
        share_level0(pe & COW_ADDR, nt);
    }
    flush_all(); /* 父进程必须马上按新的只读页表走 */
    return child;
}

/* 写缺页：把这一页真正复制出来，返回 0 = 处理完了，可以重跑那条指令 */
int cow_break_virt(uint64_t pml4, uint64_t virt) {
    int found = 0;
    uint64_t pte = pte_get(pml4, virt & ~0xFFFull, &found);
    if (!found || !(pte & COW_PTE_COW)) {
        return -1;
    }
    uint64_t old = pte & COW_ADDR;
    uint64_t np = break_page(old);
    if (!np) {
        return -1;
    }
    uint64_t flags = pte & ~(COW_ADDR | COW_PTE_COW);
    pte_put(pml4, virt & ~0xFFFull, np | flags | COW_PTE_W);
    cow_release_page(old); /* 这一份映射不再看老页 */
    flush_one(virt & ~0xFFFull);
    g_breaks++;
    return 0;
}

/* 内核往用户缓冲里写之前调用：共享页先拆，不然写进的是对面那份 */
int cow_private_before_write(uint64_t pml4, uint64_t virt) {
    int found = 0;
    uint64_t pte = pte_get(pml4, virt & ~0xFFFull, &found);
    if (!found || !(pte & COW_PTE_COW)) {
        return 0;
    }
    return cow_break_virt(pml4, virt);
}
