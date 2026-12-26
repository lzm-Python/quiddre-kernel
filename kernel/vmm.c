#include "k.h"
#include "io.h"

/*
 * QK 0.2: our own 4-level page tables.
 *
 * The bootloader leaves a tree behind that maps everything identity-mapped and
 * also at the HHDM offset. We build a fresh tree with only two things in it:
 *   1. HHDM: all physical memory at hhdm_offset, 1 GiB pages, RW
 *   2. kernel image at its link address, 4 KiB pages
 * Then we load CR3. Address 0 stops being readable at that moment.
 */

extern char __kernel_end[];

#define PAGE 4096ull
#define GiB  (1ull << 30)

#define PTE_P     (1ull << 0)
#define PTE_W     (1ull << 1)
#define PTE_U     (1ull << 2)
#define PTE_PS    (1ull << 7)
#define PTE_OWN   (1ull << 9)   /* 软件位：这一页是内核替用户分配的，退出时要还 */
#define PTE_PCD   (1ull << 4)   /* 关缓存：MMIO 寄存器 */
#define PTE_NX    (1ull << 63)  /* 第十七批：W^X，开了 EFER.NXE 之后才有效 */
#define PTE_PWT   (1ull << 3)   /* 写直达 */
#define PTE_PAT   (1ull << 7)   /* 页级 PAT：配合 IA32_PAT.entry4 = WC，给帧缓冲用 */
#define PTE_ADDR  0x000ffffffffff000ull

static uint64_t g_hhdm;
static uint64_t g_pml4_phys;
static uint64_t g_tables;
static uint64_t g_limit;
static uint64_t g_kvirt, g_kphys, g_klen;

static inline uint64_t *at(uint64_t phys) {
    return (uint64_t *)(phys + g_hhdm);
}

static uint64_t alloc_table(void) {
    uint64_t p = pmm_alloc_page();
    if (p == 0) {
        panic("vmm: out of memory for page tables");
    }
    uint64_t *t = at(p);
    for (int i = 0; i < 512; i++) {
        t[i] = 0;
    }
    g_tables++;
    return p;
}

static uint64_t next_level(uint64_t *entry) {
    if ((*entry & PTE_P) == 0) {
        uint64_t phys = alloc_table();
        *entry = phys | PTE_P | PTE_W;
    }
    return *entry & PTE_ADDR;
}

static void map_page(uint64_t *pml4, uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t *pdpt = at(next_level(&pml4[(virt >> 39) & 511]));
    uint64_t *pd   = at(next_level(&pdpt[(virt >> 30) & 511]));
    uint64_t *pt   = at(next_level(&pd[(virt >> 21) & 511]));
    pt[(virt >> 12) & 511] = (phys & PTE_ADDR) | flags | PTE_P;
}

/* 第二十批：写合并。帧缓冲是 MMIO，逐像素 UC 写慢到没法用；
 * 把 IA32_PAT 的第 4 项设成 WC，再用 PTE_PAT 指过去，顺序大块写才能跑满带宽。 */
static void enable_pat_wc(void) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(d & (1u << 16))) {
        kprintf("[vmm] pat: cpu does not expose it, fb stays uncached\n");
        return;
    }
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0x277));
    /* entry0..3 = WB/WT/UC-/UC，entry4 改 WC(0x01) */
    uint64_t v = ((uint64_t)hi << 32) | lo;
    v = (v & ~(0x7ull << 32)) | (0x01ull << 32);
    __asm__ volatile("wrmsr" : : "a"((uint32_t)v), "d"((uint32_t)(v >> 32)), "c"(0x277));
    kprintf("[vmm] pat: fb pages will be write-combining\n");
}

static uint64_t next_level_user(uint64_t *entry);

/* 帧缓冲专用：写合并、不要缓存行回写，一次 memcpy 直达显存 */
void vmm_map_user_fb(uint64_t pml4_phys, uint64_t virt, uint64_t phys) {
    uint64_t *pml4 = at(pml4_phys);
    uint64_t *pdpt = at(next_level_user(&pml4[(virt >> 39) & 511]));
    uint64_t *pd = at(next_level_user(&pdpt[(virt >> 30) & 511]));
    uint64_t *pt = at(next_level_user(&pd[(virt >> 21) & 511]));
    pt[(virt >> 12) & 511] = (phys & PTE_ADDR) | PTE_P | PTE_W | PTE_U | PTE_PAT;
}

