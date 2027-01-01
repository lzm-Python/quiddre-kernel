#include "libc.h"

static void console_write(const char *b, size_t n);


static inline long sc6(long n, long a, long b, long c) {
    register long rax __asm__("rax") = n;
    __asm__ volatile("int $0x80"
                     : "+a"(rax)
                     : "D"(a), "S"(b), "d"(c)
                     : "memory", "rcx", "r11");
    return rax;
}

/* 第十七批：用户态也开栈保护，守卫和失败处理由 libc 提供 */
unsigned long __stack_chk_guard = 0x00000F1E5A17C0DEull;

void __stack_chk_fail(void) {
    sys_write(2, "stack smashing detected\n", 24);
    sc6(2, 127, 0, 0); /* exit(127) */
    for (;;) {
    }
}

static inline long sc4(long n, long a, long b, long c, long d) {
    register long rax __asm__("rax") = n;
    register long r10 __asm__("r10") = d; /* 第 4 个参数固定走 r10 */
    __asm__ volatile("int $0x80"
                     : "+a"(rax)
                     : "D"(a), "S"(b), "d"(c), "r"(r10)
                     : "memory", "rcx", "r11");
    return rax;
}

long sys_write(int fd, const void *buf, size_t len) { return sc6(1, fd, (long)buf, (long)len); }
long sys_exit(int code) { return sc6(2, code, 0, 0); }

long sys_read(int fd, void *buf, size_t len) { return sc6(0, fd, (long)buf, (long)len); }
long sys_open(const char *path, int flags) { return sc6(3, (long)path, flags, 0); }
long sys_close(int fd) { return sc6(4, fd, 0, 0); }
long sys_unlink(const char *path) { return sc6(5, (long)path, 0, 0); }
long sys_pipe(int fds[2]) { return sc6(6, (long)fds, 0, 0); }
void *sys_shm(int key, int pages) { return (void *)sc6(7, key, pages, 0); }
long sys_spawn(const char *path, int inherit_fd) { return sc6(8, (long)path, inherit_fd, 0); }
long sys_sendfd(int pipe_fd, int fd) { return sc6(9, pipe_fd, fd, 0); }
long sys_recvfd(int pipe_fd) { return sc6(10, pipe_fd, 0, 0); }
long sys_register(const char *name, int fd) { return sc6(11, (long)name, fd, 0); }
long sys_connect(const char *name) { return sc6(12, (long)name, 0, 0); }
long sys_set_nonblock(int fd, int on) { return sc6(13, fd, on, 0); }
long sys_net_wake(void) { return sc6(65, 0, 0, 0); }
long sys_net_ring_wait(int ms) { return sc6(66, ms, 0, 0); }
void sys_sleep(int ms) { sc6(14, ms, 0, 0); }
unsigned long sys_uptime(void) { return (unsigned long)sc6(63, 0, 0, 0); }
long sys_ldev_claim(int id) { return sc6(81, id, 0, 0); }

long sys_kbd_feed(const void *buf, int len) { return sc6(82, (long)buf, len, 0); }

long sys_ldev_stats(char *buf, int max) { return sc6(83, (long)buf, max, 0); }

long sys_mouse_feed(const void *buf, int len) { return sc6(84, (long)buf, len, 0); }

long sys_https(const char *url, void *buf, int cap) { return sc6(46, (long)url, (long)buf, (long)cap); }
long sys_surface(int w, int h) { return sc6(15, w, h, 0); }
long sys_surface_grab(int tid, void *uva, int cap) { return sc6(87, (long)tid, (long)uva, cap); }

long sys_evt_post(int tid, int kind, int x, int y) {
    return sc6(91, tid, kind, ((x & 0xFFFF) << 16) | (y & 0xFFFF));
}
long sys_surface_list(char *buf, int max) { return sc6(88, (long)buf, max, 0); }
long sys_surface_share(int tid, unsigned long uva) { return sc6(93, (long)tid, (long)uva, 0); }
long sys_screen_map(void *info) { return sc6(16, (long)info, 0, 0); }
long sys_screen_release(void) { return sc6(17, 0, 0, 0); }
long sys_display(void *info) { return sc6(21, (long)info, 0, 0); }

