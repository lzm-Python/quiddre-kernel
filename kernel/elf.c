#include "k.h"

/*
 * QK 0.2 第五批 C：ELF64 加载器（每任务独立地址空间）
 *
 * 从 QFS 读整个文件进内核堆，为这次执行新建一张 PML4，按 PT_LOAD 一页一页
 * 分配物理页、拷数据、带 U 位映射，再在 0x2000000 下面搭三页栈，最后把任务
 * 和它自己的 CR3 一起交给调度器。任务跑在专属地址空间里，0x1000000 不再和
 * 别的程序互相踩。
 */

#define PT_LOAD     1
#define ELF_MAGIC   0x464C457Fu
#define ELFCLASS64  2
#define ELF_MACHINE 62 /* x86-64 */

#define USER_STACK_TOP  0x2000000ull
#define USER_STACK_PGS  8

struct elf64_ehdr {
    uint32_t magic;
    uint8_t  cls, data, version, osabi;
    uint8_t  pad[8];
    uint16_t type, machine;
    uint32_t version2;
    uint64_t entry, phoff, shoff;
    uint32_t flags;
    uint16_t ehsize, phentsize, phnum, shentsize, shnum, shstrndx;
} __attribute__((packed));

struct elf64_phdr {
    uint32_t type, flags;
    uint64_t offset, vaddr, paddr, filesz, memsz, align;
} __attribute__((packed));

static void page_zero_phys(uint64_t phys) {
    uint8_t *p = (uint8_t *)(phys + hhdm_offset());
    for (int i = 0; i < 4096; i++) {
        p[i] = 0;
    }
}

/* 从一块已经在内存里的镜像建出一个地址空间，不挂任务。
 * fork 之外的两种用法都靠它：普通 spawn（elf_load_blob_hold）和 exec（原地换壳）。 */
int elf_build_space(const char *name, const uint8_t *blob, uint64_t size,
                    uint64_t *pml4_out, uint64_t *entry_out, uint64_t *stack_out) {
    uint8_t *img = (uint8_t *)blob;
    uint64_t fsize = size;
    if (fsize < sizeof(struct elf64_ehdr)) {
        kprintf("[elf] %s: too small (%lu bytes)\n", name, (unsigned long)fsize);
        return -1;
    }

    struct elf64_ehdr *h = (struct elf64_ehdr *)img;
    if (h->magic != ELF_MAGIC || h->cls != ELFCLASS64 || h->machine != ELF_MACHINE) {
        kprintf("[elf] %s: not an ELF64 x86-64 (magic %08lx cls %u machine %u)\n",
                name, (unsigned long)h->magic, h->cls, h->machine);
        return -1;
    }
    if (h->phnum == 0 || h->phoff + (uint64_t)h->phnum * h->phentsize > fsize) {
        kprintf("[elf] %s: program headers outside the file\n", name);
        return -1;
    }

    uint64_t pml4 = vmm_new_space();
    kprintf("[elf] %s: %lu bytes, entry %p, %u phdrs, pml4 %p\n",
            name, (unsigned long)fsize, (void *)h->entry, h->phnum, (void *)pml4);

    int segs = 0;
    uint64_t pages = 0;
    for (uint32_t i = 0; i < h->phnum; i++) {
        struct elf64_phdr *p = (struct elf64_phdr *)(img + h->phoff + (uint64_t)i * h->phentsize);
        if (p->type != PT_LOAD || p->memsz == 0) {
            continue;
        }
        uint64_t vstart = p->vaddr & ~0xFFFull;
        uint64_t vend = (p->vaddr + p->memsz + 0xFFF) & ~0xFFFull;
        kprintf("[elf] seg%u: vaddr %p filesz %lu memsz %lu, %lu pages\n",
                i, (void *)p->vaddr, (unsigned long)p->filesz,
                (unsigned long)p->memsz, (unsigned long)((vend - vstart) / 4096));

        for (uint64_t vpg = vstart; vpg < vend; vpg += 4096) {
            /* 两个段可能共用同一页（.text 尾部接 .rodata 头部），已有映射就复用 */
            uint64_t phys = vmm_user_phys_at(pml4, vpg);
            if (phys == 0) {
                phys = pmm_alloc_page();
                if (phys == 0) {
                    kprintf("[elf] out of memory at %p\n", (void *)vpg);
                    /* 镜像归调用方：内嵌表里的 blob 绝不能 kfree */
                    return -1;
                }
                page_zero_phys(phys);
                uint64_t fl = 0;
                if (p->flags & 2) { /* PF_W */
                    fl |= VMM_UP_RW;
                }
                if (p->flags & 1) { /* PF_X */
                    fl |= VMM_UP_X;
                }
                vmm_map_user_flags(pml4, vpg, phys, fl);
            }
            uint64_t lo = vpg > p->vaddr ? vpg : p->vaddr;
            uint64_t hi = (vpg + 4096) < (p->vaddr + p->filesz)
                              ? (vpg + 4096)
                              : (p->vaddr + p->filesz);
            if (hi > lo) {
                const uint8_t *src = img + p->offset + (lo - p->vaddr);
                uint8_t *dst = (uint8_t *)(phys + hhdm_offset());
                for (uint64_t k = 0; k < hi - lo; k++) {
                    dst[(lo - vpg) + k] = src[k];
                }
            }
            pages++;
        }
        segs++;
    }

    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi)); /* 栈基址随手抖一下 */
    uint64_t stack_top = USER_STACK_TOP - (uint64_t)((lo >> 8) & 15) * 4096ull;

    for (int i = 0; i < USER_STACK_PGS; i++) {
        uint64_t v = stack_top - 4096ull * (i + 1);
        uint64_t phys = pmm_alloc_page();
        if (phys == 0) {
            kprintf("[elf] out of memory for stack\n");
            return -1;
        }
        page_zero_phys(phys);
        vmm_map_user_flags(pml4, v, phys, VMM_UP_RW | VMM_UP_NX);
        pages++;
    }
    kprintf("[elf] %s: %d segs, %lu pages, stack %p..%p\n",
            name, segs, (unsigned long)pages,
            (void *)(stack_top - 4096ull * USER_STACK_PGS), (void *)stack_top);

    if (pml4_out) {
        *pml4_out = pml4;
    }
    if (entry_out) {
        *entry_out = h->entry;
    }
    if (stack_out) {
        *stack_out = stack_top;
    }
    return 0;
}