/* 用户页走的这条链路上，每一级都要带 U 位，否则 CPL3 取指就 #PF */
static uint64_t next_level_user(uint64_t *entry) {
    if ((*entry & PTE_P) == 0) {
        uint64_t phys = alloc_table();
        *entry = phys | PTE_P | PTE_W | PTE_U | PTE_OWN;
    } else {
        *entry |= PTE_U;
    }
    return *entry & PTE_ADDR;
}

static void enable_nx(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdmsr" : "=a"(lo), "=d"(hi) : "c"(0xC0000080));
    if ((lo & (1u << 11)) == 0) {
        lo |= (1u << 11); /* EFER.NXE */
        __asm__ volatile("wrmsr" : : "a"(lo), "d"(hi), "c"(0xC0000080));
    }
}

/* 第十七批安全层：SMEP —— 内核态禁止执行用户页里的东西，ROP 上去就 #PF */
static void enable_smep(void) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(1), "c"(0));
    if (!(c & (1u << 7))) { /* CPUID.1:ECX[7] = SMEP 支持（TCG 老版本不暴露这一位） */
        kprintf("[vmm] smep: cpu does not expose it, skipped\n");
        return;
    }
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ull << 20);
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4));
    kprintf("[vmm] smep on\n");
}

/* 第十七批安全层追加：SMAP —— 内核态碰用户页要显式开窗（stac/clac）。
 * 内核里所有用户内存访问都已经走 hhdm 物理地址，所以这里只需要把开关打开。 */
static void enable_smap(void) {
    uint32_t a, b, c, d;
    __asm__ volatile("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "a"(7), "c"(0));
    if (!(b & (1u << 20))) { /* CPUID.(7,0):EBX[20] = SMAP */
        kprintf("[vmm] smap: cpu does not expose it, skipped\n");
        return;
    }
    uint64_t cr4;
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ull << 21);
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4));
    kprintf("[vmm] smap on\n");
}

/* 用户态要跑浮点：B.L. 的数字只有一种——双精度。
 * 不打开 FPU/SSE，ring3 的第一条 SSE 指令就是 #UD。 */
static void enable_sse(void) {
    uint64_t cr0, cr4;
    __asm__ volatile("mov %%cr0, %0" : "=r"(cr0));
    cr0 &= ~((1ull << 2) | (1ull << 3));   /* EM=0 TS=0 */
    cr0 |= (1ull << 1) | (1ull << 5);      /* MP=1 NE=1 */
    __asm__ volatile("mov %0, %%cr0" : : "r"(cr0));
    __asm__ volatile("mov %%cr4, %0" : "=r"(cr4));
    cr4 |= (1ull << 9) | (1ull << 10);     /* OSFXSR, OSXMMEXCPT */
    __asm__ volatile("mov %0, %%cr4" : : "r"(cr4));
    __asm__ volatile("fninit");
    kprintf("[vmm] sse/fpu on, ring3 可以跑浮点\n");
}

