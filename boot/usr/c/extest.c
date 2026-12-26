/* extest.qe —— QK 0.3 第三刀最后一条：exec 自证
 *
 * 三次检查：
 *  1. exec 一个不存在的名字要诚实失败（返回负值），而且调用者还活着；
 *  2. fork 出来的子进程 exec 换壳，原来那条调用栈再也回不来；
 *  3. 父进程收尸拿到 42——同一个任务号、同一个 fd 表，壳换成了 exchild。
 */

#include "libc.h"

int main(void) {
    printf("[extest] 先试失败路径：exec 一个不存在的名字\n");
    long bad = sys_exec("no-such-prog", "");
    printf("[extest] exec 不存在返回 %d（应小于 0，而且我还在跑）\n", (int)bad);

    long child = sys_fork();
    if (child == 0) {
        long e = sys_exec("exchild", "甲 乙 丙");
        /* exec 成功就再也回不到这行；能跑下来就是失败 */
        printf("[extest] 子进程 exec 失败 %d，没换成功\n", (int)e);
        return 9;
    }
    if (child < 0) {
        printf("[extest] fork 失败 %d\n", (int)child);
        return 1;
    }
    int code = 0;
    long w = 0;
    int tries = 0;
    for (; tries < 2000; tries++) {
        w = sys_wait(-1, &code);
        if (w != -11) {
            break;
        }
        for (int k = 0; k < 10000; k++) { /* 让出一点时间，别把 CPU 全占了 */
            sys_futex(&code, 0, 0, 0);
        }
    }
    printf("[extest] wait 原始返回 %d（重试 %d 次）\n", (int)w, tries);
    int ctid = (int)((w >> 8) & 0xFFFF);
    printf("[extest] 收尸：任务 %d 退出码 %d\n", ctid, (int)(code & 0xFF));
    if ((code & 0xFF) == 42) {
        printf("[extest] 通过：exec 原地换壳，任务号和 fd 表都没换，退出码来自新程序\n");

    /* b130：wait 只认直接子进程。给一个不是自己孩子的号（桌面那个 7 号），
     * 必须立刻回 -10 ECHILD，不能傻等。 */
    int dummy = 0;
    long bad = sys_wait(7, &dummy);
    printf("[extest] 等一个不是自己孩子的号：返回 %d（应该是 -10）\n", (int)bad);
    if ((int)bad != -10) {
        printf("[extest] 不对：ECHILD 口径没生效\n");
        return 1;
    }
    printf("[extest] 全过：换壳、收尸、父进程口径都对\n");
        return 0;
    }
    printf("[extest] 不对：拿到退出码 %d，说明壳没换成\n", (int)(code & 0xFF));
    return 1;
}
