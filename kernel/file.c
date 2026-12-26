#include "k.h"
#include "io.h"

/*
 * QK 0.2 第五批 D：文件描述符层
 *
 * 用户态看到的 open/read/write/close/unlink 都落到这里。读走 qfs 现成的
 * （已废）以前读走 qfs_read_range；写是"攒在堆里、关的时候一次性刷盘"，因为 QFS 的文件是
 * 一段连续扇区，边写边扩会反复搬家，攒齐再落最简单也最不容易半截文件。
 */

#define MAX_FD   16 /* b19：句柄上限 8 -> 16 */
#define FD_BASE  3
#define FD_TASKS SCHED_TASKS /* 跟 MAX_TASKS 一起走，别写死 */
#define PASS_SLOTS 8

enum { FK_FILE = 0, FK_PIPE_R = 1, FK_PIPE_W = 2 };

struct kfile {
    int used;
    int kind;
    struct pipe *p;      /* 管道两端：指向 pipe.c 里的对象 */
    int writing;
    char name[40];
    struct qfs_entry *e; /* 读模式：指向表项 */
    uint32_t pos;
    uint32_t len;
    uint32_t cap;
    uint8_t *buf;        /* 写模式：堆缓冲 */
    int nonblock;        /* 非阻塞：管道空就立刻返回 0，不睡 */
};

/* 每个任务一张 fd 表：句柄不再天然全局共享，要传就得显式 send/recv */
static struct kfile g_fd[FD_TASKS][MAX_FD];

/* 在管道上传句柄的中转槽：发送方把自己的表项搬到这里，接收方再搬进自己的表 */
struct pass_slot {
    int used;
    struct pipe *p;
    struct kfile f;
};

static struct pass_slot g_pass[PASS_SLOTS];

/* 服务注册表：名字 -> 一个句柄（管道的一端）。服务端把自己的端点交进来，
 * 客户端按名字 connect 时复制一份到自己表里。 */
/* b47：名字服务槽位 8 → 24。多了 dsk.rq/dsk.rp 这对读写代理，再算上 fs 与各窗口，
 * 8 个已经不够分，浏览器注册输入端时会静默失败（表现为窗口能画、键盘全哑） */
#define SVC_SLOTS 24
#define SVC_NAME  24

struct svc {
    int used;
    char name[SVC_NAME];
    struct kfile h;
};

static struct svc g_svc[SVC_SLOTS];

void kfile_init(void) {
    for (int t = 0; t < FD_TASKS; t++) {
        for (int i = 0; i < MAX_FD; i++) {
            g_fd[t][i].used = 0;
            g_fd[t][i].kind = FK_FILE;
            g_fd[t][i].p = 0;
            g_fd[t][i].buf = 0;
            g_fd[t][i].pos = g_fd[t][i].len = g_fd[t][i].cap = 0;
        }
    }
    for (int i = 0; i < PASS_SLOTS; i++) {
        g_pass[i].used = 0;
        g_pass[i].p = 0;
    }
    for (int i = 0; i < SVC_SLOTS; i++) {
        g_svc[i].used = 0;
        g_svc[i].name[0] = 0;
    }
}

static int cur_tid(void) {
    int t = sched_current();
    return (t < 0 || t >= FD_TASKS) ? 0 : t;
}

static struct kfile *at(int fd);

struct pipe *kfile_pipe(int fd) {
    struct kfile *f = at(fd);
    return f ? f->p : 0;
}

int kfile_set_nonblock(int fd, int on) {
    struct kfile *f = at(fd);
    if (!f) {
        return -1;
    }
    f->nonblock = on ? 1 : 0;
    return 0;
}

/* 给"别的任务"的某个 fd 设非阻塞。b57 的坑：netd 自己 set_nonblock(3,1)
 * 可能跑在内核把请求管道交过去之前，交接时新条目 nonblock 又归零，
 * 于是那次 set 白设了，netd 空读就睡死在管道上、再也不看网卡。 */
int kfile_set_nonblock_task(int tid, int fd, int on) {
    if (tid < 0 || tid >= FD_TASKS) {
        return -1;
    }
    int i = fd - FD_BASE;
    if (i < 0 || i >= MAX_FD || !g_fd[tid][i].used) {
        return -1;
    }
    g_fd[tid][i].nonblock = on ? 1 : 0;
    return 0;
}