void vmm_init(void) {
    g_hhdm = hhdm_offset();
    enable_nx();
    enable_smep();
    enable_smap();
    enable_sse();
    enable_pat_wc();

    /* everything RAM, plus the framebuffer which lives up in MMIO space */
    uint64_t top = pmm_highest_usable();
    uint64_t fb_addr = 0, fb_len = 0;
    if (fb_phys_range(&fb_addr, &fb_len)) {
        uint64_t fb_end = (fb_addr - g_hhdm) + fb_len; /* fb address is a virtual one */
        if (fb_end > top) {
            top = fb_end;
        }
    }

    g_limit = ((top + GiB - 1) / GiB) * GiB;
    if (g_limit > 4 * GiB) {
        g_limit = 4 * GiB; /* the pmm bitmap stops there too */
    }

    g_pml4_phys = alloc_table();
    uint64_t *pml4 = at(g_pml4_phys);

    /* 1. HHDM, 1 GiB per entry */
    {
        uint64_t pdpt_phys = alloc_table();
        uint64_t *pdpt = at(pdpt_phys);
        pml4[(g_hhdm >> 39) & 511] = pdpt_phys | PTE_P | PTE_W;
        for (uint64_t i = 0; i < g_limit / GiB; i++) {
            pdpt[i] = (i * GiB) | PTE_P | PTE_W | PTE_PS;
        }
    }

    /* 2. kernel image */
    {
        uint64_t kphys = 0, kvirt = 0;
        if (!pmm_kernel_phys(&kphys, &kvirt)) {
            panic("vmm: no executable address info");
        }
        g_kvirt = kvirt;
        g_kphys = kphys;
        g_klen = ((uint64_t)__kernel_end - g_kvirt + PAGE - 1) / PAGE * PAGE;
        for (uint64_t off = 0; off < g_klen; off += PAGE) {
            map_page(pml4, g_kvirt + off, g_kphys + off, PTE_W);
        }
    }

    /* 3. no identity map in this tree: address 0 dies here */
    write_cr3(g_pml4_phys);
}

/* 第十八批：把一段 MMIO（LAPIC / IOAPIC / 以后可能还有别的）映射到内核固定区。
 * 4 KiB 一页，supervisor RW、不可执行，缓存关掉（PCD）——这些寄存器不能乱缓存。 */
#define VMM_MMIO_BASE 0xffffb00000000000ull
#define VMM_MMIO_SLOT 0x10000ull /* 每段 MMIO 占 64 KiB 槽，互不重叠 */

static uint64_t g_mmio_slot;

uint64_t vmm_map_mmio(uint64_t phys, uint64_t len) {
    if (!g_pml4_phys || len == 0 || len > 0x100000) {
        return 0;
    }
    uint64_t va_base = VMM_MMIO_BASE + g_mmio_slot * VMM_MMIO_SLOT;
    g_mmio_slot++;
    uint64_t start = phys & ~0xFFFull;
    uint64_t off_in_page = phys - start;
    uint64_t end = (phys + len + 0xFFF) & ~0xFFFull;
    uint64_t va = va_base;
    for (uint64_t a = start; a < end; a += PAGE, va += PAGE) {
        map_page(at(g_pml4_phys), va, a, PTE_W | PTE_NX | PTE_PCD);
    }
    return va_base + off_in_page;
}

uint64_t vmm_pml4(void)   { return g_pml4_phys; }
uint64_t vmm_tables(void) { return g_tables; }
uint64_t vmm_limit(void)  { return g_limit; }
uint64_t vmm_kvirt(void)  { return g_kvirt; }
uint64_t vmm_kphys(void)  { return g_kphys; }
uint64_t vmm_klen(void)   { return g_klen; }

/* 用户页：4 KiB，U|W，各级表项都带 U */
void vmm_map_user(uint64_t virt, uint64_t phys) {
    uint64_t *pml4 = at(g_pml4_phys);
    uint64_t *pdpt = at(next_level_user(&pml4[(virt >> 39) & 511]));
    uint64_t *pd   = at(next_level_user(&pdpt[(virt >> 30) & 511]));
    uint64_t *pt   = at(next_level_user(&pd[(virt >> 21) & 511]));
    pt[(virt >> 12) & 511] = (phys & PTE_ADDR) | PTE_P | PTE_W | PTE_U;
    invalidate_page(virt);
}

uint64_t vmm_unmap_in(uint64_t pml4_phys, uint64_t virt) {
    uint64_t *pml4 = at(pml4_phys);
    uint64_t e = pml4[(virt >> 39) & 511];
    if ((e & PTE_P) == 0) {
        return 0;
    }
    uint64_t *pdpt = at(e & PTE_ADDR);
    e = pdpt[(virt >> 30) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_PS)) {
        return 0;
    }
    uint64_t *pd = at(e & PTE_ADDR);
    e = pd[(virt >> 21) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_PS)) {
        return 0;
    }
    uint64_t *pt = at(e & PTE_ADDR);
    uint64_t idx = (virt >> 12) & 511;
    uint64_t phys = pt[idx] & PTE_ADDR;
    pt[idx] = 0;
    invalidate_page(virt);
    return phys;
}

