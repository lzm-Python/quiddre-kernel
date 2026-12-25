/* 内核侧网络环：建环、把环映射进 netd、按帧弹给 TCP 层（b54） */

#include "k.h"
#include "io.h"
#include "../include/qknetring.h"
#include "../include/qknet.h"

static struct qk_ring_hdr *g_hdr;
static uint8_t *g_slots;
static uint64_t g_phys;
static int g_ready;

int netring_setup(void) {
    if (g_ready) {
        return 1;
    }
    uint64_t phys = pmm_alloc_contig(QK_RING_PAGES);
    if (!phys) {
        kprintf("[ring] no contig memory for %u pages\n", QK_RING_PAGES);
        return 0;
    }
    uint8_t *z = (uint8_t *)(phys + hhdm_offset());
    for (uint64_t i = 0; i < (uint64_t)QK_RING_PAGES * 4096ull; i++) {
        z[i] = 0;
    }
    g_phys = phys;
    g_hdr = (struct qk_ring_hdr *)z;
    g_hdr->cap = QK_RING_SLOTS;
    g_slots = z + QK_RING_HDR_PG;
    g_ready = 1;
    kprintf("[ring] %u slots, %u KiB at phys %p\n", QK_RING_SLOTS,
            (unsigned)((QK_RING_PAGES * 4096u) / 1024), (void *)phys);
    return 1;
}

uint64_t netring_map_user(uint64_t pml4) {
    if (!g_ready || !pml4) {
        return 0;
    }
    for (uint32_t p = 0; p < QK_RING_PAGES; p++) {
        if (vmm_user_phys_at(pml4, QK_RING_USER_VA + (uint64_t)p * 4096) == 0) {
            vmm_map_user_shared(pml4, QK_RING_USER_VA + (uint64_t)p * 4096,
                                g_phys + (uint64_t)p * 4096);
        }
    }
    return QK_RING_USER_VA;
}

int netring_ready(void) { return g_ready; }

/* 从环里弹一帧；0 = 空 */
int netring_pop(uint8_t *out, int max) {
    if (!g_ready) {
        return 0;
    }
    unsigned head = g_hdr->head;
    if (head == g_hdr->tail) {
        return 0;
    }
    uint8_t *slot = g_slots + (uint64_t)(head % QK_RING_SLOTS) * QK_RING_SLOT;
    unsigned len = *(unsigned int *)slot;
    if ((int)len > max) {
        len = (unsigned)max;
    }
    if (len > QK_RING_FRAME) {
        len = QK_RING_FRAME;
    }
    for (unsigned i = 0; i < len; i++) {
        out[i] = slot[4 + i];
    }
    __asm__ volatile("" ::: "memory");
    g_hdr->head = head + 1;
    return (int)len;
}

/* 环里还有没有帧（b55：决定要不要睡） */
int netring_have(void) {
    return g_ready && g_hdr->head != g_hdr->tail;
}

/* 等待通道：netd 每投一帧叫一次，内核就睡在这上面 */
uint64_t netring_chan(void) { return (uint64_t)(uintptr_t)&g_ready; }

/* b55 统计：net_wait 睡下去的次数 / 被 netd 叫醒的次数 */
static unsigned g_slept, g_woken;
void netring_note_sleep(void) { g_slept++; }
void netring_note_wake(int n) { if (n > 0) g_woken += (unsigned)n; }
unsigned netring_polls(void) { return g_ready ? g_hdr->from_service : 0; }

unsigned netring_slept(void) { return g_slept; }
unsigned netring_woken(void) { return g_woken; }

unsigned netring_pushed(void) { return g_ready ? g_hdr->to_kernel : 0; }
unsigned netring_dropped(void) { return g_ready ? g_hdr->dropped : 0; }
