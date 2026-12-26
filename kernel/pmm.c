#include "k.h"
#include "io.h"
#include <limine.h>

extern volatile uint64_t limine_base_revision[3];
extern char __kernel_end[];

static volatile struct limine_memmap_request memmap_request = {
    .id = LIMINE_MEMMAP_REQUEST_ID,
    .revision = 0,
};

static volatile struct limine_executable_address_request exec_addr_request = {
    .id = LIMINE_EXECUTABLE_ADDRESS_REQUEST_ID,
    .revision = 0,
};

#define PMM_MAX_PAGES (1u << 20) /* 4 GiB addressable by the bitmap */
#define PAGE_SIZE 4096ull

static uint8_t g_bitmap[PMM_MAX_PAGES / 8];
static uint64_t g_pages_used;
static uint64_t g_pages_total;
static uint64_t g_highest;

static void bit_set(uint64_t i) {
    g_bitmap[i >> 3] |= (uint8_t)(1u << (i & 7));
}

static void bit_clear(uint64_t i) {
    g_bitmap[i >> 3] &= (uint8_t)~(1u << (i & 7));
}

static int bit_test(uint64_t i) {
    return (g_bitmap[i >> 3] >> (i & 7)) & 1;
}

static void mark_range_used(uint64_t base, uint64_t len) {
    uint64_t first = base / PAGE_SIZE;
    uint64_t last = (base + len + PAGE_SIZE - 1) / PAGE_SIZE;
    if (last > g_pages_total) {
        last = g_pages_total;
    }
    for (uint64_t i = first; i < last; i++) {
        if (!bit_test(i)) {
            bit_set(i);
            g_pages_used++;
        }
    }
}

static void mark_range_free(uint64_t base, uint64_t len) {
    uint64_t first = (base + PAGE_SIZE - 1) / PAGE_SIZE;
    uint64_t last = (base + len) / PAGE_SIZE;
    if (last > g_pages_total) {
        last = g_pages_total;
    }
    for (uint64_t i = first; i < last; i++) {
        if (bit_test(i)) {
            bit_clear(i);
            g_pages_used--;
        }
    }
}

void pmm_init(void) {
    struct limine_memmap_response *mm = memmap_request.response;
    if (mm == NULL) {
        panic("no memory map from bootloader");
    }

    uint64_t highest = 0;
    for (uint64_t i = 0; i < mm->entry_count; i++) {
        struct limine_memmap_entry *e = mm->entries[i];
        uint64_t top = e->base + e->length;
        if (e->type == LIMINE_MEMMAP_USABLE && top > highest) {
            highest = top;
        }
    }
    g_highest = highest;
    g_pages_total = highest / PAGE_SIZE;
    if (g_pages_total > PMM_MAX_PAGES) {
        g_pages_total = PMM_MAX_PAGES;
    }

    for (uint64_t i = 0; i < sizeof(g_bitmap); i++) {
        g_bitmap[i] = 0xFF;
    }
    g_pages_used = g_pages_total;

    for (uint64_t i = 0; i < mm->entry_count; i++) {
        struct limine_memmap_entry *e = mm->entries[i];
        if (e->type == LIMINE_MEMMAP_USABLE) {
            mark_range_free(e->base, e->length);
        }
    }

    /* low 1 MiB is firmware / IVT / BDA territory, never hand it out */
    mark_range_used(0, 0x100000);

    /* our own image: reserve every physical page it occupies */
    struct limine_executable_address_response *ea = exec_addr_request.response;
    if (ea != NULL) {
        uint64_t kstart = ea->physical_base;
        uint64_t klen = (uint64_t)__kernel_end - ea->virtual_base;
        mark_range_used(kstart, klen);
    }
}

uint64_t pmm_alloc_page(void) {
    for (uint64_t i = 0; i < g_pages_total; i++) {
        if (!bit_test(i)) {
            bit_set(i);
            g_pages_used++;
            return i * PAGE_SIZE;
        }
    }
    return 0;
}

void pmm_free_page(uint64_t phys) {
    uint64_t i = phys / PAGE_SIZE;
    if (i < g_pages_total && bit_test(i)) {
        bit_clear(i);
        g_pages_used--;
    }
}

/* 连续 n 页：网卡的接收环必须是一段连续物理内存，单页分配凑不出来 */
uint64_t pmm_alloc_contig(uint64_t n) {
    if (n == 0 || n > g_pages_total) {
        return 0;
    }
    uint64_t run = 0, start = 0;
    for (uint64_t i = 0; i < g_pages_total; i++) {
        if (!bit_test(i)) {
            if (run == 0) {
                start = i;
            }
            run++;
            if (run == n) {
                for (uint64_t k = 0; k < n; k++) {
                    bit_set(start + k);
                    g_pages_used++;
                }
                return start * PAGE_SIZE;
            }
        } else {
            run = 0;
        }
    }
    return 0;
}

/* 归还一段连续物理页（b60）：dma_alloc 的对称操作。
 * 只按页号清位，不校验原先是不是同一段——所以调用方必须原样交出 alloc 时那一段。 */
void pmm_free_contig(uint64_t phys, uint64_t n) {
    uint64_t start = phys / PAGE_SIZE;
    if (n == 0 || start >= g_pages_total) {
        return;
    }
    for (uint64_t k = 0; k < n && start + k < g_pages_total; k++) {
        if (bit_test(start + k)) {
            bit_clear(start + k);
            g_pages_used--;
        }
    }
}

uint64_t pmm_free_pages(void) {
    return g_pages_total - g_pages_used;
}

uint64_t pmm_total_pages(void) {
    return g_pages_total;
}

uint64_t pmm_highest_usable(void) {
    return g_highest;
}

int pmm_kernel_phys(uint64_t *phys, uint64_t *virt) {
    struct limine_executable_address_response *ea = exec_addr_request.response;
    if (ea == NULL || phys == NULL || virt == NULL) {
        return 0;
    }
    *phys = ea->physical_base;
    *virt = ea->virtual_base;
    return 1;
}
