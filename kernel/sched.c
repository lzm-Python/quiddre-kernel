#include "k.h"
#include "io.h"

/*
 * QK 0.2 第三批：抢占式多任务
 *
 * 设计取舍：只有一条切换路径 —— 中断帧。定时器 IRQ、内核自愿让出（int 0x81）、
 * 用户系统调用返回前，全都经由 struct regs 帧，sched_switch_from() 把当前帧的
 * 指针存进任务块，再把下一个任务保存的帧指针送进 switch_to()，由它把 rsp 一换
 * 直接跳 isr_return，走和普通中断返回一模一样的收尾（弹寄存器 + iretq）。
 * 好处是没有第二套上下文切换机制要对齐，坏处是任务退出不能 free 自己的栈。
 */

#define MAX_TASKS   SCHED_TASKS
#define SLICE_TICKS 12
/* b42：16 KiB 不够了。取页这条链要走 syscall → TLS 握手 → 证书链验签
 * （P-256/P-384 蒙哥马利运算的局部数组都在这条栈上），实测会把 16 KiB 吃穿，
 * 表现是 isr iretq 时 GP。加到 64 KiB 留够余量。 */
#define KSTACK_SIZE 65536

enum { T_FREE = 0, T_RUNNABLE, T_SLEEPING, T_BLOCKED, T_DEAD };

struct task {
    uint64_t rsp;
    uint64_t kstack_top;
    char name[16];
    int state;
    int slice;
    uint64_t wake;
    void (*entry)(void);
    int user;
    uint64_t cr3;  /* 0 = 内核地址空间 */
    uint64_t chan; /* 阻塞在哪个通道上，0 = 没在等 */
    int parent;    /* 谁 spawn 的我，-1 = 内核 */
    int exit_code; /* 死掉之后留在这儿，等父进程 wait 收走 */
    int prio;      /* 0 最低，3 最高；同优先级轮转 */
    int futex_state; /* 0 没在等, 1 等着的, 2 被叫醒, 3 超时：让重试的 syscall 直接拿结果 */
    int timed;     /* 这次阻塞带超时（futex 这类），到点自己变可运行 */
    int timed_out; /* 上一轮阻塞是被超时放出来的，不是被人叫醒的 */
    char args[64]; /* spawn_image 传进来的一行参数 */
    int uid;         /* b19：0 = 系统身份，1000 = 普通用户 */
    int shared_space;/* b19：线程，地址空间是别人的，退出不许销毁 */
    /* b121：每个任务自己的 SSE/x87 现场（fxsave64 要 512 字节、16 字节对齐）。
     * 没有这块，两个 ring3 程序同时算浮点会互相把 xmm 寄存器踩掉。 */
    uint8_t fxs[512] __attribute__((aligned(16)));
};

static struct task g_tasks[MAX_TASKS];
static int g_current = -1;
static uint8_t g_stacks[MAX_TASKS][KSTACK_SIZE] __attribute__((aligned(16)));
static uint64_t g_switches;
static int g_on;
static uint64_t g_idle_ticks;

extern void switch_to(uint64_t rsp) __attribute__((noreturn));

const char *sched_state_name(int st) {
    switch (st) {
    case T_RUNNABLE: return "ready";
    case T_SLEEPING: return "sleep";
    case T_BLOCKED:  return "block";
    case T_DEAD:     return "dead";
    default:         return "free";
    }
}

int sched_count(void) {
    int n = 0;
    for (int i = 0; i < MAX_TASKS; i++) {
        if (g_tasks[i].state == T_RUNNABLE || g_tasks[i].state == T_SLEEPING ||
            g_tasks[i].state == T_BLOCKED) {
            n++;
        }
    }
    return n;
}

int sched_current(void) {
    return g_current;
}

const char *sched_name(int i) {
    if (i < 0 || i >= MAX_TASKS) {
        return "-";
    }
    return g_tasks[i].name;
}

int sched_state(int i) {
    if (i < 0 || i >= MAX_TASKS) {
        return T_FREE;
    }
    return g_tasks[i].state;
}

int sched_on(void) {
    return g_on;
}

uint64_t sched_switches(void) {
    return g_switches;
}

