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
    int refs; /* QK 0.3：这个对象被几张 fd 表指到。开到 1 不算完，fork/connect 会加 */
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

/* 每个任务一张 fd 表，表里放的是"对象指针"。
 * QK 0.3：以前表里直接内嵌 struct kfile，谁来共享都只能拷一份，
 * 管道还勉强能用计数顶，写模式的堆缓冲一拷就是双重释放。
 * 现在对象和表分开：对象池里的一个 kfile 带引用计数，多张表指同一份，
 * 最后一个引用放掉才真关管道、真丢缓冲。 */
#define MAX_OBJ 192

static struct kfile g_obj[MAX_OBJ];
static struct kfile *g_fd[FD_TASKS][MAX_FD];

/* 在管道上传句柄的中转槽：发送方把自己的表项搬到这里，接收方再搬进自己的表 */
struct pass_slot {
    int used;
    struct pipe *p;
    struct kfile *f; /* 所有权暂时寄存，不在任何 fd 表里 */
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
    struct kfile *h;
};

static struct svc g_svc[SVC_SLOTS];

/* ---------- QK 0.3：句柄对象池 ---------- */

void name_copy(char *dst, const char *src);

static struct kfile *kobj_new(int kind, struct pipe *pp, const char *nm) {
    for (int i = 0; i < MAX_OBJ; i++) {
        struct kfile *o = &g_obj[i];
        if (o->used) {
            continue;
        }
        o->used = 1;
        o->refs = 1;
        o->kind = kind;
        o->p = pp;
        o->writing = 0;
        o->e = 0;
        o->pos = o->len = o->cap = 0;
        o->buf = 0;
        o->nonblock = 0;
        name_copy(o->name, nm ? nm : "obj");
        return o;
    }
    return 0;
}

static void kobj_ref(struct kfile *o) {
    if (o) {
        o->refs++;
    }
}

/* 放掉一个引用；归零才真收尾。管道端计数在这里减一次——
 * 一个对象只对应一次 pipe_add_*，所以对象不灭，管道那头就一直有人拿着。 */
static void kobj_unref(struct kfile *o) {
    if (!o || !o->used) {
        return;
    }
    o->refs--;
    if (o->refs > 0) {
        return;
    }
    if (o->kind == FK_PIPE_R || o->kind == FK_PIPE_W) {
        pipe_close_end(o->p, o->kind == FK_PIPE_W);
    }
    if (o->buf) {
        kfree(o->buf);
        o->buf = 0;
    }
    o->used = 0;
    o->refs = 0;
    o->p = 0;
    o->e = 0;
    o->pos = o->len = o->cap = 0;
    o->nonblock = 0;
    o->name[0] = 0;
}

int kfile_obj_stats(int *objs_used, int *refs_total) {
    int u = 0, r = 0;
    for (int i = 0; i < MAX_OBJ; i++) {
        if (g_obj[i].used) {
            u++;
            r += g_obj[i].refs;
        }
    }
    if (objs_used) {
        *objs_used = u;
    }
    if (refs_total) {
        *refs_total = r;
    }
    return MAX_OBJ;
}