int kfile_nonblock(int fd) {
    struct kfile *f = at(fd);
    return f ? f->nonblock : 0;
}

int kfile_kind(int fd) {
    struct kfile *f = at(fd);
    return f ? f->kind : -1;
}

static struct kfile *at(int fd) {
    int i = fd - FD_BASE;
    int t = cur_tid();
    if (i < 0 || i >= MAX_FD || !g_fd[t][i].used) {
        return 0;
    }
    return &g_fd[t][i];
}

/* 在指定任务的表里找一个空槽并返回下标 */
static int slot_free(int t) {
    for (int i = 0; i < MAX_FD; i++) {
        if (!g_fd[t][i].used) {
            return i;
        }
    }
    return -1;
}

static void name_copy(char *dst, const char *src) {
    int i = 0;
    for (; src[i] && i < 39; i++) {
        dst[i] = src[i];
    }
    dst[i] = 0;
}

/* 第十七批：内核不再打开文件。文件全在 ring3 的 fsd.qe 手里，
 * 这里只留"句柄表 + 管道 + 服务名"这三件事。 */
int kfile_open(const char *name, int writing) {
    (void)name;
    (void)writing;
    return -38; /* ENOSYS */
}

/* 把一个管道端点挂成 fd，给 pipe() 系统调用用 */
int kfile_attach_pipe(struct pipe *p, int writing) {
    int t = cur_tid();
    for (int i = 0; i < MAX_FD; i++) {
        if (!g_fd[t][i].used) {
            struct kfile *f = &g_fd[t][i];
            f->used = 1;
            f->kind = writing ? FK_PIPE_W : FK_PIPE_R;
            f->p = p;
            f->writing = 0;
            f->e = 0;
            f->pos = f->len = f->cap = 0;
            f->buf = 0;
            name_copy(f->name, writing ? "pipe-w" : "pipe-r");
            if (writing) {
                pipe_add_writer(p);
            } else {
                pipe_add_reader(p);
            }
            return i + FD_BASE;
        }
    }
    return -1;
}

int kfile_read(int fd, void *dst, uint32_t len) {
    struct kfile *f = at(fd);
    if (!f) {
        return -1;
    }
    if (f->kind == FK_PIPE_R) {
        return pipe_read(f->p, dst, len);
    }
    return -38; /* 没有文件句柄这回事了 */
}

int kfile_write(int fd, const void *src, uint32_t len) {
    struct kfile *f = at(fd);
    if (!f) {
        return -1;
    }
    if (f->kind == FK_PIPE_W) {
        return pipe_write(f->p, src, len);
    }
    return -38; /* 内核不写盘：写路径在 fsd.qe 里 */
}

int kfile_close(int fd) {
    struct kfile *f = at(fd);
    if (!f) {
        return -1;
    }
    int rc = 0;
    if (f->kind == FK_PIPE_R || f->kind == FK_PIPE_W) {
        pipe_close_end(f->p, f->kind == FK_PIPE_W);
    }
    f->used = 0;
    f->p = 0;
    return rc;
}

/* 把当前任务的某个句柄复制给刚 spawn 出来的任务，落在它的 fd 3 上。
 * 这是唯一允许"无中生有"的地方：新进程表是空的，得有人给它第一个句柄。 */
int kfile_inherit(int fd, int to_tid) {
    struct kfile *src = at(fd);
    if (!src || to_tid < 0 || to_tid >= FD_TASKS) {
        return -1;
    }
    if (to_tid == cur_tid()) {
        return -1;
    }
    struct kfile *dst = &g_fd[to_tid][0]; /* fd 3 */
    if (dst->used) {
        return -1; /* 已经有人占了，说明调用方搞错了 */
    }
    *dst = *src;
    dst->used = 1;
    if (dst->kind == FK_PIPE_R) {
        pipe_add_reader(dst->p);
    } else if (dst->kind == FK_PIPE_W) {
        pipe_add_writer(dst->p);
    }
    kprintf("[ipc] fd %d inherited by task %d as fd %d\n", fd, to_tid, FD_BASE);
    return FD_BASE;
}

/* 任务退出时把自己的句柄全关掉：管道引用计数、写缓冲都得还回去，
 * 不然读端永远等不到 EOF，堆也漏。 */