uint64_t sched_idle_ticks(void) {
    return g_idle_ticks;
}

/* 在任务自己的内核栈顶上伪造一帧，让 isr_return iretq 进去 */
static void task_prime(struct task *t) {
    struct regs *r = (struct regs *)(t->kstack_top - sizeof(struct regs));
    uint8_t *p = (uint8_t *)r;
    /* SSE/x87 现场先写成默认值：FCW=0x037F、MXCSR=0x1F80（异常都屏蔽、四舍五入到最近），
     * 否则第一次 fxrstor 会装进一堆 0，ring3 一碰到 NaN/除零就吃异常。 */
    for (unsigned i = 0; i < sizeof(t->fxs); i++) {
        t->fxs[i] = 0;
    }
    *(uint16_t *)&t->fxs[0] = 0x037F;
    *(uint32_t *)&t->fxs[24] = 0x1F80;
    for (unsigned i = 0; i < sizeof(struct regs); i++) {
        p[i] = 0;
    }
    r->rip = (uint64_t)t->entry;
    r->cs = t->user ? 0x2B : 0x08;
    r->rflags = 0x202;
    r->ss = t->user ? 0x33 : 0x10;
    /* 内核线程从帧后面接着用栈；用户线程的 rsp 由建映时指定 */
    r->rsp = t->user ? (uint64_t)t->entry /* 占位，create 时覆盖 */ : (t->kstack_top - 16);
    t->rsp = (uint64_t)r;
    t->slice = SLICE_TICKS;
}

int sched_spawn(const char *name, void (*entry)(void)) {
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &g_tasks[i];
        if (t->state != T_FREE) {
            continue;
        }
        /* 顺序要紧：先把槽位占住（T_BLOCKED 谁也调度不到），字段全填好、
         * 栈帧也伪造好，最后才放成 RUNNABLE。中途被计时器抢走的话，
         * 调度器只会看到一个睡着的空槽，不会跳进半成品。 */
        t->state = T_BLOCKED;
        t->chan = 0;
        t->timed = 0;
        t->user = 0;
        t->cr3 = 0;
        t->entry = entry;
        t->kstack_top = (uint64_t)g_stacks[i] + KSTACK_SIZE;
        t->wake = 0;
        t->chan = 0;
        t->parent = (g_current >= 0) ? g_current : -1;
        t->exit_code = 0;
        t->prio = g_current >= 0 ? g_tasks[g_current].prio : 1;
        t->args[0] = 0;
        int k = 0;
        while (name[k] && k < 15) {
            t->name[k] = name[k];
            k++;
        }
        t->name[k] = 0;
        task_prime(t);
        t->state = T_RUNNABLE;
        return i;
    }
    return -1;
}

/* 用户任务：帧里的 rip/rsp 指向用户地址，cs/ss 用 ring3 选择子 */
int sched_set_cr3(int i, uint64_t cr3) {
    if (i < 0 || i >= MAX_TASKS) {
        return -1;
    }
    g_tasks[i].cr3 = cr3;
    return 0;
}

void sched_go(int i) {
    if (i < 0 || i >= MAX_TASKS) {
        return;
    }
    struct task *t = &g_tasks[i];
    if (t->state == T_BLOCKED) {
        t->chan = 0;
        t->timed = 0;
        t->state = T_RUNNABLE;
        t->slice = SLICE_TICKS;
    }
}

int sched_spawn_user(const char *name, uint64_t user_entry, uint64_t user_stack,
                     uint64_t cr3) {
    return sched_spawn_user_hold(name, user_entry, user_stack, cr3, 0);
}

/* QK 0.3：fork 要往子任务的现场里塞一份和父进程一样的寄存器 */
struct regs *sched_frame(int i) {
    if (i < 0 || i >= MAX_TASKS) {
        return 0;
    }
    return (struct regs *)g_tasks[i].rsp;
}

int sched_uid(int i) {
    if (i < 0 || i >= MAX_TASKS) {
        return -1;
    }
    return g_tasks[i].uid;
}

int sched_set_uid(int i, int uid) {
    if (i < 0 || i >= MAX_TASKS) {
        return -1;
    }
    g_tasks[i].uid = uid;
    return 0;
}