long sys_disp_info(void *info) { return sc6(53, (long)info, 0, 0); }
long sys_mouse_info(void) { return sc6(58, 0, 0, 0); }

/* 内核这几个口子读的是 int 数组（4/4/6 个 int），这里必须用 int 打包。
   早先写成 long 数组，内核按 int 解出来 w 变 y、h 变 0，刷新区域直接是空的。 */
long sys_disp_fill(int x, int y, int w, int h, unsigned color) {
    int q[5];
    q[0] = x; q[1] = y; q[2] = w; q[3] = h; q[4] = (int)color;
    return sc6(54, (long)q, 0, 0);
}

long sys_disp_copy(int sx, int sy, int dx, int dy, int w, int h) {
    int q[6];
    q[0] = sx; q[1] = sy; q[2] = dx; q[3] = dy; q[4] = w; q[5] = h;
    return sc6(55, (long)q, 0, 0);
}

long sys_disp_flush(int x, int y, int w, int h) {
    int q[4];
    q[0] = x; q[1] = y; q[2] = w; q[3] = h;
    return sc6(56, (long)q, 0, 0);
}
long sys_tasks(char *buf, int max) { return sc6(22, (long)buf, max, 0); }
long sys_edid_info(void *info) { return sc6(59, (long)info, 0, 0); }
long sys_modes_info(void *out, int max) { return sc6(60, (long)out, max, 0); }
long sys_readdir(char *buf, int max) { return sc6(43, (long)buf, (long)max, 0); }
long sys_spawn_image(const void *img, unsigned len, const char *args) { return sc6(23, (long)img, len, (long)args); }
long sys_spawn_image2(const void *img, unsigned len, const char *args, const char *name) {
    return sc4(23, (long)img, (long)len, (long)args, (long)name); /* 第 4 个参数走 r10 */
}
long sys_blob(const char *name, void *buf, unsigned max) { return sc6(44, (long)name, (long)buf, (long)max); }
/* 环境变量：crt0 一进 _start 就把内核摆好的 envp 交给这里记着，
 * getenv 直接在这张表里按 "名字=" 找。这一版只读，不提供 setenv。 */
char **__qk_envp = 0;

void __libc_envp(char **envp) { __qk_envp = envp; }

char *getenv(const char *name) {
    if (!name || !__qk_envp) {
        return 0;
    }
    int n = 0;
    while (name[n]) {
        n++;
    }
    for (char **e = __qk_envp; *e; e++) {
        int k = 0;
        while (k < n && (*e)[k] == name[k]) {
            k++;
        }
        if (k == n && (*e)[k] == '=') {
            return *e + n + 1;
        }
    }
    return 0;
}

long sys_wait(int tid, int *code) { return sc6(24, tid, (long)code, 0); }
long sys_wait_nb(int tid, int *code) { return sc6(24, tid, (long)code, 1); } /* 没有就立刻回 -11 */
long sys_setprio(int tid, int prio) { return sc6(25, tid, prio, 0); } /* tid<=0 表示自己 */
long sys_futex(int *addr, int op, int val, int ms) { return sc4(26, (long)addr, op, (long)val, (long)ms); }
long sys_args(char *buf, int max) { return sc6(27, (long)buf, max, 0); }
long sys_time(void *t) { return sc6(28, (long)t, 0, 0); }
long sys_power(int mode) { return sc6(29, mode, 0, 0); }
long sys_pci(char *buf, int max) { return sc6(30, (long)buf, max, 0); }
long sys_cap_admin(void *out) { return sc6(31, (long)out, 0, 0); }
long sys_cap_check(long v) { return sc6(32, v, 0, 0); }
long sys_brk(void *addr) { return sc6(33, (long)addr, 0, 0); }

