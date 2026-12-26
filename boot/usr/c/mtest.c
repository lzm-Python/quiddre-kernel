/* mtest.qe —— QK 0.3 第三刀（b127）自证：地址空间说得清，坏指针进不来
 *
 * 四件事：
 *  1. 每个任务都有一张区间表，问一句就能知道自己这块地址空间长什么样；
 *  2. 合法缓冲照常能写（不是把功能关死了）；
 *  3. 四类坏指针全被挡在门口：内核半边、没映射、只读页当输出缓冲、长度回绕；
 *  4. 栈再往下挖 120 层（约 130 KiB）也不崩——按需分页的栈带已经放到 256 KiB，
 *     以前 64 KiB 就该被杀了。
 */

#include "libc.h"

static char g_buf[1024];
static const char g_ro[] = "只读页不能当输出缓冲";

/* 一帧就压 160 KiB 栈：立刻把栈带拉到 preload 的 32 KiB 之外，
 * 逼着 mm_fault 一页一页往下补（编译器没法把这一整块优化掉） */
static int deep_stack(void) {
    volatile char big[160 * 1024];
    for (int i = 0; i < 160 * 1024; i += 4096) {
        big[i] = (char)(i >> 12);
    }
    int sum = 0;
    for (int i = 0; i < 160 * 1024; i += 4096) {
        sum += big[i];
    }
    return sum;
}

static void dump_mm(const char *tag) {
    g_buf[0] = 0;
    long n = sys_mm_info(g_buf, (long)sizeof(g_buf));
    if (n <= 0) {
        printf("[mtest] mm_info 失败 %d\n", (int)n);
        return;
    }
    printf("[mtest] %s\n", tag);
    sys_write(1, g_buf, (size_t)n);
}

int main(int argc, char **argv, char **envp) {
    printf("[mtest] 开始：mm 区间表 + 用户指针统一校验\n");
    /* b129：普通 run 起来的程序也走同一份 argc/argv，顺手验一下形状 */
    printf("[mtest] 入口：argc=%d argv[0]=「%s」\n", argc,
           argc > 0 && argv[0] ? argv[0] : "(空)");
    /* b130：envp 也得真的填上，getenv 要能在里面按名字找 */
    int ec = 0;
    if (envp) {
        while (envp[ec]) {
            ec++;
        }
    }
    printf("[mtest] envp 里 %d 项：QK_VERSION=%s TERM=%s\n", ec,
           getenv("QK_VERSION") ? getenv("QK_VERSION") : "(空)",
           getenv("TERM") ? getenv("TERM") : "(空)");
    if (ec < 1 || !getenv("QK_VERSION")) {
        printf("[mtest] 不对：环境变量没传到用户态\n");
        return 1;
    }

    dump_mm("装载后的区间表");

    g_buf[0] = 0;
    long ok = sys_uva_stats(g_buf, (long)sizeof(g_buf));
    printf("[mtest] 合法缓冲：uva_stats 返回 %d（%s）\n", (int)ok, g_buf);

    long r1 = sys_uva_stats((void *)0xffff900000000000ull, 64); /* 内核堆地址 */
    long r2 = sys_uva_stats((void *)0x0000000000dead00ull, 64); /* 用户半边但没映射 */
    long r3 = sys_uva_stats((void *)g_ro, 64);                  /* .rodata 只读页 */
    long r4 = sys_uva_stats((void *)0xffffffffffffff00ull, 64); /* 地址+长度回绕 */
    printf("[mtest] 坏指针：内核半边 %d / 未映射 %d / 只读页 %d / 回绕 %d\n", (int)r1, (int)r2,
           (int)r3, (int)r4);

    /* 读方向也试一次：把内核地址当源缓冲递给 write */
    long r5 = sys_write(1, (void *)0xffff900000000000ull, 16);
    printf("[mtest] 读方向的坏指针：write 返回 %d\n", (int)r5);

    int deep = deep_stack();
    printf("[mtest] 一帧压 160 KiB 栈：返回 %d\n", deep);

    dump_mm("深挖之后的区间表（栈那条应该变长了）");

    g_buf[0] = 0;
    sys_uva_stats(g_buf, (long)sizeof(g_buf));
    printf("[mtest] 账本：%s", g_buf);

    int bad = (r1 > 0) + (r2 > 0) + (r3 > 0) + (r4 > 0) + (r5 > 0);
    if (ok > 0 && bad == 0 && deep != 0) {
        printf("[mtest] 通过：坏指针全被门口挡下，好指针照常，栈也按需长到了 160 KiB 以外\n");
        return 0;
    }
    printf("[mtest] 不对：有 %d 个坏指针漏进来了\n", bad);
    return 1;
}