/* QK 0.3：fork 的句柄继承。管道两端把引用计数加上——父子各持一份，
 * 谁先关谁减一，最后一份关掉才真拆。普通文件不开双份：写模式的堆缓冲
 * 一拷就是双重释放，子进程要用就自己 open 一次。 */
int kfile_inherit_all(int from_tid, int to_tid) {
    if (from_tid < 0 || from_tid >= FD_TASKS || to_tid < 0 || to_tid >= FD_TASKS ||
        from_tid == to_tid) {
        return -1;
    }
    int n = 0;
    for (int i = 0; i < MAX_FD; i++) {
        struct kfile *s = &g_fd[from_tid][i];
        struct kfile *d = &g_fd[to_tid][i];
        d->used = 0;
        d->p = 0;
        d->buf = 0;
        d->len = d->cap = d->pos = 0;
        if (!s->used) {
            continue;
        }
        if (s->kind == FK_PIPE_R || s->kind == FK_PIPE_W) {
            *d = *s;
            d->buf = 0;
            if (s->kind == FK_PIPE_R) {
                pipe_add_reader(s->p);
            } else {
                pipe_add_writer(s->p);
            }
            n++;
        }
    }
    return n;
}

void kfile_close_all(int tid) {
    if (tid < 0 || tid >= FD_TASKS) {
        return;
    }
    for (int i = 0; i < MAX_FD; i++) {
        struct kfile *f = &g_fd[tid][i];
        if (!f->used) {
            continue;
        }
        if (f->kind == FK_PIPE_R || f->kind == FK_PIPE_W) {
            pipe_close_end(f->p, f->kind == FK_PIPE_W);
        }
        if (f->buf) {
            kfree(f->buf);
        }
        f->used = 0;
        f->p = 0;
        f->buf = 0;
        f->len = f->cap = f->pos = 0;
    }
}

/* 把一个句柄顺着管道传给对面的进程：发送方的表项被摘掉，所有权进中转槽。
 * 这里不减管道引用计数——只是换了个持有者，不是关闭。 */