int sched_shared_space(int i) {
    if (i < 0 || i >= MAX_TASKS) {
        return 0;
    }
    return g_tasks[i].shared_space;
}

/* 线程：共享父任务的 cr3，只换代码入口和栈 */
int sched_spawn_thread(const char *name, uint64_t entry, uint64_t stack, uint64_t arg) {
    int me = g_current;
    if (me < 0) {
        return -1;
    }
    int slot = -1;
    for (int i = 0; i < MAX_TASKS; i++) {
        if (g_tasks[i].state == T_FREE) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return -1;
    }
    struct task *t = &g_tasks[slot];
    t->state = T_RUNNABLE;
    t->user = 1;
    t->cr3 = g_tasks[me].cr3;
    t->entry = (void (*)(void))entry;
    t->kstack_top = (uint64_t)g_stacks[slot] + KSTACK_SIZE;
    t->wake = 0;
    t->chan = 0;
    t->parent = g_tasks[me].parent; /* 线程算父进程的子任务，便于统一收尸 */
    t->exit_code = 0;
    t->prio = g_tasks[me].prio;
    t->uid = g_tasks[me].uid;
    t->shared_space = 1;
    t->args[0] = 0;
    t->futex_state = 0;
    t->timed = 0;
    t->timed_out = 0;
    int k2 = 0;
    while (name[k2] && k2 < 15) {
        t->name[k2] = name[k2];
        k2++;
    }
    t->name[k2] = 0;
    task_prime(t);
    struct regs *r = (struct regs *)(t->rsp);
    r->rsp = stack;
    r->rdi = arg;
    return slot;
}

/* 信号第一版：只处理终止型（SIGKILL=9 / SIGTERM=15），直接判死并叫醒父进程 */
int sched_force_exit(int i, int code) {
    if (i < 0 || i >= MAX_TASKS || i == g_current) {
        return -1;
    }
    struct task *t = &g_tasks[i];
    if (t->state == T_FREE || t->state == T_DEAD) {
        return -1;
    }
    t->exit_code = code;
    t->state = T_DEAD;
    t->chan = 0;
    if (t->parent >= 0) {
        sched_wake(0x43484C440000ull + (uint64_t)t->parent);
    }
    return 0;
}

uint64_t sched_cr3(int i) {
    if (i < 0 || i >= MAX_TASKS) {
        return 0;
    }
    return g_tasks[i].cr3;
}

/* hold=1：建好但不放行，等调用方把该给的 fd 都安置好再 sched_go。
 * 用户态程序一被放行就去建自己的管道，fd 3/4 被它先抢了的话，
 * 内核的请求/答复管道只能退到别的号上，程序按 fd 4 写答复就全丢
 * —— b58 的 fsd/netd 启动竞态就是这么来的。 */
int sched_spawn_user_hold(const char *name, uint64_t user_entry, uint64_t user_stack,
                          uint64_t cr3, int hold) {
    int slot = -1;
    for (int i = 0; i < MAX_TASKS; i++) {
        if (g_tasks[i].state == T_FREE) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < MAX_TASKS; i++) { /* 死掉的槽位收回来继续用 */
            if (g_tasks[i].state == T_DEAD && i != g_current) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        return -1;
    }
    {
        int i = slot;
        struct task *t = &g_tasks[i];
        /* b57：两件事一起修。
         * 一是 cr3 必须在挂上 RUNNABLE 之前就填好：早期是 spawn 返回之后才
         * sched_set_cr3，中间被计时器抢走一次，调度器就会拿 cr3=0（内核页表）
         * 去跑用户入口，落在 0x1000000 上一条取指缺页。
         * 二是槽位要立刻占住：两个 spawn 交错时，后来那个会看见同一个"空槽"，
         * 两个任务挤在一个 slot 上（fsd 和 netd 就撞过，netd 干脆没跑起来）。 */
        t->state = T_BLOCKED;
        t->chan = 0;
        t->timed = 0;
        t->user = 1;
        t->cr3 = cr3;
        t->entry = (void (*)(void))user_entry;
        t->kstack_top = (uint64_t)g_stacks[i] + KSTACK_SIZE;
        t->wake = 0;
        t->chan = 0;
        t->parent = (g_current >= 0) ? g_current : -1;
        t->exit_code = 0;
        t->prio = 1;
        t->uid = (g_current >= 0) ? g_tasks[g_current].uid : 0;
        t->shared_space = 0;
        t->args[0] = 0;
        int k = 0;
        while (name[k] && k < 15) {
            t->name[k] = name[k];
            k++;
        }
        t->name[k] = 0;
        task_prime(t);
        ((struct regs *)(t->rsp))->rsp = user_stack;
        if (!hold) {
            t->state = T_RUNNABLE;
        }
        return i;
    }
    return -1;
}