/* 从一块已经在内存里的镜像装载并挂成一个任务：给内嵌的 fsd.qe 和普通程序共用 */
int elf_load_blob_hold(const char *name, const uint8_t *blob, uint64_t size,
                       uint64_t *pml4_out, int hold) {
    uint64_t pml4 = 0, entry = 0, stack_top = 0;
    if (elf_build_space(name, blob, size, &pml4, &entry, &stack_top) < 0) {
        return -1;
    }
    char task[16];
    int k = 0;
    for (; name[k] && k < 15; k++) {
        task[k] = name[k];
    }
    if (k > 3) {
        task[k - 3] = 0;
    }
    int t = sched_spawn_user_hold(task, entry, stack_top, pml4, hold);
    if (t < 0) {
        kprintf("[elf] no free task slot\n");
        vmm_destroy_space(pml4);
        return -1;
    }
    if (pml4_out) {
        *pml4_out = pml4;
    }
    mm_report(t);
    kprintf("[elf] task %d queued for %s, cr3 %p\n", t, name, (void *)pml4);
    return t;
}

/* 按名字从内嵌表里装：内核不再有文件系统，也没有"按名读盘"这条路 */
int elf_load_blob(const char *name, const uint8_t *blob, uint64_t size, uint64_t *pml4_out) {
    return elf_load_blob_hold(name, blob, size, pml4_out, 0);
}

int elf_run(const char *name) {
    uint64_t len = 0;
    const struct kblob *b = kblob_find(name, &len);
    if (!b) {
        kprintf("[elf] no built-in image named %s\n", name);
        return -1;
    }
    return elf_load_blob(b->name, b->start, len, 0);
}

/* 从一块调用者给的镜像装（sys_spawn_image 用，镜像是从 fsd 读出来的字节） */
int elf_run_image(const char *name, const uint8_t *img, uint64_t len) {
    return elf_load_blob(name, img, len, 0);
}