int kfile_send(int pipe_fd, int fd) {
    struct kfile *dst = at(pipe_fd);
    struct kfile *src = at(fd);
    if (!dst || dst->kind != FK_PIPE_W) {
        return -2;
    }
    if (!src || src == dst) {
        return -3;
    }
    int slot = -1;
    for (int i = 0; i < PASS_SLOTS; i++) {
        if (!g_pass[i].used) {
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        return -4;
    }
    g_pass[slot].used = 1;
    g_pass[slot].p = dst->p;
    g_pass[slot].f = *src;
    /* 源表项只置空，不关（引用计数跟着句柄走） */
    src->used = 0;
    src->p = 0;
    src->buf = 0;
    src->len = src->cap = src->pos = 0;
    kprintf("[ipc] sendfd: fd %d handed over on a pipe\n", fd);
    sched_wake((uint64_t)dst->p);
    return 0;
}

/* 从管道那一头取一个句柄，装进当前任务的表；没有就返回 -1 让调用者睡。 */
int kfile_recv(int pipe_fd) {
    struct kfile *src = at(pipe_fd);
    if (!src || src->kind != FK_PIPE_R) {
        return -2;
    }
    for (int i = 0; i < PASS_SLOTS; i++) {
        if (!g_pass[i].used || g_pass[i].p != src->p) {
            continue;
        }
        int t = cur_tid();
        int slot = slot_free(t);
        if (slot < 0) {
            return -3;
        }
        g_fd[t][slot] = g_pass[i].f;
        g_fd[t][slot].used = 1;
        g_pass[i].used = 0;
        g_pass[i].p = 0;
        kprintf("[ipc] recvfd: got a handle as fd %d\n", slot + FD_BASE);
        return slot + FD_BASE;
    }
    return -1;
}

int name_is(const char *a, const char *b) {
    while (*a && *b) {
        if (*a != *b) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

/* 注册服务：句柄从调用者表里搬进注册表（所有权转移，不减引用计数） */
int kfile_register(const char *name, int fd) {
    struct kfile *src = at(fd);
    if (!src || !name || !name[0]) {
        return -1;
    }
    struct svc *slot = 0;
    for (int i = 0; i < SVC_SLOTS; i++) {
        if (g_svc[i].used && name_is(g_svc[i].name, name)) {
            slot = &g_svc[i]; /* 同名覆盖，方便服务重启 */
            break;
        }
        if (!g_svc[i].used && !slot) {
            slot = &g_svc[i];
        }
    }
    if (!slot) {
        return -2;
    }
    slot->used = 1;
    int k = 0;
    for (; name[k] && k < SVC_NAME - 1; k++) {
        slot->name[k] = name[k];
    }
    slot->name[k] = 0;
    slot->h = *src;
    slot->h.used = 1;
    src->used = 0;
    src->p = 0;
    src->buf = 0;
    src->len = src->cap = src->pos = 0;
    kprintf("[svc] register \"%s\" from fd %d\n", slot->name, fd);
    return 0;
}

/* 按名字连接：复制一个端点进当前任务的表 */
int kfile_connect(const char *name) {
    struct svc *slot = 0;
    for (int i = 0; i < SVC_SLOTS; i++) {
        if (g_svc[i].used && name_is(g_svc[i].name, name)) {
            slot = &g_svc[i];
            break;
        }
    }
    if (!slot) {
        return -1;
    }
    int t = cur_tid();
    int s = slot_free(t);
    if (s < 0) {
        return -2;
    }
    g_fd[t][s] = slot->h;
    g_fd[t][s].used = 1;
    if (slot->h.kind == FK_PIPE_R) {
        pipe_add_reader(slot->h.p);
    } else if (slot->h.kind == FK_PIPE_W) {
        pipe_add_writer(slot->h.p);
    }
    kprintf("[svc] connect \"%s\" -> fd %d\n", name, s + FD_BASE);
    return s + FD_BASE;
}

/* 内核把一条自己的管道交给某个任务，默认挑 fd 3（驱动的入口）。
 * want_fd 指定的位置被占时退回到"随便找个空位"，返回值才是真 fd。 */
int kfile_give_pipe_at(struct pipe *p, int writing, int to_tid, int want_fd) {
    if (!p || to_tid < 0 || to_tid >= FD_TASKS) {
        return -1;
    }
    int slot = -1;
    if (want_fd >= FD_BASE) {
        int i = want_fd - FD_BASE;
        if (i < MAX_FD && !g_fd[to_tid][i].used) {
            slot = i;
        }
    }
    if (slot < 0)
        for (int i = 0; i < MAX_FD; i++) {
            if (!g_fd[to_tid][i].used) {
                slot = i;
                break;
            }
        }
    if (slot < 0) {
        return -1;
    }
    struct kfile *dst = &g_fd[to_tid][slot];
    dst->used = 1;
    dst->kind = writing ? FK_PIPE_W : FK_PIPE_R;
    dst->p = p;
    dst->writing = 0;
    dst->e = 0;
    dst->pos = dst->len = dst->cap = 0;
    dst->buf = 0;
    dst->nonblock = 0;
    name_copy(dst->name, writing ? "kpipe-w" : "kpipe-r");
    if (writing) {
        pipe_add_writer(p);
    } else {
        pipe_add_reader(p);
    }
    kprintf("[svc] kernel pipe handed to task %d as fd %d\n", to_tid, slot + FD_BASE);
    return slot + FD_BASE;
}

int kfile_give_pipe(struct pipe *p, int writing, int to_tid) {
    return kfile_give_pipe_at(p, writing, to_tid, FD_BASE);
}

int kfile_unlink(const char *name) {
    (void)name;
    return -38; /* 删文件也归 fsd.qe */
}

/* 从用户地址拷一个 NUL 结尾的路径进内核缓冲 */
int user_str(uint64_t uva, char *dst, int max) {
    if (max <= 0) {
        return -1;
    }
    uint64_t cr3 = read_cr3();
    for (int i = 0; i < max; i++) {
        uint64_t pa = vmm_user_phys_at(cr3, uva + (uint64_t)i);
        if (pa == 0) {
            dst[i] = 0;
            return i > 0 ? i : -1;
        }
        char c = *(const char *)(pa + hhdm_offset());
        dst[i] = c;
        if (c == 0) {
            return i;
        }
    }
    dst[max - 1] = 0;
    return max - 1;
}