long sys_klog(char *buf, int max) { return sc6(35, (long)buf, (long)max, 0); }
void *sys_mmap(unsigned long len, int prot) {
    long r = sc6(36, (long)len, (long)prot, 0);
    return r < 0 ? 0 : (void *)r;
}
long sys_munmap(void *addr, unsigned long len) { return sc6(37, (long)addr, (long)len, 0); }
/* b150：按指定地址映射。成功返回起始地址，失败返回负数（-17 表示那块已经有人了） */
long sys_map_at(void *uva, unsigned long len, int prot) {
    return sc6(89, (long)uva, (long)len, (long)prot);
}
/* b152：按名字反查 syscall 号。命中返回号，没有返回 -2 */
long sys_abi_find(const char *name, int len) { return sc6(90, (long)name, (long)len, 0); }

int sys_getuid(void) { return (int)sc6(38, 0, 0, 0); }
int sys_setuid(int uid) { return (int)sc6(39, (long)uid, 0, 0); }
int sys_thread(void (*entry)(void *), void *stack_top, void *arg) {
    return (int)sc6(40, (long)entry, (long)stack_top, (long)arg);
}
int sys_kill(int tid, int sig) { return (int)sc6(41, (long)tid, (long)sig, 0); }
unsigned long sys_clock(void) { return (unsigned long)sc6(42, 0, 0, 0); }
long sys_ahci(void *buf) { return sc6(45, (long)buf, 0, 0); }

long sys_fs_key(void) {
    unsigned int v = 0;
    long r = sc6(34, (long)&v, 0, 0);
    return r < 0 ? r : (long)v;
}

long sys_pci_nic(void *out) { return sc6(61, (long)out, 0, 0); }

/* QK 0.3：设备所有权。驱动在 ring3 认领设备、拿中断事件口、自己 ack */
long sys_dev_enum(void *buf, long max) { return sc6(67, (long)buf, max, 0); }
long sys_dev_claim(long idx) { return sc6(68, idx, 0, 0); }
long sys_dev_irq_open(long idx) { return sc6(69, idx, 0, 0); }
long sys_dev_irq_ack(long idx) { return sc6(70, idx, 0, 0); }
long sys_dev_release(long idx) { return sc6(71, idx, 0, 0); }
long sys_abi_info(void *buf, long max) { return sc6(72, (long)buf, max, 0); }
long sys_fork(void) { return sc6(73, 0, 0, 0); }

/* QK 0.3 第二刀：把一次网络请求转给 netd（内核只做转发，不懂 TCP/TLS） */
long sys_net_call(void *req) { return sc6(74, (long)req, 0, 0); }
long sys_fd_stats(void *buf, long max) { return sc6(75, (long)buf, max, 0); }
long sys_slab_stats(void *buf, long max) { return sc6(76, (long)buf, max, 0); }
long sys_uva_stats(void *buf, long max) { return sc6(78, (long)buf, max, 0); }
long sys_mm_info(void *buf, long max) { return sc6(79, (long)buf, max, 0); }
long sys_exec(const char *path, const char *args) { return sc6(80, (long)path, (long)args, 0); }
long sys_mmio_map(unsigned long phys, long len) { return sc6(57, (long)phys, len, 0); }

long sys_mouse_inject(int dx, int dy, unsigned btn) {
    return sc6(86, (long)(dx & 0xFF), (long)(dy & 0xFF), (long)(btn & 7));
}

long sys_kbd_inject(unsigned char sc) {
    return sc6(85, (long)sc, 0, 0);
}

void *sys_dma_alloc(int pages, unsigned long *phys) {
    long r = sc6(62, pages, (long)phys, 0);
    return (void *)r;
}

size_t strlen(const char *s) {
    size_t n = 0;
    while (s && s[n]) {
        n++;
    }
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) {
        a++;
        b++;
    }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

char *strcpy(char *d, const char *s) {
    char *r = d;
    while ((*d++ = *s++)) {
    }
    return r;
}

