#include "k.h"

/* QK 0.3：slab 分配器（第三刀补齐）
 *
 * 内核里大量分配都是几十到几百字节的小对象：句柄、临时缓冲、每轮的 IPC 包。
 * 全走堆的话，每次都要在空闲链表里从头摸一遍，切出来的碎片还越切越碎。
 *
 * 这里把 16..2048 按 2 倍切成 8 个尺寸类，每类按页（4 KiB）成板：
 *   - 一块板 = 一页，页内按类尺寸切槽，空槽串成单链（链表节点就放在槽自己身上，
 *     不额外吃内存）；
 *   - 分配 O(1)：取该类板上空闲链的头；板满了就从堆再要一页切成新板；
 *   - 释放 O(页数)：拿指针反查它落在哪块板（板表就是几条几十项的链），推回该板空闲链；
 *   - 一块板空了、且该类还有别的板，就把整页还给堆——小对象的碎片不会长驻。
 *
 * 代价写明白：反查是线性扫板表，不是页表数字段。板数量级在几十，扫得动；
 * 真到几百块板再上 hash。
 */

#define SLAB_CLASSES 8
#define SLAB_PAGE 4096

static const uint32_t g_cls[SLAB_CLASSES] = {16, 32, 64, 128, 256, 512, 1024, 2048};

/* 板头。板本身也是从堆里拿的一页，头就放在页首，槽从紧跟头之后开始切。 */
struct slab_page {
    struct slab_page *next;
    struct slab_page *free_list; /* 该板的空槽链 */
    uint16_t cls;                /* 尺寸类下标 */
    uint16_t cap;                /* 这块板一共切了几个槽 */
    uint16_t inuse;
    uint16_t pad;
};

static spin_t g_slab_lock = SPIN_INIT;
static struct slab_page *g_pages; /* 所有板，单链 */
static uint64_t g_page_count;
static uint64_t g_obj_count; /* 切出来的槽总数 */
static uint64_t g_inuse;     /* 正在用的槽数 */

static uint64_t page_base(struct slab_page *p) { return (uint64_t)p; }

static void *carve_new_page_locked(int cls) {
    struct slab_page *p = (struct slab_page *)heap_alloc(SLAB_PAGE);
    if (!p) {
        return 0;
    }
    uint64_t hdr = ((uint64_t)sizeof(struct slab_page) + 15) & ~15ull;
    uint32_t sz = g_cls[cls];
    uint16_t cap = (uint16_t)((SLAB_PAGE - hdr) / sz);
    if (cap == 0) {
        return 0;
    }
    p->cls = (uint16_t)cls;
    p->cap = cap;
    p->inuse = 0;
    p->pad = 0;
    p->next = g_pages;
    p->free_list = 0;
    uint8_t *base = (uint8_t *)p + hdr;
    for (int i = cap - 1; i >= 0; i--) {
        void *o = base + (uint64_t)i * sz;
        *(void **)o = p->free_list;
        p->free_list = (void *)o;
    }
    g_pages = p;
    g_page_count++;
    g_obj_count += cap;
    return p;
}

static struct slab_page *find_page_locked(void *ptr) {
    uint64_t a = (uint64_t)ptr;
    for (struct slab_page *p = g_pages; p; p = p->next) {
        uint64_t b = page_base(p);
        if (a >= b && a < b + SLAB_PAGE) {
            return p;
        }
    }
    return 0;
}

void slab_init(void) {
    /* 什么都不预切：第一笔小分配来了再长板。
     * 开机就切八类板的话，其中大半一辈子用不上，白占页。 */
    g_pages = 0;
    g_page_count = 0;
    g_obj_count = 0;
    g_inuse = 0;
}

static int cls_for(size_t size) {
    for (int i = 0; i < SLAB_CLASSES; i++) {
        if (size <= g_cls[i]) {
            return i;
        }
    }
    return -1;
}

