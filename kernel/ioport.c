/* b135：每任务 I/O 位图
 *
 * 以前只有一张全局位图，开了 ATA 端口就等于给全体 ring3 开。键盘 0x60/0x64
 * 一直不敢开就是卡在这：一开，随便哪个进程都能读键盘。
 *
 * 现在每个任务一张 8 KiB 位图：默认照抄全局底稿（全禁 + ATA），认领键盘/鼠标
 * 时只把 0x60..0x64 对它清掉。切任务时把它的那张装进 TSS，没认领过就用底稿。
 */
#include "k.h"

#define IOPB_BYTES 8192
#define IOPB_TASKS 32

static unsigned char g_base[IOPB_BYTES];
static unsigned char g_own[IOPB_TASKS][IOPB_BYTES];
static int g_has[IOPB_TASKS];
static int g_loaded = -1;

void ioport_init(void) {
    gdt_iopb_export(g_base, IOPB_BYTES);
    for (int i = 0; i < IOPB_TASKS; i++) {
        g_has[i] = 0;
    }
    g_loaded = -1;
    kprintf("[ioport] per-task I/O 位图就绪（底稿 %u 字节）\n", gdt_iopb_size());
}

void ioport_grant(int tid, uint16_t lo, uint16_t hi) {
    if (tid < 0 || tid >= IOPB_TASKS) {
        return;
    }
    if (!g_has[tid]) {
        for (int i = 0; i < IOPB_BYTES; i++) {
            g_own[tid][i] = g_base[i];
        }
        g_has[tid] = 1;
    }
    for (uint32_t p = lo; p <= hi && p < 65536; p++) {
        g_own[tid][p / 8] &= (unsigned char)~(1 << (p % 8));
    }
    /* 属主自己正跑着在认领（网卡、键盘都是这条路）：TSS 里那份是它调度进来时
       装的旧位图，ioport_switch 会因为 tid==g_loaded 提前返回，所以这里直接重装一次 */
    if (tid == g_loaded) {
        gdt_iopb_load(g_own[tid], IOPB_BYTES);
    }
    kprintf("[ioport] task %d 拿到端口 0x%04x..0x%04x\n", tid, lo, hi);
}

void ioport_switch(int tid) {
    if (tid == g_loaded) {
        return;
    }
    g_loaded = tid;
    if (tid >= 0 && tid < IOPB_TASKS && g_has[tid]) {
        gdt_iopb_load(g_own[tid], IOPB_BYTES);
    } else {
        gdt_iopb_load(g_base, IOPB_BYTES);
    }
}

int ioport_has(int tid) {
    return tid >= 0 && tid < IOPB_TASKS && g_has[tid];
}
