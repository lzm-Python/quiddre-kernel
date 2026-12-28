/* b134：老硬件的所有权（legacy device ownership）
 *
 * PCI 那套（devow.c）只管总线上列得出来的设备。键盘、鼠标这种挂在 0x60/0x64
 * 的老东西没有 PCI 身份，一直是内核自己接中断、自己往驱动管道里塞字节。
 *
 * 这一刀给它们也立一张表：谁认领谁独占，中断带来的原始字节只往属主的管道里投，
 * 内核不再直连翻译器。驱动崩了属主自动释放，下一个进程可以接着认领。
 *
 * 端口本身暂不开给 ring3：读 0x60 要先清 0x64 的状态位，开全局 I/O 位图等于
 * 把键盘端口对全体 ring3 开放，这一步留到有 per-task 位图再动。
 * 现在内核只做"读一个字节 + 投递给属主"，翻译和分发全在 .qe 里。
 */

#include "k.h"

#define LDEV_MAX 4

struct ldev {
    int used;
    int id;      /* 1 = 键盘，2 = 鼠标 */
    int owner;   /* -1 空闲 */
    int irq;
    const char *name;
    struct pipe *p;
    unsigned events;
};

static struct ldev g_ld[LDEV_MAX];
static int g_n;

void ldev_init(void) {
    g_n = 0;
    g_ld[g_n].used = 1;
    g_ld[g_n].id = 1;
    g_ld[g_n].owner = -1;
    g_ld[g_n].irq = 1;
    g_ld[g_n].name = "kbd";
    g_ld[g_n].p = 0;
    g_ld[g_n].events = 0;
    g_n++;
    g_ld[g_n].used = 1;
    g_ld[g_n].id = 2;
    g_ld[g_n].owner = -1;
    g_ld[g_n].irq = 12;
    g_ld[g_n].name = "mouse";
    g_ld[g_n].p = 0;
    g_ld[g_n].events = 0;
    g_n++;
    /* 3 号不是 PS/2 口上的东西，是给 USB 键盘留的一张牌子：
       谁认领它，谁才有权把自己的报告翻成扫描码注入键盘管道。
       没有 irq，也不给 I/O 位图。 */
    g_ld[g_n].used = 1;
    g_ld[g_n].id = 3;
    g_ld[g_n].owner = -1;
    g_ld[g_n].irq = -1;
    g_ld[g_n].name = "uskb";
    g_ld[g_n].p = 0;
    g_ld[g_n].events = 0;
    g_n++;
    g_ld[g_n].used = 1;
    g_ld[g_n].id = 4;
    g_ld[g_n].owner = -1;
    g_ld[g_n].irq = -1;
    g_ld[g_n].name = "usms";
    g_ld[g_n].p = 0;
    g_ld[g_n].events = 0;
    g_n++;
    kprintf("[ldev] %d 个硬件立了所有权表（kbd/mouse 走 irq，uskb/usms 无 irq）\n", g_n);
}

static struct ldev *find(int id) {
    for (int i = 0; i < g_n; i++) {
        if (g_ld[i].used && g_ld[i].id == id) {
            return &g_ld[i];
        }
    }
    return 0;
}

struct pipe *ldev_pipe(int id) {
    struct ldev *e = find(id);
    if (!e || e->owner < 0) {
        return 0;
    }
    return e->p;
}

int ldev_owner(int id) {
    struct ldev *e = find(id);
    return e ? e->owner : -1;
}

void ldev_event(int id) {
    struct ldev *e = find(id);
    if (e) {
        e->events++;
    }
}

/* 属主收一个字节，认领时把管道的读端装在 fd 4 上 */
int ldev_claim(int tid, int id) {
    struct ldev *e = find(id);
    if (!e) {
        return -8;
    }
    if (e->owner >= 0) {
        return e->owner == tid ? 0 : -16;
    }
    e->p = pipe_create();
    if (!e->p) {
        return -12;
    }
    pipe_add_writer(e->p); /* 内核是写端 */
    int fd = kfile_give_pipe_at(e->p, 0, tid, 4);
    if (fd < 0) {
        e->p = 0;
        return -12;
    }
    e->owner = tid;
    if (e->irq > 0) {
        ioport_grant(tid, 0x60, 0x64); /* b135：端口跟着所有权一起交出去 */
    }
    if (e->irq > 0) {
        kprintf("[ldev] task %d 认领 %s（irq %d），事件走 fd %d\n", tid, e->name, e->irq, fd);
    } else {
        kprintf("[ldev] task %d 认领 %s（无 irq），注入权一并给它\n", tid, e->name);
    }
    return fd;
}

void ldev_release_task(int tid) {
    for (int i = 0; i < g_n; i++) {
        if (g_ld[i].used && g_ld[i].owner == tid) {
            kprintf("[ldev] task %d 走了，%s 放回自由池\n", tid, g_ld[i].name);
            g_ld[i].owner = -1;
            g_ld[i].p = 0;
        }
    }
}

int ldev_stats(char *b, int max) {
    int n = 0;
    for (int i = 0; i < g_n && n < max - 1; i++) {
        const char *s = g_ld[i].name;
        while (*s && n < max - 1) {
            b[n++] = *s++;
        }
        const char *w = g_ld[i].owner >= 0 ? " 属主 " : " 空闲 ";
        while (*w && n < max - 1) {
            b[n++] = *w++;
        }
        if (g_ld[i].owner >= 0) {
            char t[8];
            int k = 0, v = g_ld[i].owner;
            if (v == 0) {
                t[k++] = '0';
            }
            while (v > 0 && k < 7) {
                t[k++] = (char)('0' + v % 10);
                v /= 10;
            }
            while (k > 0 && n < max - 1) {
                b[n++] = t[--k];
            }
        }
        const char *e = " 事件 ";
        while (*e && n < max - 1) {
            b[n++] = *e++;
        }
        char q[12];
        int k2 = 0;
        unsigned v2 = g_ld[i].events;
        if (v2 == 0) {
            q[k2++] = '0';
        }
        while (v2 > 0 && k2 < 11) {
            q[k2++] = (char)('0' + v2 % 10);
            v2 /= 10;
        }
        while (k2 > 0 && n < max - 1) {
            b[n++] = q[--k2];
        }
        if (i + 1 < g_n && n < max - 1) {
            b[n++] = ',';
        }
    }
    b[n] = 0;
    return n;
}