void vmm_unmap_user(uint64_t virt) {
    uint64_t *pml4 = at(g_pml4_phys);
    uint64_t e = pml4[(virt >> 39) & 511];
    if ((e & PTE_P) == 0) {
        return;
    }
    uint64_t *pdpt = at(e & PTE_ADDR);
    e = pdpt[(virt >> 30) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_PS)) {
        return;
    }
    uint64_t *pd = at(e & PTE_ADDR);
    e = pd[(virt >> 21) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_PS)) {
        return;
    }
    uint64_t *pt = at(e & PTE_ADDR);
    pt[(virt >> 12) & 511] = 0;
    invalidate_page(virt);
}

/* 内核替用户读缓冲时要先把用户虚拟地址翻成物理地址，再经 HHDM 访问 */
uint64_t vmm_user_phys(uint64_t virt) {
    uint64_t *pml4 = at(g_pml4_phys);
    uint64_t e = pml4[(virt >> 39) & 511];
    if ((e & PTE_P) == 0) {
        return 0;
    }
    uint64_t *pdpt = at(e & PTE_ADDR);
    e = pdpt[(virt >> 30) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_PS)) {
        return 0;
    }
    uint64_t *pd = at(e & PTE_ADDR);
    e = pd[(virt >> 21) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_PS)) {
        return 0;
    }
    uint64_t *pt = at(e & PTE_ADDR);
    e = pt[(virt >> 12) & 511];
    if ((e & PTE_P) == 0) {
        return 0;
    }
    /* b20：内核替用户拷数据时，只认真正属于用户的页。
     * 用户 CR3 里也挂着内核堆、MMIO 那些 4 KiB 映射，少了这一句，
     * ring3 传个内核地址进来就能把内核堆当自己的缓冲区读写了。 */
    if ((e & PTE_U) == 0) {
        return 0;
    }
    return (e & PTE_ADDR) | (virt & 0xFFF);
}

/* QK 0.3：把某个用户地址的叶子 PTE 原样交出来（只认 P|U 都有的页）。
 * uva_check 靠它判断"存在不可写"和"带 CoW 标记可写"，页面翻译以外
 * 不再需要别的地方自己翻页表。 */
int vmm_user_pte(uint64_t pml4_phys, uint64_t uva, uint64_t *out) {
    if (out) {
        *out = 0;
    }
    if (!pml4_phys) {
        pml4_phys = read_cr3();
    }
    uint64_t *pml4 = at(pml4_phys);
    uint64_t e = pml4[(uva >> 39) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_PS)) {
        return -1;
    }
    uint64_t *pdpt = at(e & PTE_ADDR);
    e = pdpt[(uva >> 30) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_PS)) {
        return -1;
    }
    uint64_t *pd = at(e & PTE_ADDR);
    e = pd[(uva >> 21) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_PS)) {
        return -1;
    }
    uint64_t *pt = at(e & PTE_ADDR);
    e = pt[(uva >> 12) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_U) == 0) {
        return -1;
    }
    if (out) {
        *out = e;
    }
    return 0;
}

int vmm_mapped(uint64_t virt) {
    uint64_t *pml4 = at(g_pml4_phys);
    uint64_t e = pml4[(virt >> 39) & 511];
    if ((e & PTE_P) == 0) {
        return 0;
    }
    uint64_t *pdpt = at(e & PTE_ADDR);
    e = pdpt[(virt >> 30) & 511];
    if ((e & PTE_P) == 0) {
        return 0;
    }
    if (e & PTE_PS) {
        return 1;
    }
    uint64_t *pd = at(e & PTE_ADDR);
    e = pd[(virt >> 21) & 511];
    if ((e & PTE_P) == 0) {
        return 0;
    }
    if (e & PTE_PS) {
        return 1;
    }
    uint64_t *pt = at(e & PTE_ADDR);
    e = pt[(virt >> 12) & 511];
    return (e & PTE_P) != 0;
}

/* ---------- 第五批：内核堆映射与每任务独立地址空间 ---------- */

void vmm_map_kernel(uint64_t virt, uint64_t phys) {
    uint64_t *pml4 = at(g_pml4_phys);
    map_page(pml4, virt, phys, PTE_W);
    invalidate_page(virt);
}

