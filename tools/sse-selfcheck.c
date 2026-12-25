/* 紧循环算双精度：不主动让出，全靠定时器抢占切走，s 一直留在 xmm 里。
 * 如果调度器不保存/恢复 SSE 现场，另一个任务算完回来 s 就是别人的数。 */
#include "libc.h"

static volatile int g1, g2;
static volatile long r1, r2;

static void w1(void *arg) {
    double s = 0.0;
    (void)arg;
    for (int i = 0; i < 3000000; i++) s += 1.0;
    r1 = (long)s;
    g1 = 1;
    sys_exit(0);
}

static void w2(void *arg) {
    double s = 0.0;
    (void)arg;
    for (int i = 0; i < 3000000; i++) s += 2.0;
    r2 = (long)s;
    g2 = 1;
    sys_exit(0);
}

int main(void) {
    puts("[sse3] 紧循环双精度自检开始");
    void *st1 = sys_mmap(2 * 4096, 3);
    void *st2 = sys_mmap(2 * 4096, 3);
    if (!st1 || !st2) { puts("[sse3] mmap 失败"); return 1; }
    int t1 = sys_thread(w1, (char *)st1 + 2 * 4096 - 16, 0);
    int t2 = sys_thread(w2, (char *)st2 + 2 * 4096 - 16, 0);
    printf("[sse3] 线程 %d %d\n", t1, t2);
    for (int i = 0; i < 2000 && !(g1 && g2); i++) sys_sleep(10);
    printf("[sse3] t1=%ld (want 3000000) t2=%ld (want 6000000)\n", r1, r2);
    puts(g1 && g2 && r1 == 3000000 && r2 == 6000000 ? "[sse3] OK" : "[sse3] BAD");
    return 0;
}
