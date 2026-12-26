/* QK 0.3 第三刀：用户指针统一校验（uva = user virtual address）
 *
 * 以前每条 syscall 自己翻页表：有的查了，有的只查了第一页，有的干脆没查；
 * 更麻烦的是"可写"从来没查过——ring3 把一个只读页（.rodata、代码页）当输出
 * 缓冲区递进来，内核照写不误，等于替用户把 W^X 撕了个口子。
 *
 * 这一版把所有用户地址都先过 uva_check：
 *   1. 长度 0 直接放行（合法空操作）
 *   2. uva + len 回绕 → 拒绝（不然 end 比 start 小，循环会跑飞）
 *   3. 落在内核半边（>= 0x0000800000000000）→ 拒绝（这是最常见的一类伪造指针）
 *   4. 逐页翻：必须存在、必须带 U 位（vmm_user_pte 就认这两条）
 *   5. 写方向还要看 W 位；带 CoW 标记的页算可写（写下去先复制一页）
 *
 * vmm_copy_from_user / vmm_copy_to_user / proc.c 的 user_mem 都从这里过，
 * 于是所有老 syscall 一次全部被覆盖，不用逐条改。
 */

#include "k.h"
#include "io.h"

#define UV_PTE_W   (1ull << 1)
#define UV_PTE_COW (1ull << 10)
#define UV_PAGE    4096ull
#define UV_USERMAX 0x0000800000000000ull /* 用户半边到此为止 */

static uint64_t g_checks;
static uint64_t g_denies;
static uint64_t g_wraps;
static uint64_t g_khalf;
static uint64_t g_pages;

int uva_check(uint64_t pml4, uint64_t uva, uint32_t len, int write) {
    if (len == 0) {
        return 0;
    }
    if (!pml4) {
        pml4 = read_cr3();
    }
    g_checks++;
    uint64_t end = uva + (uint64_t)len - 1;
    if (end < uva) {
        g_wraps++;
        g_denies++;
        return -1;
    }
    if (uva >= UV_USERMAX) {
        g_khalf++;
        g_denies++;
        return -1;
    }
    uint64_t last = end & ~(UV_PAGE - 1);
    for (uint64_t va = uva & ~(UV_PAGE - 1);; va += UV_PAGE) {
        uint64_t pte = 0;
        g_pages++;
        if (vmm_user_pte(pml4, va, &pte) < 0) {
            g_denies++;
            return -1;
        }
        if (write && !(pte & UV_PTE_W) && !(pte & UV_PTE_COW)) {
            g_denies++;
            return -1;
        }
        if (va >= last || va + UV_PAGE < va) {
            break;
        }
    }
    return 0;
}

/* 只查一页（给逐字节读字符串这种没法整段要求的场合） */
int uva_touch(uint64_t pml4, uint64_t uva, int write) {
    return uva_check(pml4, uva, 1, write);
}

int uva_stats_str(char *b, int max) {
    if (!b || max < 32) {
        return -1;
    }
    int n = 0;
    const char *tag[3] = {"checks ", " deny ", " wrap "};
    uint64_t val[3] = {g_checks, g_denies, g_wraps};
    for (int i = 0; i < 3; i++) {
        for (int k = 0; tag[i][k] && n < max - 1; k++) {
            b[n++] = tag[i][k];
        }
        char rev[24];
        int r = 0;
        uint64_t v = val[i];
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
    }
    const char *tail[2] = {" khalf ", " pages "};
    uint64_t tv[2] = {g_khalf, g_pages};
    for (int i = 0; i < 2; i++) {
        for (int k = 0; tail[i][k] && n < max - 1; k++) {
            b[n++] = tail[i][k];
        }
        char rev[24];
        int r = 0;
        uint64_t v = tv[i];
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
    }
    if (n < max - 1) {
        b[n++] = '\n';
    }
    b[n < max ? n : max - 1] = 0;
    return n;
}

/* 自证用：连着递三个坏指针，三个都必须被挡在门口 */
int uva_selftest(void) {
    int bad = 0;
    if (uva_check(read_cr3(), 0xffff900000000000ull, 16, 0) < 0) {
        bad++; /* 内核半边 */
    }
    if (uva_check(read_cr3(), 0x0000000000dead00ull, 16, 0) < 0) {
        bad++; /* 没映射 */
    }
    if (uva_check(read_cr3(), 0xffffffffffffff00ull, 64, 0) < 0) {
        bad++; /* 长度回绕 */
    }
    kprintf("[uva] 自检：%d/3 个坏指针被挡下（checks %lu deny %lu wrap %lu）\n",
            bad, (unsigned long)g_checks, (unsigned long)g_denies, (unsigned long)g_wraps);
    return bad == 3 ? 0 : -1;
}