/* 新用户地址空间：PML4 新建，内核那几条（HHDM / 堆 / 内核映像）共享同一批
 * 下级表，用户区 PML4[0] 是空的。这样切 CR3 之后内核代码和数据照常可见。 */
uint64_t vmm_new_space(void) {
    uint64_t phys = alloc_table();
    uint64_t *np = at(phys);
    uint64_t *kp = at(g_pml4_phys);
    np[(g_hhdm >> 39) & 511] = kp[(g_hhdm >> 39) & 511];
    np[(VMM_HEAP_BASE >> 39) & 511] = kp[(VMM_HEAP_BASE >> 39) & 511];
    np[(VMM_MMIO_BASE >> 39) & 511] = kp[(VMM_MMIO_BASE >> 39) & 511]; /* LAPIC/IOAPIC 在中断里也要看得见 */
    np[511] = kp[511];
    return phys;
}

void vmm_map_user_at(uint64_t pml4_phys, uint64_t virt, uint64_t phys) {
    vmm_map_user_flags(pml4_phys, virt, phys, VMM_UP_RW | VMM_UP_NX);
}

/* flags: 见 k.h 的 VMM_UP_*；不给 X 就是 NX，不给 W 就是只读 */
void vmm_map_user_flags(uint64_t pml4_phys, uint64_t virt, uint64_t phys, uint64_t flags) {
    uint64_t *pml4 = at(pml4_phys);
    uint64_t *pdpt = at(next_level_user(&pml4[(virt >> 39) & 511]));
    uint64_t *pd = at(next_level_user(&pdpt[(virt >> 30) & 511]));
    uint64_t *pt = at(next_level_user(&pd[(virt >> 21) & 511]));
    uint64_t pte = (phys & PTE_ADDR) | PTE_P | PTE_U | PTE_OWN;
    if (flags & VMM_UP_RW) {
        pte |= PTE_W;
    }
    if (!(flags & VMM_UP_X)) {
        pte |= PTE_NX;
    }
    if (flags & VMM_UP_PCD) {
        pte |= PTE_PCD;
    }
    pt[(virt >> 12) & 511] = pte;
}

/* 共享内存那种"别人的页"，映射时不能打 OWN，否则退出时把别人的页还给分配器 */
void vmm_map_user_shared(uint64_t pml4_phys, uint64_t virt, uint64_t phys) {
    uint64_t *pml4 = at(pml4_phys);
    uint64_t *pdpt = at(next_level_user(&pml4[(virt >> 39) & 511]));
    uint64_t *pd = at(next_level_user(&pdpt[(virt >> 30) & 511]));
    uint64_t *pt = at(next_level_user(&pd[(virt >> 21) & 511]));
    pt[(virt >> 12) & 511] = (phys & PTE_ADDR) | PTE_P | PTE_W | PTE_U;
}

/* 进程退出：把它自己那套用户页和页表全还回去（OWN 位说了算） */
void vmm_destroy_space(uint64_t pml4_phys) {
    if (!pml4_phys || pml4_phys == g_pml4_phys) {
        return;
    }
    uint64_t *pml4 = at(pml4_phys);
    for (int i = 0; i < 256; i++) { /* 只扫用户半边，内核映射共享，不许动 */
        uint64_t pe = pml4[i];
        if ((pe & PTE_P) == 0 || (pe & PTE_PS)) {
            continue;
        }
        uint64_t *pdpt = at(pe & PTE_ADDR);
        for (int j = 0; j < 512; j++) {
            uint64_t pde1 = pdpt[j];
            if ((pde1 & PTE_P) == 0 || (pde1 & PTE_PS)) {
                continue;
            }
            uint64_t *pd = at(pde1 & PTE_ADDR);
            for (int k = 0; k < 512; k++) {
                uint64_t pde2 = pd[k];
                if ((pde2 & PTE_P) == 0 || (pde2 & PTE_PS)) {
                    continue;
                }
                uint64_t *pt = at(pde2 & PTE_ADDR);
                for (int m = 0; m < 512; m++) {
                    uint64_t pte = pt[m];
                    if ((pte & PTE_P) && (pte & PTE_OWN)) {
                        uint64_t ph = pte & PTE_ADDR;
                        if (!cow_release_page(ph)) { /* 还有人看着就先别还 */
                            pmm_free_page(ph);
                        }
                    }
                }
                if (pde2 & PTE_OWN) {
                    pmm_free_page(pde2 & PTE_ADDR);
                }
            }
            if (pde1 & PTE_OWN) {
                pmm_free_page(pde1 & PTE_ADDR);
            }
        }
        if (pe & PTE_OWN) {
            pmm_free_page(pe & PTE_ADDR);
        }
    }
    pmm_free_page(pml4_phys);
}