/* 由中断上下文调用：保存现场，挑下一个，换栈 */
void sched_switch_from(struct regs *r) {
    if (g_current < 0) {
        return;
    }
    struct task *cur = &g_tasks[g_current];
    cur->rsp = (uint64_t)r; /* 无论睡眠还是让出，这一帧才是下次该回到的地方 */
    __asm__ volatile("fxsave64 %0" : "=m"(cur->fxs) : : "memory");

    uint64_t now = timer_ticks();
    int next = -1;
    int best = -1;
    for (int i = 1; i <= MAX_TASKS; i++) {
        int k = (g_current + i) % MAX_TASKS;
        struct task *t = &g_tasks[k];
        if (t->state == T_SLEEPING && now >= t->wake) {
            t->state = T_RUNNABLE; /* 睡够了自己变回可运行；带通道的等一次唤醒通知 */
        }
        if (t->state == T_BLOCKED && t->timed && now >= t->wake) {
            t->state = T_RUNNABLE; /* futex 到点：算超时，不算被人叫醒 */
            t->chan = 0;
            t->timed = 0;
            t->timed_out = 1;
            if (t->futex_state == 1) {
                t->futex_state = 3;
            }
        }
        if (t->state == T_RUNNABLE && t->prio > best) {
            best = t->prio;
            next = k;
        }
    }
    if (next < 0 || next == g_current) {
        cur->slice = SLICE_TICKS;
        if (cur->state != T_RUNNABLE) {
            /* 全场都在睡：自己已经在中断里（IF 是关的），必须开中断并停一下，
             * 让定时器把时间推进，否则死循环里 tick 永远不动，谁也醒不来。 */
            __asm__ volatile("sti; hlt" : : : "memory");
        }
        return;
    }

    struct task *nxt = &g_tasks[next];
    __asm__ volatile("fxrstor64 %0" : : "m"(nxt->fxs) : "memory");
    nxt->slice = SLICE_TICKS;
    g_current = next;
    g_switches++;
    ioport_switch(next); /* b135：换任务顺手换 I/O 位图 */
    gdt_set_rsp0(nxt->kstack_top);
    uint64_t want = nxt->cr3 ? nxt->cr3 : vmm_pml4();
    if (read_cr3() != want) {
        write_cr3(want); /* 每任务独立地址空间：切栈之前先把 CR3 换掉 */
    }
    switch_to(nxt->rsp);
}

/* 每个时钟中断进来 */
void sched_tick(struct regs *r) {
    /* b131：五秒一次复述，真机串口晚挂也能拿到内核现状 */
    static int late_rep;
    if (!late_rep && timer_ticks() >= 5000) {
        late_rep = 1;
        k_late_report();
    }
    serial_poll();
    if (g_current < 0) {
        return;
    }
    struct task *cur = &g_tasks[g_current];
    if (cur->state == T_RUNNABLE) {
        if (cur->slice > 0) {
            cur->slice--;
        }
        if (cur->slice == 0) {
            sched_switch_from(r);
        }
    } else {
        sched_switch_from(r);
    }
}

/* 内核自愿让出：走 0x81 门，保证和定时器抢占是同一条返回路径 */
void sched_yield(void) {
    __asm__ volatile("int $0x81" : : : "memory");
}

void sched_sleep(uint64_t ms) {
    if (g_current < 0) {
        return;
    }
    struct task *cur = &g_tasks[g_current];
    cur->wake = timer_ticks() + ms;
    cur->state = T_SLEEPING;
    sched_yield();
}