void *slab_alloc(size_t size) {
    if (size == 0 || size > g_cls[SLAB_CLASSES - 1]) {
        return 0;
    }
    int cls = cls_for(size);
    if (cls < 0) {
        return 0;
    }
    uint64_t fl = spin_lock_irq(&g_slab_lock);
    struct slab_page *p = 0;
    for (struct slab_page *q = g_pages; q; q = q->next) {
        if (q->cls == cls && q->free_list) {
            p = q;
            break;
        }
    }
    if (!p) {
        /* 这一类没有空槽了：切一块新板（顺便让它排在表头，下一轮直接命中） */
        struct slab_page *np = carve_new_page_locked(cls);
        if (!np) {
            spin_unlock_irq(&g_slab_lock, fl);
            return 0;
        }
        p = np;
    }
    void *o = p->free_list;
    p->free_list = *(void **)o;
    p->inuse++;
    g_inuse++;
    spin_unlock_irq(&g_slab_lock, fl);
    return o;
}

int slab_owns(const void *ptr) {
    if (!ptr) {
        return 0;
    }
    uint64_t fl = spin_lock_irq(&g_slab_lock);
    int r = find_page_locked((void *)ptr) ? 1 : 0;
    spin_unlock_irq(&g_slab_lock, fl);
    return r;
}

void slab_free(void *ptr) {
    if (!ptr) {
        return;
    }
    uint64_t fl = spin_lock_irq(&g_slab_lock);
    struct slab_page *p = find_page_locked(ptr);
    if (!p) {
        spin_unlock_irq(&g_slab_lock, fl);
        kprintf("[slab] 释放了不属于 slab 的地址 %p，忽略\n", ptr);
        return;
    }
    *(void **)ptr = p->free_list;
    p->free_list = ptr;
    p->inuse--;
    g_inuse--;
    /* 板空了就还页，但至少留一块，免得马上又来一笔分配 */
    if (p->inuse == 0 && g_page_count > 1) {
        struct slab_page **pp = &g_pages;
        while (*pp && *pp != p) {
            pp = &(*pp)->next;
        }
        if (*pp == p) {
            *pp = p->next;
            g_page_count--;
            g_obj_count -= p->cap;
            heap_free(p);
        }
    }
    spin_unlock_irq(&g_slab_lock, fl);
}

void slab_stats(uint64_t *pages, uint64_t *objs, uint64_t *inuse) {
    uint64_t fl = spin_lock_irq(&g_slab_lock);
    if (pages) {
        *pages = g_page_count;
    }
    if (objs) {
        *objs = g_obj_count;
    }
    if (inuse) {
        *inuse = g_inuse;
    }
    spin_unlock_irq(&g_slab_lock, fl);
}

/* 开机自检：八类各拿一个、写满再读回、全放掉，确认切槽与反查都没错。
 * 返回 0 = 通过。 */
int slab_selftest(void) {
    void *p[SLAB_CLASSES];
    int ok = 1;
    for (int i = 0; i < SLAB_CLASSES; i++) {
        p[i] = slab_alloc(g_cls[i]);
        if (!p[i]) {
            ok = 0;
            break;
        }
        uint8_t *b = (uint8_t *)p[i];
        for (uint32_t k = 0; k < g_cls[i]; k++) {
            b[k] = (uint8_t)(k * 7 + i);
        }
    }
    for (int i = 0; i < SLAB_CLASSES; i++) {
        if (!p[i]) {
            continue;
        }
        uint8_t *b = (uint8_t *)p[i];
        for (uint32_t k = 0; k < g_cls[i]; k++) {
            if (b[k] != (uint8_t)(k * 7 + i)) {
                ok = 0;
            }
        }
        slab_free(p[i]);
    }
    uint64_t pages = 0, objs = 0, inuse = 0;
    slab_stats(&pages, &objs, &inuse);
    kprintf("[slab] 自检 %s：%d 类，%d 板，%d 槽，%d 在用\n", ok ? "通过" : "失败",
            SLAB_CLASSES, (int)pages, (int)objs, (int)inuse);
    return ok ? 0 : -1;
}