void kfile_init(void) {
    for (int t = 0; t < FD_TASKS; t++) {
        for (int i = 0; i < MAX_FD; i++) {
            g_fd[t][i] = 0;
        }
    }
    for (int i = 0; i < MAX_OBJ; i++) {
        g_obj[i].used = 0;
        g_obj[i].refs = 0;
        g_obj[i].buf = 0;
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
    if (i < 0 || i >= MAX_FD || !g_fd[tid][i]) {
        return -1;
    }
    g_fd[tid][i]->nonblock = on ? 1 : 0;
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
    if (i < 0 || i >= MAX_FD || !g_fd[t][i]) {
        return 0;
    }
    return g_fd[t][i];
}

/* 在指定任务的表里找一个空槽并返回下标 */
static int slot_free(int t) {
    for (int i = 0; i < MAX_FD; i++) {
        if (!g_fd[t][i]) {
            return i;
        }
    }
    return -1;
}

void name_copy(char *dst, const char *src) {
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
    int i = slot_free(t);
    if (i < 0) {
        return -1;
    }
    struct kfile *f = kobj_new(writing ? FK_PIPE_W : FK_PIPE_R, p, writing ? "pipe-w" : "pipe-r");
    if (!f) {
        return -1;
    }
    if (writing) {
        pipe_add_writer(p);
    } else {
        pipe_add_reader(p);
    }
    g_fd[t][i] = f;
    return i + FD_BASE;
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
    int i = fd - FD_BASE;
    g_fd[cur_tid()][i] = 0;
    kobj_unref(f);
    return 0;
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
    if (g_fd[to_tid][0]) {
        return -1; /* 已经有人占了，说明调用方搞错了 */
    }
    kobj_ref(src);
    g_fd[to_tid][0] = src;
    kprintf("[ipc] fd %d inherited by task %d as fd %d\n", fd, to_tid, FD_BASE);
    return FD_BASE;
}

/* 任务退出时把自己的句柄全关掉：管道引用计数、写缓冲都得还回去，
 * 不然读端永远等不到 EOF，堆也漏。 */
/* QK 0.3：fork 的句柄继承。父子表里的指针指向同一批对象，每个对象引用计数加一：
 * 谁先关谁减一，最后一个引用放掉才真关管道、真丢写缓冲。
 * （b124 那版之所以只敢给管道继承，是因为对象是内嵌在表里的，一拷就两份缓冲；
 *   b125 把对象搬进池、挂上 refs 之后，普通句柄也能安全继承。） */
int kfile_inherit_all(int from_tid, int to_tid) {
    if (from_tid < 0 || from_tid >= FD_TASKS || to_tid < 0 || to_tid >= FD_TASKS ||
        from_tid == to_tid) {
        return -1;
    }
    int n = 0;
    for (int i = 0; i < MAX_FD; i++) {
        struct kfile *src = g_fd[from_tid][i];
        if (g_fd[to_tid][i]) {
            kobj_unref(g_fd[to_tid][i]);
            g_fd[to_tid][i] = 0;
        }
        if (!src) {
            continue;
        }
        kobj_ref(src);
        g_fd[to_tid][i] = src;
        n++;
    }
    return n;
}

int kfile_task_fds(int tid) {
    if (tid < 0 || tid >= FD_TASKS) {
        return 0;
    }
    int n = 0;
    for (int i = 0; i < MAX_FD; i++) {
        if (g_fd[tid][i]) {
            n++;
        }
    }
    return n;
}

/* 每任务句柄用量：一行 "t<tid> fds=<n>"，只列还挂着句柄的任务 */
int kfile_task_fd_report(char *b, int max) {
    int n = 0;
    for (int t = 0; t < FD_TASKS && n < max - 24; t++) {
        int used = kfile_task_fds(t);
        if (!used) {
            continue;
        }
        char *p = b + n;
        *p++ = 't';
        if (t >= 10) {
            *p++ = (char)('0' + t / 10);
        }
        *p++ = (char)('0' + t % 10);
        *p++ = ' ';
        *p++ = 'f';
        *p++ = 'd';
        *p++ = 's';
        *p++ = '=';
        if (used >= 10) {
            *p++ = (char)('0' + used / 10);
        }
        *p++ = (char)('0' + used % 10);
        *p++ = '\n';
        n = (int)(p - b);
    }
    return n;
}

void kfile_close_all(int tid) {
    if (tid < 0 || tid >= FD_TASKS) {
        return;
    }
    int had = kfile_task_fds(tid);
    for (int i = 0; i < MAX_FD; i++) {
        struct kfile *f = g_fd[tid][i];
        if (!f) {
            continue;
        }
        g_fd[tid][i] = 0;
        kobj_unref(f);
    }
    /* QK 0.3 句柄表审计：退场时必须收干净，收不干净就是有谁漏了关 */
    if (had > 0) {
        kprintf("[file] task %d 退场回收 %d 个句柄，余 %d\n", tid, had, kfile_task_fds(tid));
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
    g_pass[slot].f = src;
    /* 源表项只置空，不关（所有权进了中转槽，引用计数原样带着） */
    g_fd[cur_tid()][fd - FD_BASE] = 0;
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
        g_pass[i].used = 0;
        g_pass[i].p = 0;
        g_pass[i].f = 0;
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
    if (slot->h) {
        kobj_unref(slot->h);
    }
    slot->h = src;
    g_fd[cur_tid()][fd - FD_BASE] = 0;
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
    kobj_ref(slot->h); /* 服务端手里那份还在，客户端这份是新引用 */
    g_fd[t][s] = slot->h;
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
        if (i < MAX_FD && !g_fd[to_tid][i]) {
            slot = i;
        }
    }
    if (slot < 0)
        for (int i = 0; i < MAX_FD; i++) {
            if (!g_fd[to_tid][i]) {
                slot = i;
                break;
            }
        }
    if (slot < 0) {
        return -1;
    }
    struct kfile *dst = kobj_new(writing ? FK_PIPE_W : FK_PIPE_R, p, writing ? "kpipe-w" : "kpipe-r");
    if (!dst) {
        return -1;
    }
    if (writing) {
        pipe_add_writer(p);
    } else {
        pipe_add_reader(p);
    }
    g_fd[to_tid][slot] = dst;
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