/* 阻塞在某个通道上：把任务从可运行集合里摘掉，等 sched_wake 再放回去。
 * 和 sched_sleep 的区别是"没有超时"，醒不醒完全看有没有人叫。 */
void sched_block_from(struct regs *r, uint64_t chan) {
    if (g_current < 0) {
        return;
    }
    struct task *cur = &g_tasks[g_current];
    cur->chan = chan;
    cur->state = T_BLOCKED;
    sched_switch_from(r);
}

/* 带超时的阻塞：futex 用。ms == 0 就当普通阻塞。 */
void sched_block_timed_from(struct regs *r, uint64_t chan, uint64_t ms) {
    if (g_current < 0) {
        return;
    }
    struct task *cur = &g_tasks[g_current];
    cur->chan = chan;
    cur->timed_out = 0;
    if (ms == 0) {
        cur->timed = 0;
        cur->state = T_BLOCKED;
    } else {
        cur->timed = 1;
        cur->wake = timer_ticks() + ms;
        cur->state = T_BLOCKED;
    }
    sched_switch_from(r);
}

int sched_futex_state(int i, int set) {
    if (i < 0 || i >= MAX_TASKS) {
        return 0;
    }
    int old = g_tasks[i].futex_state;
    if (set >= 0) {
        g_tasks[i].futex_state = set;
    }
    return old;
}

/* 上一轮阻塞是不是超时放出来的 */
int sched_timed_out(void) {
    if (g_current < 0) {
        return 0;
    }
    int v = g_tasks[g_current].timed_out;
    g_tasks[g_current].timed_out = 0;
    return v;
}

/* 系统调用里睡 ms 毫秒：直接把任务标成睡眠再让出，回来就是"睡完了"，
 * 不需要 rip-2 那套重试（这次系统调用已经算完成）。 */
void sched_sleep_from(struct regs *r, uint64_t ms) {
    if (g_current < 0) {
        return;
    }
    struct task *cur = &g_tasks[g_current];
    cur->wake = timer_ticks() + ms;
    cur->state = T_SLEEPING;
    sched_switch_from(r);
}

/* 内核上下文里带超时地等一个通道（b55：等 netd 投帧通知）。
 * 和 sched_block_timed_from 的区别只是不走系统调用返回路径，
 * 直接 sched_yield——和 sched_sleep 一个路子。 */
void sched_block_timed(uint64_t chan, uint64_t ms) {
    if (g_current < 0) {
        return;
    }
    struct task *cur = &g_tasks[g_current];
    cur->chan = chan;
    cur->timed = 1;
    cur->timed_out = 0;
    cur->wake = timer_ticks() + (ms ? ms : 1);
    cur->state = T_BLOCKED;
    sched_yield();
}

/* 唤醒所有阻塞在这个通道上的任务，返回叫醒几个 */
int sched_wake(uint64_t chan) {
    int n = 0;
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &g_tasks[i];
        if ((t->state == T_BLOCKED || t->state == T_SLEEPING) && t->chan == chan) {
            t->chan = 0;
            t->timed = 0;
            t->timed_out = 0;
            if (t->futex_state == 1) {
                t->futex_state = 2; /* 被叫醒：重试的 futex 直接回 0 */
            }
            t->state = T_RUNNABLE;
            t->slice = SLICE_TICKS;
            n++;
        }
    }
    return n;
}

/* 唤醒全部阻塞任务（恐慌/关盘之类要收摊的时候用） */
int sched_wake_all(void) {
    int n = 0;
    for (int i = 0; i < MAX_TASKS; i++) {
        struct task *t = &g_tasks[i];
        if (t->state == T_BLOCKED) {
            t->chan = 0;
            t->state = T_RUNNABLE;
            n++;
        }
    }
    return n;
}

int sched_blocked(int i) {
    if (i < 0 || i >= MAX_TASKS) {
        return 0;
    }
    return g_tasks[i].state == T_BLOCKED;
}

#define CHAN_CHILD(p) (0x43484C440000ull + (uint64_t)(p)) /* "CHLD"+父任务号 */

int sched_parent(int i) {
    if (i < 0 || i >= MAX_TASKS) {
        return -1;
    }
    return g_tasks[i].parent;
}

