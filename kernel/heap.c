#include "k.h"

/*
 * QK 0.2 第五批 A：内核堆
 *
 * 虚拟区固定在 VMM_HEAP_BASE（PML4 索引和内核映像、HHDM 不重叠），页按需从
 * 物理分配器拿，一页一页接在后面映射，永不归还物理内存——内核堆回收只到
 * "块" 这一级，够用了。
 *
 * 块头 32 字节，按 16 字节对齐；首次适配 + 相邻合并。
 */

#define HEAP_MAX_BYTES (32ull * 1024 * 1024)

struct blk {
    uint32_t size;   /* 不含块头 */
    uint32_t free;
    struct blk *next;
    struct blk *prev;
};

static spin_t g_heap_lock = SPIN_INIT;
static struct blk *g_head;
static uint64_t g_end;      /* 已映射到的下一个地址 */
static uint64_t g_mapped;   /* 已映射字节数 */
static uint64_t g_used;     /* 已分配字节数（含块头） */
static uint64_t g_blocks;

static void heap_grow(void) {
    if (g_mapped >= HEAP_MAX_BYTES) {
        return;
    }
    uint64_t phys = pmm_alloc_page();
    if (phys == 0) {
        return;
    }
    vmm_map_kernel(g_end, phys);
    uint8_t *p = (uint8_t *)g_end;
    for (int i = 0; i < 4096; i++) {
        p[i] = 0;
    }
    struct blk *b = (struct blk *)g_end;
    b->size = 4096 - (uint32_t)sizeof(struct blk);
    b->free = 1;
    b->next = 0;
    b->prev = 0;

    if (!g_head) {
        g_head = b;
    } else {
        struct blk *t = g_head;
        while (t->next) {
            t = t->next;
        }
        t->next = b;
        b->prev = t;
        if (t->free && (uint8_t *)t + sizeof(struct blk) + t->size == (uint8_t *)b) {
            t->size += 4096;
            t->next = 0;
            b = t;
        }
    }
    g_end += 4096;
    g_mapped += 4096;
    g_blocks = 0;
}

static void *kmalloc_locked(size_t size) {
    if (size == 0) {
        return 0;
    }
    uint32_t need = (uint32_t)((size + 15) & ~15u);
    /* 一直长到装得下为止：一次只长一页，大请求要连长好几页 */
    for (;;) {
        for (struct blk *b = g_head; b; b = b->next) {
            if (!b->free || b->size < need) {
                continue;
            }
            if (b->size >= need + sizeof(struct blk) + 16) {
                struct blk *sp = (struct blk *)((uint8_t *)b + sizeof(struct blk) + need);
                sp->size = b->size - need - (uint32_t)sizeof(struct blk);
                sp->free = 1;
                sp->next = b->next;
                sp->prev = b;
                if (b->next) {
                    b->next->prev = sp;
                }
                b->next = sp;
                b->size = need;
            }
            b->free = 0;
            g_used += (uint64_t)b->size + sizeof(struct blk);
            return (uint8_t *)b + sizeof(struct blk);
        }
        if (g_mapped >= HEAP_MAX_BYTES) {
            return 0;
        }
        uint64_t before = g_mapped;
        heap_grow();
        if (g_mapped == before) {
            return 0;
        }
    }
}

void *heap_alloc(size_t size) {
    uint64_t fl = spin_lock_irq(&g_heap_lock);
    void *r = kmalloc_locked(size);
    spin_unlock_irq(&g_heap_lock, fl);
    return r;
}

void *kcalloc(size_t n, size_t size) {
    size_t total = n * size;
    void *p = kmalloc(total);
    if (!p) {
        return 0;
    }
    uint8_t *q = (uint8_t *)p;
    for (size_t i = 0; i < total; i++) {
        q[i] = 0;
    }
    return p;
}

void heap_free(void *ptr) {
    if (!ptr) {
        return;
    }
    struct blk *b = (struct blk *)((uint8_t *)ptr - sizeof(struct blk));
    b->free = 1;
    g_used -= (uint64_t)b->size + sizeof(struct blk);

    if (b->next && b->next->free &&
        (uint8_t *)b + sizeof(struct blk) + b->size == (uint8_t *)b->next) {
        struct blk *n = b->next;
        b->size += (uint32_t)sizeof(struct blk) + n->size;
        b->next = n->next;
        if (n->next) {
            n->next->prev = b;
        }
    }
    if (b->prev && b->prev->free &&
        (uint8_t *)b->prev + sizeof(struct blk) + b->prev->size == (uint8_t *)b) {
        struct blk *p = b->prev;
        p->size += (uint32_t)sizeof(struct blk) + b->size;
        p->next = b->next;
        if (b->next) {
            b->next->prev = p;
        }
    }
}

void heap_init(void) {
    g_head = 0;
    g_end = VMM_HEAP_BASE;
    g_mapped = 0;
    g_used = 0;
    g_blocks = 0;
    heap_grow();
}

uint64_t heap_used(void)   { return g_used; }
uint64_t heap_mapped(void) { return g_mapped; }

/* QK 0.3：小于等于 2 KiB 的分配走 slab（尺寸类切槽、O(1) 取用、空板还页），
 * 大块仍旧走上面这套首次适配的堆。kfree 先问 slab 这块地址归不归它管。 */
void *kmalloc(size_t size) {
    if (size && size <= 2048) {
        void *p = slab_alloc(size);
        if (p) {
            return p;
        }
    }
    return heap_alloc(size);
}

void kfree(void *ptr) {
    if (!ptr) {
        return;
    }
    if (slab_owns(ptr)) {
        slab_free(ptr);
        return;
    }
    heap_free(ptr);
}
