/* QK 0.3：syscall ABI 表
 *
 * 规矩很简单：编号一旦发出去就冻结，只往末尾追加，中间不插队、不复用。
 * 以前每次加功能都要翻 proc.c 看有没有撞号，这张表就是那份"发过的号"。
 * ring3 可以用 abi_info（72 号）把它读出来，用户态不用再靠猜。
 */

#include "k.h"

#define ABI_MAX 96

struct abi_ent {
    const char *name;
};

/* 下标就是编号；空字符串表示这个号还没发出去，不许再用 */
static const char *const g_abi[ABI_MAX] = {
    /* 0 */ "read",
    /* 1 */ "write",
    /* 2 */ "exit",
    /* 3 */ "open",
    /* 4 */ "close",
    /* 5 */ "unlink",
    /* 6 */ "pipe",
    /* 7 */ "shm",
    /* 8 */ "spawn",
    /* 9 */ "sendfd",
    /* 10 */ "recvfd",
    /* 11 */ "svc_register",
    /* 12 */ "svc_connect",
    /* 13 */ "set_nonblock",
    /* 14 */ "sleep",
    /* 15 */ "surface",
    /* 16 */ "screen_map",
    /* 17 */ "screen_release",
    /* 18 */ "",
    /* 19 */ "",
    /* 20 */ "",
    /* 21 */ "display",
    /* 22 */ "tasks",
    /* 23 */ "spawn_image",
    /* 24 */ "wait",
    /* 25 */ "setprio",
    /* 26 */ "futex",
    /* 27 */ "args",
    /* 28 */ "time",
    /* 29 */ "power",
    /* 30 */ "pci",
    /* 31 */ "cap_admin",
    /* 32 */ "cap_check",
    /* 33 */ "brk",
    /* 34 */ "fs_key",
    /* 35 */ "klog",
    /* 36 */ "mmap",
    /* 37 */ "munmap",
    /* 38 */ "getuid",
    /* 39 */ "setuid",
    /* 40 */ "thread",
    /* 41 */ "kill",
    /* 42 */ "clock",
    /* 43 */ "readdir",
    /* 44 */ "blob",
    /* 45 */ "ahci",
    /* 46 */ "https(退役)",
    /* 47 */ "",
    /* 48 */ "",
    /* 49 */ "",
    /* 50 */ "",
    /* 51 */ "",
    /* 52 */ "",
    /* 53 */ "disp_info",
    /* 54 */ "disp_fill",
    /* 55 */ "disp_copy",
    /* 56 */ "disp_flush",
    /* 57 */ "mmio_map",
    /* 58 */ "mouse_info",
    /* 59 */ "edid_info",
    /* 60 */ "modes_info",
    /* 61 */ "pci_nic",
    /* 62 */ "dma_alloc",
    /* 63 */ "uptime_ms",
    /* 64 */ "net_ring",
    /* 65 */ "net_wake",
    /* 66 */ "net_ring_wait",
    /* 67 */ "dev_enum",
    /* 68 */ "dev_claim",
    /* 69 */ "dev_irq_open",
    /* 70 */ "dev_irq_ack",
    /* 71 */ "dev_release",
    /* 72 */ "abi_info",
    /* 73 */ "fork",
    /* 74 */ "net_call",
    /* 75 */ "fd_stats",
    /* 76 */ "slab_stats",
    /* 77 */ "dma_free",
    /* 78 */ "uva_stats",
    /* 79 */ "mm_info",
    /* 80 */ "exec",
    /* 81 */ "ldev_claim",
    /* 82 */ "kbd_feed",
    /* 83 */ "ldev_stats",
    /* 84 */ "mouse_feed",
    /* 85 */ "kbd_inject",
    /* 86 */ "mouse_inject",
    /* 87 */ "surface_grab",
    /* 88 */ "surface_list",
    /* 89 */ "map_at",
    /* 90 */ "abi_find",
};

int abi_count(void) { return ABI_MAX; }

/* 按名字反查编号。命中返回号；没这个名字返回 -2；名字本身不合法返回 -1。
 * len 是名字长度（不含结尾 0），name 已经在内核缓冲区里，不是用户指针。 */
int abi_find(const char *name, int len) {
    if (!name || len <= 0 || len > 38) {
        return -1;
    }
    for (int i = 0; i < ABI_MAX; i++) {
        const char *n = g_abi[i];
        if (!n || !n[0]) {
            continue;
        }
        int k = 0;
        while (k < len && n[k] && n[k] == name[k]) {
            k++;
        }
        if (k == len && n[k] == 0) {
            return i;
        }
    }
    return -2;
}

/* 一行一个： "nr name"；空号写成 "nr -" */
int abi_dump(char *b, int max) {
    int n = 0;
    for (int i = 0; i < ABI_MAX; i++) {
        char num[8];
        int k = 0;
        int v = i;
        if (v == 0) {
            num[k++] = '0';
        }
        char rev[8];
        int r = 0;
        while (v > 0 && r < 7) {
            rev[r++] = (char)('0' + v % 10);
            v /= 10;
        }
        while (r > 0) {
            num[k++] = rev[--r];
        }
        num[k] = 0;
        for (int q = 0; num[q] && n < max - 1; q++) {
            b[n++] = num[q];
        }
        if (n < max - 1) {
            b[n++] = ' ';
        }
        const char *nm = g_abi[i];
        if (!nm || !nm[0]) {
            nm = "-";
        }
        for (int q = 0; nm[q] && n < max - 1; q++) {
            b[n++] = nm[q];
        }
        if (n < max - 1) {
            b[n++] = '\n';
        }
    }
    if (max > 0) {
        b[n < max ? n : max - 1] = 0;
    }
    return n;
}

void abi_boot_report(void) {
    int used = 0;
    int top = -1;
    for (int i = 0; i < ABI_MAX; i++) {
        if (g_abi[i] && g_abi[i][0]) {
            used++;
            top = i;
        }
    }
    kprintf("[abi] QK 0.3 ABI 冻结：%d 个号已发出（0..%d），只许往末尾追加\n", used, top);
}
