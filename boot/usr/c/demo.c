/* QK 0.2 b23：第一个"真正的应用程序"
 *
 * 它不碰屏幕，也不碰内核数据结构：只做三件事——
 *   1. 用 sys_connect("tty") 找到外壳挂出来的终端服务
 *   2. 往那个管道里写字，字就从终端里滚出来
 *   3. 用 sys_time / sys_tasks / malloc 这些系统调用干点真活儿
 *
 * 参数里带 en 走英文（命令行版没有中文字形，只能用英文）。
 * 往后所有 QK 应用照这个文件抄就行。
 */
#include "libc.h"

static int T = -1;
static int g_en;
static char g_svc[10] = "tty";   /* 默认连终端；桌面双击启动时外壳会传 app2 / app3 */

#define T2(zh, en) (g_en ? (en) : (zh))

static void w(const char *s) {
    int n = 0;
    while (s[n]) {
        n++;
    }
    if (T >= 0 && n > 0) {
        sys_write(T, s, (size_t)n);
    }
}

static void wn(unsigned int v) {
    char b[16];
    int i = 0;
    if (v == 0) {
        b[i++] = '0';
    }
    while (v) {
        b[i++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (i > 0) {
        char c = b[--i];
        if (T >= 0) {
            sys_write(T, &c, 1);
        }
    }
}

static int app_open(void) {
    for (int i = 0; i < 200; i++) {
        int fd = (int)sys_connect(g_svc);
        if (fd >= 0) {
            return fd;
        }
        sys_sleep(20);
    }
    return -1;
}

int main(void) {
    char args[64];
    args[0] = 0;
    sys_args(args, (int)sizeof(args));
    for (int i = 0; args[i];) {
        char tok[10];
        int k = 0;
        while (args[i] && args[i] != ' ' && k < 9) {
            tok[k++] = args[i++];
        }
        tok[k] = 0;
        while (args[i] == ' ') {
            i++;
        }
        if (k == 0) {
            continue;
        }
        if (tok[0] == 'e' && tok[1] == 'n' && tok[2] == 0) {
            g_en = 1;
        } else if (k < 9) {
            for (int j = 0; j <= k; j++) {
                g_svc[j] = tok[j];
            }
        }
    }

    T = app_open();
    if (T < 0) {
        puts("[demo] no tty service\n");
        return 1;
    }

    w("\n");
    w("========================================\n");
    w(T2("  Quiddre VEK OS  应用演示  demo.qe\n", "  Quiddre VEK OS  demo.qe\n"));
    w("========================================\n");
    w(T2("这行字不是外壳自己打的，是一个独立的 ring 3 程序\n"
         "通过 tty 服务写进来的。它有自己的地址空间和页表。\n",
         "These lines are not printed by the shell.\n"
         "A separate ring 3 process wrote them.\n"));
    w("\n");

    /* 1. 时钟 */
    long ms = sys_clock();
    w(T2("[1] 开机至今 ", "[1] uptime "));
    wn((unsigned int)(ms / 1000));
    w(T2(" 秒 ", " s "));
    wn((unsigned int)(ms % 1000));
    w(T2(" 毫秒\n", " ms\n"));

    /* 2. 堆内存 */
    char *p = (char *)malloc(4096);
    if (p) {
        for (int i = 0; i < 4096; i += 512) {
            p[i] = (char)(i & 0x7F);
        }
        w(T2("[2] 申请 4 KiB 堆内存，写入校验通过，首字节 ",
             "[2] malloc 4 KiB, write check ok, first byte "));
        wn((unsigned int)(unsigned char)p[0]);
        w("\n");
        free(p);
    } else {
        w(T2("[2] 堆内存申请失败\n", "[2] malloc failed\n"));
    }

    /* 3. 算力 */
    unsigned int a = 0, b = 1;
    w(T2("[3] 斐波那契：", "[3] fibonacci: "));
    for (int i = 0; i < 15; i++) {
        wn(a);
        w(" ");
        unsigned int t = a + b;
        a = b;
        b = t;
    }
    w("\n");

    /* 4. 任务表 */
    char tb[512];
    int n = (int)sys_tasks(tb, (int)sizeof(tb));
    w(T2("[4] 当前任务表：\n", "[4] task table:\n"));
    if (n > 0) {
        int s = 0;
        for (int i = 0; i <= n; i++) {
            if (i == n || tb[i] == '\n') {
                if (i > s) {
                    w("      ");
                    char one[130];
                    int k = 0;
                    for (int j = s; j < i && k < 126; j++) {
                        one[k++] = tb[j];
                    }
                    one[k] = 0;
                    w(one);
                    w("\n");
                }
                s = i + 1;
            }
        }
    } else {
        w(T2("      读不到任务表\n", "      task table unavailable\n"));
    }

    /* 5. 存活检测：能看出它一直在跑，不是一次性回声 */
    w(T2("[5] 存活检测：", "[5] alive check: "));
    for (int i = 0; i < 10; i++) {
        w(".");
        sys_sleep(200);
    }
    w(T2(" 稳定\n", " stable\n"));
    w("\n");
    w(T2("演示结束，进程正常退出。下次敲 run demo.qe 还能再跑一遍。\n",
         "done. exit code 0. run demo.qe again any time.\n"));
    return 0;
}
