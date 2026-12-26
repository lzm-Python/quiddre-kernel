/* cowtest.qe —— QK 0.3 的 fork/CoW 自证
 *
 * 父子看同一块数据，子进程改自己的那份，父进程必须还是老值。
 * 如果 CoW 没生效，父进程会看到子进程改过的数（说明共享了同一页）。
 */

#include "libc.h"

static long g_var = 100;
static char g_arr[8192];

static void p(const char *s) {
    int n = 0;
    while (s[n]) {
        n++;
    }
    sys_write(1, s, (size_t)n);
}

static void pdec(long v) {
    char b[24];
    int n = 0;
    if (v < 0) {
        b[n++] = '-';
        v = -v;
    }
    char t[20];
    int k = 0;
    if (v == 0) {
        t[k++] = '0';
    }
    while (v > 0 && k < 19) {
        t[k++] = (char)('0' + v % 10);
        v /= 10;
    }
    while (k > 0) {
        b[n++] = t[--k];
    }
    sys_write(1, b, (size_t)n);
}

static void phex(unsigned long v) {
    char b[18];
    int n = 0;
    b[n++] = '0';
    b[n++] = 'x';
    static const char *h = "0123456789abcdef";
    for (int i = 15; i >= 0; i--) {
        b[n++] = h[(v >> (i * 4)) & 0xF];
    }
    sys_write(1, b, (size_t)n);
}

int main(void) {
    p("[cowtest] 父进程 g_var = ");
    pdec(g_var);
    p("  @ ");
    phex((unsigned long)&g_var);
    p("\n");

    /* 先把大数组摸一遍，让它的页真的存在 */
    for (int i = 0; i < 8192; i++) {
        g_arr[i] = (char)(i & 0x7F);
    }

    long child = sys_fork();
    if (child == 0) {
        p("[cowtest] CHILD-START\n");
        /* 子进程：改全局变量、改数组、改栈上的东西 */
        g_var = 7;
        for (int i = 0; i < 8192; i++) {
            g_arr[i] = 'C';
        }
        long local = 555;
        (void)local;
        p("[cowtest] 子: g_var = ");
        pdec(g_var);
        p("  g_arr[0] = ");
        g_arr[0] = 'C';
        sys_write(1, &g_arr[0], 1);
        p("\n");
        return 0;
    }
    if (child < 0) {
        p("[cowtest] fork 失败 ");
        pdec(child);
        p("\n");
        return 1;
    }

    p("[cowtest] 父: fork 拿到子任务号 ");
    pdec(child);
    p("\n");
    sys_sleep(400); /* 让子进程先跑完 */

    p("[cowtest] 父: 现在 g_var = ");
    pdec(g_var);
    p("  g_arr[0] = ");
    sys_write(1, &g_arr[0], 1);
    p("\n");
    if (g_var == 100 && g_arr[0] != 'C') {
        p("[cowtest] 通过：父子各写各的，物理页只在写的时候才分开\n");
    } else {
        p("[cowtest] 失败：父进程看到的是子进程改过的值，CoW 没生效\n");
    }

    int code = 0;
    long r = sys_wait((int)child, &code);
    p("[cowtest] 收尸：任务 ");
    pdec(r >> 8);
    p(" 退出码 ");
    pdec(r & 0xFF);
    p("\n");
    return 0;
}
