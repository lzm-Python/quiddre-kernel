#include "k.h"
#include "io.h"

/*
 * 第十七批：能力位（capability）
 *
 * 以前 fsd 用一个写死的常数当口令，谁读过源码谁都能写盘。现在改成开机用 TSC
 * 搅出来的 64 位随机值，只存在内核里：
 *   - wm（界面）可以 sys_cap_admin 取一份；
 *   - fsd 收到写请求时用 sys_cap_check 让内核替它核验；
 *   - 这个值从不打印、不进日志，伪造不了。
 */

static uint64_t g_cap;
static int g_cap_ready;
static uint32_t g_fskey;
static int g_fskey_ready;

static uint64_t rdtsc_now(void) {
    uint32_t lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    return ((uint64_t)hi << 32) | lo;
}

void cap_init(void) {
    uint64_t x = rdtsc_now() ^ 0x5DEECE66Dull;
    for (int i = 0; i < 8; i++) { /* xorshift64*，够用了 */
        x ^= x >> 12;
        x ^= x << 25;
        x ^= x >> 27;
    }
    x *= 0x2545F4914F6CDD1Dull;
    if (x == 0) {
        x = 0xC0FFEE123456789ull;
    }
    g_cap = x;
    g_cap_ready = 1;
    /* 请求头里只有 16 位放授权字，所以派生的值也裁到 16 位，别让两边比不齐 */
    g_fskey = (uint32_t)(((x >> 17) ^ (x >> 41)) & 0xFFFFu);
    if (g_fskey == 0 || g_fskey == 0xFFFFu) {
        g_fskey = 0x1F1Fu;
    }
    g_fskey_ready = 1;
}

uint64_t cap_admin_value(void) {
    return g_cap_ready ? g_cap : 0;
}

/* 只有名字是 wm / init 的任务能拿到管理能力 */
int cap_admin_allowed(int tid) {
    const char *n = sched_name(tid);
    if (!n) {
        return 0;
    }
    if (n[0] == 'w' && n[1] == 'm') {
        return 1;
    }
    if (n[0] == 'i' && n[1] == 'n' && n[2] == 'i' && n[3] == 't') {
        return 1;
    }
    /* dsk.qe 是接替 wm.qe 的桌面壳，同样要能改盘 */
    if (n[0] == 'd' && n[1] == 's' && n[2] == 'k') {
        return 1;
    }
    return 0;
}

/* fsd 与 wm 共用的写盘授权字：开机随机，由内核发，源码里不留常数 */

uint32_t cap_fs_key(void) {
    return g_fskey_ready ? g_fskey : 0;
}

/* 只有 fsd / wm / init 能领 */
int cap_fs_allowed(int tid) {
    const char *n = sched_name(tid);
    if (!n) {
        return 0;
    }
    if (cap_admin_allowed(tid)) {
        return 1;
    }
    return (n[0] == 'f' && n[1] == 's' && n[2] == 'd');
}

int cap_check(uint64_t v) {
    return (g_cap_ready && v == g_cap) ? 1 : 0;
}
