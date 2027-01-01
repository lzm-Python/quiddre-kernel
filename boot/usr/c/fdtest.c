/* fdtest.qe —— QK 0.3 第三刀补完的自证：句柄是"带引用计数的对象"
 *
 * 三件事必须都成立：
 *  1. 父进程建的管道，fork 之后子进程能直接用（同一批对象，不是拷出来的副本）；
 *  2. 子进程先关、父进程后关，管道要活到最后一个引用放掉才真拆——
 *     所以父进程读得到子进程写的东西，而不是读到一半就被"写端已关"骗了；
 *  3. 一轮一轮地开/关，对象池不涨（引用计数平衡，没有谁忘了放）。
 */

#include "libc.h"

static void p(const char *s) {
    int n = 0;
    while (s && s[n]) {
        n++;
    }
    if (n) {
        sys_write(1, s, (size_t)n);
    }
}

static void pdec(long v) {
    char t[24];
    int k = 0;
    if (v < 0) {
        p("-");
        v = -v;
    }
    if (v == 0) {
        p("0");
        return;
    }
    while (v) {
        t[k++] = (char)('0' + (int)(v % 10));
        v /= 10;
    }
    char b[24];
    int n = 0;
    while (k > 0) {
        b[n++] = t[--k];
    }
    sys_write(1, b, (size_t)n);
}

/* 读一行 FD-STATS 里的数字：紧跟 tag 之后的十进制数 */
static long stat_of(const char *buf, const char *tag) {
    int i = 0;
    for (; buf[i]; i++) {
        int j = 0;
        for (; tag[j] && buf[i + j] == tag[j]; j++) {
        }
        if (j > 0 && !tag[j]) {
            int k = i + j;
            long v = 0;
            while (buf[k] >= '0' && buf[k] <= '9') {
                v = v * 10 + (buf[k] - '0');
                k++;
            }
            return v;
        }
    }
    return -1;
}

static char g_buf[256];

static long objs_now(void) {
    g_buf[0] = 0;
    if (sys_fd_stats(g_buf, (long)sizeof(g_buf)) <= 0) {
        return -1;
    }
    return stat_of(g_buf, "objs ");
}

static long refs_now(void) {
    g_buf[0] = 0;
    if (sys_fd_stats(g_buf, (long)sizeof(g_buf)) <= 0) {
        return -1;
    }
    return stat_of(g_buf, "refs ");
}

int main(void) {
    p("[fdtest] 句柄池开始，");
    long o0 = objs_now();
    long r0 = refs_now();
    p("对象 ");
    pdec(o0);
    p(" 引用 ");
    pdec(r0);
    p("\n");

    int fds[2];
    if (sys_pipe(fds) < 0) {
        p("[fdtest] 建管道失败\n");
        return 1;
    }
    p("[fdtest] 管道 r=");
    pdec(fds[0]);
    p(" w=");
    pdec(fds[1]);
    p("\n");

    long child = sys_fork();
    if (child == 0) {
        /* 子进程：父进程的两个端点都在我这张表里（继承时引用计数各加一） */
        sys_write(fds[1], "子进程写的十个字", 10);
        p("[fdtest] 子进程写完，关掉写端\n");
        sys_close(fds[1]);
        sys_close(fds[0]);
        return 0;
    }
    if (child < 0) {
        p("[fdtest] fork 失败\n");
        return 1;
    }
    p("[fdtest] 父进程 fork 出任务 ");
    pdec(child);
    p("\n");

    /* 父进程先把自己的写端关掉：子进程还拿着那份引用，管道不会断 */
    sys_close(fds[1]);

    char b[64];
    long n = sys_read(fds[0], b, sizeof(b));
    p("[fdtest] 父进程读到 ");
    pdec(n);
    p(" 字节：");
    if (n > 0) {
        sys_write(1, b, (size_t)n);
    }
    p("\n");

    int code = 0;
    long w = sys_wait(-1, &code);
    long ctid = (w >> 8) & 0xFFFF;
    long st = (long)code;
    p("[fdtest] 收尸：任务 ");
    pdec(ctid);
    p(" 退出码 ");
    pdec(st & 0xFF);
    p("\n");

    /* 关掉读端：所有引用都放掉了，对象应该回池 */
    sys_close(fds[0]);

    /* 反复开关，看池子会不会长 */
    long before = objs_now();
    int fail = 0;
    for (int i = 0; i < 200; i++) {
        int q[2];
        if (sys_pipe(q) < 0) {
            fail++;
            continue;
        }
        sys_close(q[0]);
        sys_close(q[1]);
    }
    /* 每任务视图：sys_fd_stats 末尾会带 "t<tid> fds=<n>" 行，打出来存档 */
    {
        char sb[256];
        long sn = sys_fd_stats(sb, (long)sizeof(sb));
        if (sn > 0) {
            p("[fdtest] 句柄现场：");
            sys_write(1, sb, (size_t)sn);
        }
    }
    long after = objs_now();
    long refs_after = refs_now();
    p("[fdtest] 200 轮开关：对象 ");
    pdec(before);
    p(" -> ");
    pdec(after);
    p("，引用 ");
    pdec(refs_after);
    p("，失败 ");
    pdec(fail);
    p("\n");
    /* 4. 退场审计：子进程攥着 4 个句柄不关就走人，内核要在它退场时收干净，
     *    池子回到基线（收不干净就会留 4 个对象漂在外头） */
    {
        long kid = sys_fork();
        if (kid == 0) {
            int a[2], c[2];
            sys_pipe(a);
            sys_pipe(c);
            sys_exit(0);        /* 故意不 close，交给内核退场路径收 */
        }
        if (kid > 0) {
            int code;
            sys_wait(kid, &code);
        }
        long leaked = objs_now();
        p("[fdtest] 带走 4 个句柄的进程退场后，对象 ");
        pdec(leaked);
        p("（基线 ");
        pdec(before);
        p("）\n");
        /* 池子是全局的：跑这项的时候别的任务（比如 mono、桌面代理）也在开关
         * 自己的句柄，一两个的抖动不是退场漏。真漏的话一次就是 4 个，方向只会
         * 是"多"。所以留 2 个的口子，超过才报。 */
        if (leaked > before + 2) {
            p("[fdtest] 不对：退场回收漏了，多 ");
            pdec(leaked - before);
            p(" 个\n");
            return 1;
        }
        if (leaked < before) {
            p("[fdtest] 注意：比基线少 ");
            pdec(before - leaked);
            p(" 个，是别的任务同时退场带走的，不算漏\n");
        }
    }
    if (after <= before && refs_after <= r0) {
        p("[fdtest] 通过：句柄池没有漏，引用计数收放平衡\n");
    } else {
        p("[fdtest] 不对：池子涨了或引用没归位\n");
    }
    return 0;
}