void *memcpy(void *d, const void *s, size_t n) {
    unsigned char *dd = (unsigned char *)d;
    const unsigned char *ss = (const unsigned char *)s;
    for (size_t i = 0; i < n; i++) {
        dd[i] = ss[i];
    }
    return d;
}

void *memset(void *d, int c, size_t n) {
    unsigned char *dd = (unsigned char *)d;
    for (size_t i = 0; i < n; i++) {
        dd[i] = (unsigned char)c;
    }
    return d;
}

/* 用户堆：从 0x3000000 起往上顶，页由内核的 #PF 按需补。
 * 不做 free 合并——这一批只要"能 malloc 出东西来"。 */
#define USER_HEAP_START 0x3000000UL
static unsigned long g_brk = USER_HEAP_START;

void *malloc(size_t n) {
    unsigned long p = (g_brk + 15) & ~15UL;
    g_brk = p + n;
    return (void *)p;
}

void free(void *p) {
    (void)p;
}

static char g_out[128];

int putchar(int c) {
    char ch = (char)c;
    console_write((char *)&ch, 1);
    return c;
}

int puts(const char *s) {
    console_write(s, strlen(s));
    console_write("\n", 1);
    return 0;
}

static void fmt_uint(char **p, unsigned long v, int base, int pad) {
    char tmp[24];
    int n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    }
    while (v) {
        int d = (int)(v % (unsigned long)base);
        tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v /= (unsigned long)base;
    }
    while (n < pad) {
        *(*p)++ = '0';
        pad--;
    }
    while (n) {
        *(*p)++ = tmp[--n];
    }
}

/* 控制台是 ring3 的 console 服务（由 wm 注册）。连上了写进去，连不上退回串口。
 * 这样被 wm 拉起来的程序，输出能出现在它的终端窗口里。 */
static int g_con = -2;

void sys_console_off(void) { g_con = -1; }

static void console_write(const char *b, size_t n) {
    if (g_con == -2) {
        int fd = (int)sys_connect("console");
        g_con = fd >= 0 ? fd : -1;
    }
    if (g_con >= 0 && sys_write(g_con, b, n) == (long)n) {
        return;
    }
    sys_write(1, b, n);
}

int printf(const char *fmt, ...) {
    __builtin_va_list ap;
    __builtin_va_start(ap, fmt);
    char *p = g_out;
    for (; *fmt; fmt++) {
        if (*fmt != '%') {
            *p++ = *fmt;
            continue;
        }
        fmt++;
        int pad = 0;
        while (*fmt >= '0' && *fmt <= '9') {
            pad = pad * 10 + (*fmt - '0');
            fmt++;
        }
        if (*fmt == 'l') {
            fmt++;
        }
        switch (*fmt) {
        case 'd': {
            long v = __builtin_va_arg(ap, long);
            if (v < 0) {
                *p++ = '-';
                fmt_uint(&p, (unsigned long)(-v), 10, pad);
            } else {
                fmt_uint(&p, (unsigned long)v, 10, pad);
            }
            break;
        }
        case 'u':
            fmt_uint(&p, __builtin_va_arg(ap, unsigned long), 10, pad);
            break;
        case 'x':
            fmt_uint(&p, __builtin_va_arg(ap, unsigned long), 16, pad);
            break;
        case 'p':
            *p++ = '0';
            *p++ = 'x';
            fmt_uint(&p, __builtin_va_arg(ap, unsigned long), 16, 0);
            break;
        case 'c':
            *p++ = (char)__builtin_va_arg(ap, int);
            break;
        case 's': {
            const char *s = __builtin_va_arg(ap, const char *);
            while (s && *s) {
                *p++ = *s++;
            }
            break;
        }
        case '%':
            *p++ = '%';
            break;
        default:
            *p++ = '?';
            break;
        }
    }
    __builtin_va_end(ap);
    long n = (long)(p - g_out);
    console_write(g_out, (size_t)n);
    return (int)n;
}