int sched_exit_code(int i) {
    if (i < 0 || i >= MAX_TASKS) {
        return -1;
    }
    return g_tasks[i].exit_code;
}

/* 死掉的任务占着槽位，等父进程收尸：这样退出码不会丢，槽位也不会被抢 */
int sched_reap(int i) {
    if (i < 0 || i >= MAX_TASKS || i == g_current) {
        return -1;
    }
    if (g_tasks[i].state != T_DEAD) {
        return -1;
    }
    g_tasks[i].state = T_FREE;
    g_tasks[i].parent = -1;
    g_tasks[i].exit_code = 0;
    g_tasks[i].prio = 1;
    return 0;
}

uint64_t sched_wait_chan(void) {
    if (g_current < 0) {
        return 0;
    }
    return CHAN_CHILD(g_current);
}

int sched_set_prio(int i, int p) {
    if (i < 0 || i >= MAX_TASKS) {
        return -1;
    }
    if (p < 0) { p = 0; }
    if (p > 3) { p = 3; }
    g_tasks[i].prio = p;
    return p;
}

/* 把一行参数塞进任务块，sys_args 再取出去 */
int sched_set_args(int i, const char *a) {
    if (i < 0 || i >= MAX_TASKS) {
        return -1;
    }
    int k = 0;
    for (; a && a[k] && k < 63; k++) {
        g_tasks[i].args[k] = a[k];
    }
    g_tasks[i].args[k] = 0;
    return k;
}

/* exec 之后任务名要跟着换成新程序，不然任务表里一直挂着老名字 */
int sched_set_name(int i, const char *n) {
    if (i < 0 || i >= MAX_TASKS) {
        return -1;
    }
    int k = 0;
    for (; n && n[k] && k < 15; k++) {
        g_tasks[i].name[k] = n[k];
    }
    g_tasks[i].name[k] = 0;
    return k;
}

const char *sched_args(int i) {
    if (i < 0 || i >= MAX_TASKS) {
        return "";
    }
    return g_tasks[i].args;
}

void sched_exit_code_set(int code) {
    if (g_current >= 0) {
        g_tasks[g_current].exit_code = code;
    }
}

void sched_exit(void) {
    if (g_current < 0) {
        for (;;) {           /* 没有当前任务就没有可退的东西，停在这儿 */
            cpu_halt();
        }
    }
    int me = g_current;
    int parent = g_tasks[me].parent;
    /* b20：线程共享父进程的 cr3，它退出时只退自己这张任务表，
     * 地址空间归创建它的进程所有，由进程退出那一次统一销毁。 */
    if (g_tasks[me].cr3 && !g_tasks[me].shared_space) {
        vmm_destroy_space(g_tasks[me].cr3);
        g_tasks[me].cr3 = 0;
    }
    g_tasks[me].state = T_DEAD;
    evt_drop(me);   /* 别让复用这个槽位的下一个任务捡到旧点击 */
    if (parent >= 0) {
        sched_wake(CHAN_CHILD(parent)); /* 叫醒在 wait 的父进程 */
    }
    sched_wake(CHAN_CHILD(me));        /* 万一有人按任务号在等它 */
    for (;;) {
        cpu_sti();   /* 系统调用门是中断门，IF 被清了，这里必须还回去 */
        sched_yield();
        cpu_halt();
    }
    __builtin_unreachable();
}

/* 开机时调用：把 kmain 这条执行流登记成 0 号任务。
 * 它没有伪造帧，因为它只会被切走，切走的那一刻 sched_switch_from 会自然存下 rsp。 */
void sched_boot(void) {
    struct task *t = &g_tasks[0];
    t->state = T_RUNNABLE;
    t->user = 0;
    t->entry = 0;
    t->kstack_top = (uint64_t)kstack_top;
    t->slice = SLICE_TICKS;
    const char *n = "boot";
    int i = 0;
    while (n[i]) { t->name[i] = n[i]; i++; }
    t->name[i] = 0;
    g_current = 0;
    g_on = 1;
    gdt_set_rsp0(t->kstack_top);
}

void sched_idle(void) {
    while (1) {
        g_idle_ticks++;
        sched_sleep(10);
    }
}
