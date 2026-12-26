/* exchild.qe —— 被 exec 换进来的那个程序
 *
 * 它不知道自己是 spawn 出来的还是 exec 出来的，唯一能说明"壳换了"的是
 * 退出码：42。父进程收到 42，就说明原来那个任务号上跑的不再是父进程那份代码。
 */

#include "libc.h"

int main(int argc, char **argv) {
    char args[64];
    args[0] = 0;
    sys_args(args, (long)sizeof(args));
    printf("[exchild] 我被 exec 换进来了，args=「%s」\n", args);
    /* b129：crt0 从栈上读 argc/argv，这里顺手把形状打出来 */
    printf("[exchild] argc=%d argv[0]=「%s」 argv[1]=「%s」\n", argc,
           argc > 0 && argv[0] ? argv[0] : "(空)",
           argc > 1 && argv[1] ? argv[1] : "(空)");
    return 42;
}