uint64_t vmm_user_phys_at(uint64_t pml4_phys, uint64_t virt) {
    uint64_t *pml4 = at(pml4_phys);
    uint64_t e = pml4[(virt >> 39) & 511];
    if ((e & PTE_P) == 0) {
        return 0;
    }
    uint64_t *pdpt = at(e & PTE_ADDR);
    e = pdpt[(virt >> 30) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_PS)) {
        return 0;
    }
    uint64_t *pd = at(e & PTE_ADDR);
    e = pd[(virt >> 21) & 511];
    if ((e & PTE_P) == 0 || (e & PTE_PS)) {
        return 0;
    }
    uint64_t *pt = at(e & PTE_ADDR);
    e = pt[(virt >> 12) & 511];
    if ((e & PTE_P) == 0) {
        return 0;
    }
    /* b20：内核替用户拷数据时，只认真正属于用户的页。
     * 用户 CR3 里也挂着内核堆、MMIO 那些 4 KiB 映射，少了这一句，
     * ring3 传个内核地址进来就能把内核堆当自己的缓冲区读写了。 */
    if ((e & PTE_U) == 0) {
        return 0;
    }
    return (e & PTE_ADDR) | (virt & 0xFFF);
}

/* 把一段用户内存当成内核可读的指针：一次一页，够 syscall 拷参数用 */
int vmm_copy_from_user(uint64_t pml4_phys, void *dst, uint64_t uva, uint32_t len) {
    /* 先过统一校验：存在性、内核半边、回绕、逐页 U 位 */
    if (uva_check(pml4_phys, uva, len, 0) < 0) {
        return -1;
    }
    uint8_t *out = (uint8_t *)dst;
    uint32_t done = 0;
    while (done < len) {
        uint64_t va = uva + done;
        uint64_t pa = pml4_phys ? vmm_user_phys_at(pml4_phys, va) : vmm_user_phys(va);
        if (pa == 0) {
            return -1;
        }
        uint32_t chunk = 4096 - (uint32_t)(va & 0xFFF);
        if (chunk > len - done) {
            chunk = len - done;
        }
        const uint8_t *src = (const uint8_t *)(pa + g_hhdm);
        for (uint32_t i = 0; i < chunk; i++) {
            out[done + i] = src[i];
        }
        done += chunk;
    }
    return 0;
}

int vmm_copy_to_user(uint64_t pml4_phys, uint64_t uva, const void *src, uint32_t len) {
    /* 写方向要连 W 位一起查：只读页当输出缓冲是犯规，以前这里照写 */
    if (uva_check(pml4_phys, uva, len, 1) < 0) {
        return -1;
    }
    const uint8_t *in = (const uint8_t *)src;
    uint32_t done = 0;
    while (done < len) {
        uint64_t va = uva + done;
        uint64_t pa = pml4_phys ? vmm_user_phys_at(pml4_phys, va) : vmm_user_phys(va);
        if (pa == 0) {
            return -1;
        }
        uint32_t chunk = 4096 - (uint32_t)(va & 0xFFF);
        if (chunk > len - done) {
            chunk = len - done;
        }
        /* 共享页先拆开，不然内核这一写就写进了父进程那份 */
        if (cow_private_before_write(pml4_phys, va) < 0) {
            return -1;
        }
        pa = pml4_phys ? vmm_user_phys_at(pml4_phys, va) : vmm_user_phys(va);
        uint8_t *dst = (uint8_t *)(pa + g_hhdm);
        for (uint32_t i = 0; i < chunk; i++) {
            dst[i] = in[done + i];
        }
        done += chunk;
    }
    return 0;
}
