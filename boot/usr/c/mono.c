/* mono.qe —— QK 0.3 的 MONO 兼容层
 *
 * 第一块（b148）：读懂 DOS 头、PE 签名、COFF 头、PE32+ 可选头、段表。
 * 第二块（b149）：按段拷体、按 .reloc 做 DIR64 重定位、跳到入口执行。
 * 第三块（b151）：导入表。读数据目录第 1 项，把 IAT 槽填成 QK 自己的桩
 *   函数——样本像真 Windows 程序那样 call [IAT] 调 KERNEL32.dll 的 WriteFile。
 * 第四块（b152，本版）：符号解析走内核。桩里的 syscall 号不再写死，装载时用
 *   90 号 abi_find 拿内核冻结表反查；QK32 那张 Win32 名 -> (QK 名, 桩, 号槽)
 *   的表是一处一行，加函数不用碰装载逻辑。
 *
 * 第五块（b153，本版）：文件。CreateFileA/ReadFile/CloseHandle 三个桩不只是一条
 *   syscall——QK 的文件在 ring3 的 fsd.qe 后面，桩要发 qk_fsreq、等 qk_fsrep、
 *   再把内容搬回来，所以这三行走 QK32_CALL（桩调回 C），另两个走 QK32_SYSCALL。
 *   样本因此能读 readme.txt 并打出来：这是第一次有 PE 在 QK 里读到了盘上的东西。
 *
 * 第六块（b154，本版）：写盘。fsd 的 QK_FS_WRITE 只认外壳手里的管理员键，
 *   ring3 应用拿不到（直接发就是 -13）。所以写盘走桌面开的代理服务
 *   dsk.rq / dsk.rp：mono 把内容攒进本地缓冲，CloseHandle 时一次性交给桌面代写。
 *   WriteFile 因此也变成 QK32_CALL：句柄 1/2 是标准输出，文件句柄才进缓冲。
 *
 * 桩函数五个：WriteFile、ExitProcess、CreateFileA、ReadFile、CloseHandle。
 * 别的符号一律拒绝（宁可不跑，也不乱跳）。
 * 桩走"裸函数 + Windows 调用约定寄存器"：PE 传参在 rcx/rdx/r8，桩把 rdx/r8
 * 挪到 rsi/rdx，再把 rax 设成 QK 的 syscall 号，int 0x80。不可见的 ABI 转换全在这里。
 *
 * 仍然不做的：TLS 回调、异常表、资源、重定位以外的段属性、Win32 堆。
 */
#include "libc.h"
#include "qkfs.h"

extern const unsigned char g_pe_sample[];
extern const int g_pe_sample_len;

/* GetCommandLineA 交出去的那一行：命令行点名就用原行，否则退成程序名。 */
static char g_cmdline[160] = "";
static int g_cmdline_fixed;

static unsigned rd16(const unsigned char *p) { return (unsigned)p[0] | ((unsigned)p[1] << 8); }
static unsigned rd32(const unsigned char *p) {
    return (unsigned)p[0] | ((unsigned)p[1] << 8) | ((unsigned)p[2] << 16) | ((unsigned)p[3] << 24);
}
static unsigned long long rd64(const unsigned char *p) {
    return (unsigned long long)rd32(p) | ((unsigned long long)rd32(p + 4) << 32);
}

static void p(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    if (n) sys_write(1, s, (size_t)n);
}
static void phex(unsigned long long v) {
    p("0x");
    int started = 0;
    for (int i = 15; i >= 0; i--) {
        unsigned d = (unsigned)((v >> (i * 4)) & 0xF);
        if (!started && d == 0 && i > 0) continue;
        started = 1;
        char c = (char)(d < 10 ? '0' + d : 'a' + (d - 10));
        sys_write(1, &c, 1);
    }
}
static void pdec(long v) {
    char t[24]; int k = 0;
    if (v < 0) { p("-"); v = -v; }
    if (v == 0) { p("0"); return; }
    while (v) { t[k++] = (char)('0' + v % 10); v /= 10; }
    char b[24]; int n = 0;
    while (k > 0) b[n++] = t[--k];
    sys_write(1, b, (size_t)n);
}

#define MAXSEC 16

/* ---------- Win32 桩 ----------
 * PE 那边按 Windows x64 约定传参：rcx/rdx/r8/r9。桩是裸函数，第一件事就是把
 * 寄存器搬成 QK 的写法（rax=号，rdi/rsi/rdx），再 int 0x80。中间不碰栈，
 * 所以不会和 PE 的栈帧打架。
 *
 * b152 起，桩里的 syscall 号不再写死：从 g_*_nr 里读，那个值在装载时向内核的
 * 冻结表（abi_find）问出来。号要是被挪了，解析那一步就失败，不会静悄悄调到
 * 别的号上——b150 撞 88 号那次的教训。 */
static volatile int g_exit_nr __attribute__((used)) = -1;

__attribute__((naked)) static void pe_exitprocess(void) {
    /* ExitProcess(code): rcx=code。这一版固定按 0 退——QK 的 exit 只看 rdi。 */
    __asm__("mov g_exit_nr(%rip), %eax\n\t"
            "xor %edi, %edi\n\t"
            "int $0x80\n\t"
            "ret");
}

/* ---------- 文件：走 fsd 的 fs.req / fs.rep ----------
 * QK 里没有"文件描述符"这层东西：读文件是问 ring3 的 fsd.qe 要一段内容。
 * 所以 CreateFileA 只是把名字记进本地表（真读在 ReadFile 里按偏移发），
 * 句柄就是这张表的下标 + 1。fsd 单次最多回 3000 字节，多读要接着发。 */
#define QK32_FILES 4
#define QK32_FILE_MAX 3000

static int g_frq = -1;
static int g_frp = -1;
static char g_fname[QK32_FILES][40];
static unsigned int g_foff[QK32_FILES];
static int g_fused[QK32_FILES];
static int g_fwr[QK32_FILES];      /* 这个句柄是写模式（CreateFileA 带 GENERIC_WRITE） */

#define QK32_WBUF 4096
static unsigned char g_wbuf[QK32_WBUF];
static unsigned int g_wlen;        /* 攒了多少；一次只写一个文件 */
static int g_wfd = -1;             /* 正在攒的那个下标，-1 表示没有 */

/* ---------- 写盘代理：dsk.rq / dsk.rp ----------
 * 桌面开的服务。请求 = struct qk_proxreq{op,len,name[40]} + len 字节内容，
 * 答复 = struct qk_proxrep{status,len}。桌面把内容整份交给 fsd 用管理员键写。 */
static int fs_wait(int fd, void *dst, int len);

static int g_preq = -1;            /* 我们往这里写请求 */
static int g_prep = -1;            /* 我们从这里读答复 */

static int prox_svc(void) {
    if (g_preq >= 0) {
        return 0;
    }
    int a = (int)sys_connect(QK_PROX_SVC_REQ);
    int b = (int)sys_connect(QK_PROX_SVC_REP);
    if (a < 0 || b < 0) {
        return -1;
    }
    g_preq = a;
    g_prep = b;
    sys_set_nonblock(g_prep, 1);
    return 0;
}

/* 交给桌面写一份 name。回 0 成功，负数失败（-9 是"桌面还没起来"） */
static int prox_write(const char *name, const unsigned char *data, unsigned int len) {
    if (len > QK_PROX_MAX) {
        return -7;
    }
    if (prox_svc() != 0) {
        return -9;
    }
    struct qk_proxreq q;
    unsigned char *qp = (unsigned char *)&q;
    for (unsigned i = 0; i < sizeof(q); i++) {
        qp[i] = 0;
    }
    q.op = QK_PROX_WRITE;
    q.len = len;
    for (int k = 0; k < 39; k++) {
        q.name[k] = name[k];
        if (!name[k]) break;
    }
    if (sys_write(g_preq, &q, sizeof(q)) != (long)sizeof(q)) {
        return -8;
    }
    if (len && sys_write(g_preq, data, len) != (long)len) {
        return -8;
    }
    struct qk_proxrep r;
    if (fs_wait(g_prep, &r, sizeof(r)) != 0) {
        return -7;
    }
    return r.status;
}

static int fs_svc(void) {
    if (g_frq >= 0) {
        return 0;
    }
    int a = (int)sys_connect(QK_FS_SVC_REQ);
    int b = (int)sys_connect(QK_FS_SVC_REP);
    if (a < 0 || b < 0) {
        p("[mono] 连不上 fs 服务（fs.req/fs.rep）\n");
        return -1;
    }
    g_frq = a;
    g_frp = b;
    sys_set_nonblock(g_frp, 1);
    return 0;
}

/* 从这条管道上等够 len 字节。500 轮 × 2ms。 */
static int fs_wait(int fd, void *dst, int len) {
    unsigned char *q = (unsigned char *)dst;
    int got = 0;
    for (int t = 0; t < 500 && got < len; t++) {
        long n = sys_read(fd, q + got, len - got);
        if (n > 0) {
            got += (int)n;
            t = 0;
        } else {
            sys_sleep(2);
        }
    }
    return got == len ? 0 : -1;
}

/* 发一条 fs 请求，把答复体收进 out。回实际字节数，负数是错。
 * 每次自带一条答复管道（sendfd 交出去），所以桌面同时在读写盘也不抢。 */
static int fs_req(struct qk_fsreq *q, unsigned char *out, unsigned int cap) {
    if (fs_svc() != 0) {
        return -9;
    }
    int pp[2];
    pp[0] = -1;
    pp[1] = -1;
    int rep = g_frp;
    int priv = 0;
    if (sys_pipe(pp) == 0 && sys_sendfd(g_frq, pp[1]) == 0) {
        rep = pp[0]; /* pp[1] 那一格已经被交出去，本进程不用再关 */
        priv = 1;
    } else if (pp[0] >= 0) {
        sys_close(pp[0]);
        sys_close(pp[1]);
    }
    if (sys_write(g_frq, q, sizeof(*q)) != (long)sizeof(*q)) {
        if (priv) {
            sys_close(rep);
        }
        return -8;
    }
    struct qk_fsrep r;
    if (fs_wait(rep, &r, sizeof(r)) != 0) {
        if (priv) {
            sys_close(rep);
        }
        return -7;
    }
    if (r.status != 0) {
        if (priv) {
            sys_close(rep);
        }
        return r.status;
    }
    unsigned int want = r.len;
    if (want > cap) {
        want = cap;
    }
    if (want && fs_wait(rep, out, (int)want) != 0) {
        if (priv) {
            sys_close(rep);
        }
        return -6;
    }
    if (priv) {
        sys_close(rep);
    }
    return (int)want;
}

static void req_zero(struct qk_fsreq *q) {
    unsigned char *qp = (unsigned char *)q;
    for (unsigned i = 0; i < sizeof(*q); i++) {
        qp[i] = 0;
    }
}

static void req_name(struct qk_fsreq *q, const char *name) {
    for (int k = 0; k < 39; k++) {
        q->name[k] = name[k];
        if (!name[k]) break;
    }
}

/* 读 name 的 [off, off+len)，内容写进 out。回实际字节数，负数是错。 */
static int fs_read_at(const char *name, unsigned int off, unsigned int len, void *out) {
    struct qk_fsreq q;
    req_zero(&q);
    q.op = QK_FS_READ;
    q.off = off;
    q.len = len;
    req_name(&q, name);
    return fs_req(&q, (unsigned char *)out, len);
}

/* ---------- 目录：QK_FS_LIST 回来是一段文本 "名字 大小\n" ---------- */
struct qk_list_ent {
    char name[40];
    unsigned int size;
};

#define QK_LIST_MAX 32
static struct qk_list_ent g_list[QK_LIST_MAX];
static int g_ln;

static int fs_list(void) {
    static unsigned char txt[3100];
    struct qk_fsreq q;
    req_zero(&q);
    q.op = QK_FS_LIST;
    int n = fs_req(&q, txt, sizeof(txt) - 1);
    g_ln = 0;
    if (n <= 0) {
        return n < 0 ? n : 0;
    }
    txt[n] = 0;
    int i = 0;
    while (i < n && g_ln < QK_LIST_MAX) {
        struct qk_list_ent *e = &g_list[g_ln];
        int k = 0;
        while (i < n && txt[i] != ' ' && k < 39) {
            e->name[k++] = (char)txt[i++];
        }
        e->name[k] = 0;
        while (i < n && txt[i] == ' ') {
            i++;
        }
        unsigned int sz = 0;
        while (i < n && txt[i] >= '0' && txt[i] <= '9') {
            sz = sz * 10 + (unsigned int)(txt[i++] - '0');
        }
        e->size = sz;
        while (i < n && txt[i] != '\n') {
            i++;
        }
        if (i < n) {
            i++;
        }
        if (e->name[0]) {
            g_ln++;
        }
    }
    return g_ln;
}

/* ---------- FindFirstFileA / FindNextFileA ----------
 * Windows 的 WIN32_FIND_DATAA 是 320 字节：属性在 0、大小在 28/32、文件名在 44。 */
#define FIND_SIZE 320
#define FIND_HBASE 0x300L
static int g_li;

static void find_fill(unsigned char *d, const struct qk_list_ent *e) {
    for (int i = 0; i < FIND_SIZE; i++) {
        d[i] = 0;
    }
    d[0] = 0x20; /* FILE_ATTRIBUTE_ARCHIVE */
    d[28] = 0;   /* nFileSizeHigh */
    d[29] = 0;
    d[30] = 0;
    d[31] = 0;
    d[32] = (unsigned char)(e->size & 0xFF);
    d[33] = (unsigned char)((e->size >> 8) & 0xFF);
    d[34] = (unsigned char)((e->size >> 16) & 0xFF);
    d[35] = (unsigned char)((e->size >> 24) & 0xFF);
    for (int k = 0; k < 259; k++) {
        d[44 + k] = (unsigned char)e->name[k];
        if (!e->name[k]) break;
    }
}

static long qk32_findfirst(const char *pattern, unsigned char *data) {
    (void)pattern;
    int n = fs_list();
    if (n <= 0) {
        return -1;
    }
    g_li = 0;
    find_fill(data, &g_list[0]);
    return FIND_HBASE;
}

static int qk32_findnext(long h, unsigned char *data) {
    if (h != FIND_HBASE) {
        return 0;
    }
    g_li++;
    if (g_li >= g_ln) {
        return 0;
    }
    find_fill(data, &g_list[g_li]);
    return 1;
}

static int qk32_findclose(long h) {
    if (h != FIND_HBASE) {
        return 0;
    }
    g_ln = 0;
    g_li = 0;
    return 1;
}

/* 把整份文件读进 dst（边读边退，fsd 单次上限 3000）。回总字节数。 */
static int read_all(const char *name, unsigned char *dst, unsigned int cap) {
    unsigned int off = 0;
    for (;;) {
        if (off >= cap) {
            break;
        }
        unsigned int chunk = 3000;
        if (off + chunk > cap) {
            chunk = cap - off;
        }
        int n = fs_read_at(name, off, chunk, dst + off);
        if (n < 0) {
            return n;
        }
        if (n == 0) {
            break;
        }
        off += (unsigned int)n;
        if ((unsigned int)n < chunk) {
            break;
        }
    }
    return (int)off;
}

static int load_image(const unsigned char *f, int len, int force_shift);

/* 从盘上按名字装一份 PE：绕过内置样本，整份读进 mmap 缓冲再交给装载器。 */
static int run_from_disk(const char *name) {
    unsigned char *buf = (unsigned char *)sys_mmap(1u << 20, 7);
    if (!buf) {
        p("[mono] 拿不到 1 MiB 缓冲\n");
        return 18;
    }
    int n = read_all(name, buf, 1u << 20);
    if (n <= 0) {
        p("[mono] 盘上没有 ");
        p(name);
        p("，码 ");
        pdec(n);
        p("\n");
        sys_munmap(buf, 1u << 20);
        return 19;
    }
    p("[mono] 盘上读到 ");
    pdec(n);
    p(" 字节\n");
    /* 没人在命令行上点名的时候，命令行就当成"这个名字"——真程序的
     * GetCommandLineA 至少不该是空串。 */
    if (!g_cmdline_fixed) {
        int k = 0;
        while (name[k] && k < 150) {
            g_cmdline[k] = name[k];
            k++;
        }
        g_cmdline[k] = 0;
    }
    int rc = load_image(buf, n, 0);
    sys_munmap(buf, 1u << 20);
    return rc;
}

/* CreateFileA(name, access)：只记名字与偏移，返回伪句柄（下标 + 0x100）；满了给 -1
 *（就是 Windows 的 INVALID_HANDLE_VALUE 那个值）。句柄不从 1 起，是因为
 * Windows 把 1/2 留给了标准输出——b154 第一版就栽在这儿：写句柄 1 被当 stdout。 */
static long qk32_createfile(const char *name, unsigned int access) {
    if (!name || !name[0]) {
        return -1;
    }
    /* 上一个写句柄没关就又开一个：先把攒着的落下去，别丢内容。 */
    if (g_wfd >= 0) {
        int rc = prox_write(g_fname[g_wfd], g_wbuf, g_wlen);
        for (int t = 0; t < 600 && rc == -9; t++) {
            sys_sleep(5);
            rc = prox_write(g_fname[g_wfd], g_wbuf, g_wlen);
        }
        g_wfd = -1;
        g_wlen = 0;
    }
    for (int i = 0; i < QK32_FILES; i++) {
        if (!g_fused[i]) {
            g_fused[i] = 1;
            g_foff[i] = 0;
            g_fwr[i] = (access & 0x40000000u) ? 1 : 0;   /* GENERIC_WRITE */
            for (int k = 0; k < 39; k++) {
                g_fname[i][k] = name[k];
                if (!name[k]) break;
            }
            g_fname[i][39] = 0;
            if (g_fwr[i]) {
                g_wfd = i;
                g_wlen = 0;
            }
            return i + 0x100;
        }
    }
    return -1;
}

/* WriteFile(h, buf, n, &written)：h 是 1/2 就走标准输出，文件句柄且写模式就攒起来。
 * 回 1 成功 / 0 失败（Windows 的 BOOL）。 */
static int qk32_writefile(long h, const unsigned char *buf, unsigned int n, unsigned int *written) {
    if (h == 1 || h == 2) {
        long w = sys_write(1, buf, (size_t)n);
        if (written) {
            *written = w > 0 ? (unsigned int)w : 0;
        }
        return 1;
    }
    int i = (int)h - 0x100;
    if (i < 0 || i >= QK32_FILES || !g_fused[i] || !g_fwr[i] || g_wfd != i) {
        return 0;
    }
    if (n > QK32_WBUF - g_wlen) {
        n = QK32_WBUF - g_wlen;
    }
    for (unsigned int k = 0; k < n; k++) {
        g_wbuf[g_wlen + k] = buf[k];
    }
    g_wlen += n;
    if (written) {
        *written = n;
    }
    return 1;
}

/* ReadFile(h, buf, n, &got, ov)：从上次的偏移接着读，返回 1 成功 / 0 失败 */
static int qk32_readfile(long h, unsigned char *buf, unsigned int n, unsigned int *got) {
    int i = (int)h - 0x100;
    if (i < 0 || i >= QK32_FILES || !g_fused[i]) {
        return 0;
    }
    if (n > QK32_FILE_MAX) {
        n = QK32_FILE_MAX;
    }
    int r = fs_read_at(g_fname[i], g_foff[i], n, buf);
    if (r < 0) {
        p("[mono] ReadFile 失败，码 "); pdec(r); p("\n");
        return 0;
    }
    g_foff[i] += (unsigned int)r;
    if (got) {
        *got = (unsigned int)r;
    }
    return 1;
}

static int qk32_closehandle(long h) {
    int i = (int)h - 0x100;
    if (i < 0 || i >= QK32_FILES || !g_fused[i]) {
        return 0;
    }
    if (g_fwr[i] && g_wfd == i) {
        /* 桌面的写代理可能还没起来（mono 比 dsk 早拉起），等它一会儿。 */
        int rc = prox_write(g_fname[i], g_wbuf, g_wlen);
        for (int t = 0; t < 600 && rc == -9; t++) {
            sys_sleep(5);
            rc = prox_write(g_fname[i], g_wbuf, g_wlen);
        }
        if (rc != 0) {
            p("[mono] WriteFile 落盘失败，码 ");
            pdec(rc);
            p("\n");
        } else {
            p("[mono] 落盘 ");
            pdec((long)g_wlen);
            p(" 字节 -> ");
            p(g_fname[i]);
            p("\n");
        }
        g_wfd = -1;
        g_wlen = 0;
    }
    g_fused[i] = 0;
    g_fwr[i] = 0;
    return 1;
}

/* 这三个不是一条 syscall 能办完的，桩得真调回 C。地址放在槽里、由链接器填，
 * 桩只从槽里取——和前面"号槽"是同一个道理：不在机器码里写死绝对地址。 */
static volatile unsigned long long g_fn_create __attribute__((used)) = (unsigned long long)&qk32_createfile;
static volatile unsigned long long g_fn_write __attribute__((used)) = (unsigned long long)&qk32_writefile;
static volatile unsigned long long g_fn_read __attribute__((used)) = (unsigned long long)&qk32_readfile;
static volatile unsigned long long g_fn_close __attribute__((used)) = (unsigned long long)&qk32_closehandle;
static volatile unsigned long long g_fn_find1 __attribute__((used)) = (unsigned long long)&qk32_findfirst;
static volatile unsigned long long g_fn_findn __attribute__((used)) = (unsigned long long)&qk32_findnext;
static volatile unsigned long long g_fn_findc __attribute__((used)) = (unsigned long long)&qk32_findclose;

/* 调 C 前要把 rsp 调平：进裸函数时 rsp ≡ 8 (mod 16)，call 之后 C 那边要求
 * 进来时 ≡ 8，所以先 sub 8、call、add 8。 */
__attribute__((naked)) static long pe_createfile(void) {
    __asm__("mov g_fn_create(%rip), %rax\n\t"
            "mov %rcx, %rdi\n\t"
            "mov %rdx, %rsi\n\t"
            "sub $8, %rsp\n\t"
            "call *%rax\n\t"
            "add $8, %rsp\n\t"
            "ret");
}
__attribute__((naked)) static int pe_writefile(void) {
    __asm__("mov g_fn_write(%rip), %rax\n\t"
            "mov %rcx, %rdi\n\t"
            "mov %rdx, %rsi\n\t"
            "mov %r8d, %edx\n\t"
            "mov %r9, %rcx\n\t"
            "sub $8, %rsp\n\t"
            "call *%rax\n\t"
            "add $8, %rsp\n\t"
            "ret");
}
__attribute__((naked)) static int pe_readfile(void) {
    __asm__("mov g_fn_read(%rip), %rax\n\t"
            "mov %rcx, %rdi\n\t"
            "mov %rdx, %rsi\n\t"
            "mov %r8, %rdx\n\t"
            "mov %r9, %rcx\n\t"
            "sub $8, %rsp\n\t"
            "call *%rax\n\t"
            "add $8, %rsp\n\t"
            "ret");
}
__attribute__((naked)) static int pe_closehandle(void) {
    __asm__("mov g_fn_close(%rip), %rax\n\t"
            "mov %rcx, %rdi\n\t"
            "sub $8, %rsp\n\t"
            "call *%rax\n\t"
            "add $8, %rsp\n\t"
            "ret");
}
__attribute__((naked)) static long pe_findfirst(void) {
    __asm__("mov g_fn_find1(%rip), %rax\n\t"
            "mov %rcx, %rdi\n\t"
            "mov %rdx, %rsi\n\t"
            "sub $8, %rsp\n\t"
            "call *%rax\n\t"
            "add $8, %rsp\n\t"
            "ret");
}
__attribute__((naked)) static int pe_findnext(void) {
    __asm__("mov g_fn_findn(%rip), %rax\n\t"
            "mov %rcx, %rdi\n\t"
            "mov %rdx, %rsi\n\t"
            "sub $8, %rsp\n\t"
            "call *%rax\n\t"
            "add $8, %rsp\n\t"
            "ret");
}
__attribute__((naked)) static int pe_findclose(void) {
    __asm__("mov g_fn_findc(%rip), %rax\n\t"
            "mov %rcx, %rdi\n\t"
            "sub $8, %rsp\n\t"
            "call *%rax\n\t"
            "add $8, %rsp\n\t"
            "ret");
}

/* ---------- 第二拨 KERNEL32 桩（b158） ----------
 * 真程序一开局问的就这几样：标准输出句柄、时钟、睡眠、一页虚拟内存、命令行、
 * 自己的模块基址、最后错误码。每样都是一句话能办完，但没有就寸步难行。
 * 全走 QK32_CALL（回 C 里办），一个内核 syscall 号都没新增。 */
static int sl(const char *s);
/* 当前装着的镜像基址：GetModuleHandleA 要它，bail() 也要它，所以提前到桩前面。 */
static unsigned long long g_img;

/* 当前镜像的异常表（.pdata）。只有一个模块，不用遍历链表。 */
static unsigned g_exc_rva;
static unsigned g_exc_cnt;
static unsigned g_exc_eh;
static int qk32_writefile(long h, const unsigned char *buf, unsigned int n, unsigned int *written);

static int g_lasterr;
static void *g_heap;
static unsigned long g_heap_used, g_heap_cap;

static void qk32_sleep(long ms) { sys_sleep((int)ms); }
static unsigned long qk32_tick(void) { return sys_uptime(); }
static long qk32_stdhandle(long n) {
    /* nStdHandle 是 DWORD：STD_OUTPUT_HANDLE 叫 0xFFFFFFF5，传进来高位是零，
     * 看着像个正整数。先截成 32 位有符号再比，别被 4294967285 骗了。 */
    int s = (int)n;
    if (s == -10 || s == -12) return 1;   /* STD_OUTPUT / STD_ERROR -> 串口 */
    if (s == -11) return 2;               /* STD_INPUT 就先当个号，本版没键盘 */
    return 0;
}
static int qk32_writeconsole(long h, const unsigned char *buf, unsigned n, unsigned *w) {
    return qk32_writefile(h, buf, n, w);
}
static void *qk32_valloc(unsigned long long at, unsigned long long size,
                         unsigned long long type, unsigned long long prot) {
    (void)at; (void)type; (void)prot;
    if (size == 0 || size > (64ull << 20)) return 0;
    return sys_mmap((unsigned long)((size + 4095) & ~4095ull), 3);
}
static long qk32_vfree(unsigned long long at, unsigned long long size, unsigned long long type) {
    (void)type;
    if (!at) return 0;
    return sys_munmap((void *)at, (unsigned long)((size ? (size + 4095) & ~4095ull : 4096)));
}
static char *qk32_cmdline(void) { return g_cmdline; }
static unsigned long long qk32_modhandle(const char *name) { (void)name; return g_img; }
static int qk32_getlasterr(void) { return g_lasterr; }
static int qk32_setlasterr(long e) { g_lasterr = (int)e; return 0; }
static int qk32_lstrlen(const char *s) { return sl(s); }
static int qk32_exitthread(long code) { sys_exit((int)code); return 0; }

/* RtlLookupFunctionEntry：pc 落在哪一条 RUNTIME_FUNCTION 里，就把那条的地址交出去。
 * 顺便把 ImageBase 写回调用方给的槽——真 Windows 就是这么给 unwind 用的。 */
static void *qk32_lookup_entry(unsigned long long pc, unsigned long long *ib, void *hist) {
    (void)hist;
    if (ib) *ib = g_img;
    if (!g_img || !g_exc_rva || !g_exc_cnt) return 0;
    unsigned long long rv = pc - g_img;
    for (unsigned i = 0; i < g_exc_cnt; i++) {
        unsigned *rf = (unsigned *)(g_img + g_exc_rva + i * 12);
        if (rv >= rf[0] && rv < rf[1]) return rf;
    }
    return 0;
}
static volatile unsigned long long g_fn_lfe __attribute__((used)) = (unsigned long long)&qk32_lookup_entry;

/* 展开一帧：按一张 UNWIND_INFO 把序言反着撤掉。
 *
 * 展开码在 UNWIND_INFO 里按 CodeOffset 降序摆，正好是序言的逆序——从数组头
 * 往前走就是在撤最后做的动作。每条码带 CodeOffset：ControlPc 相对函数起点的
 * 偏移小于它，说明那条序言指令还没执行，跳过。
 *
 * 认这些：PUSH_NONVOL / ALLOC_SMALL / ALLOC_LARGE / SET_FPREG / SAVE_NONVOL(_FAR) /
 * SAVE_XMM128(_FAR) / PUSH_MACHFRAME。末尾若挂 UNW_FLAG_CHAININFO，就顺着链上那段
 * RUNTIME_FUNCTION 接着撤——同一帧、两层码叠着用，递归到底。
 *
 * spio 进出自如（递归各层一路带着走）；establisher frame 只由最外层那次填。
 * CONTEXT 的寄存器是连着的：Rax 0x78，之后每 8 字节一个，Rip 在 0xf8，Xmm0 在 0x1a0。 */
static int vunwind_one(unsigned long long base, unsigned long long pc, unsigned *rf,
                       unsigned long long *ctx, unsigned long long *spio,
                       unsigned long long *eframe, int depth)
{
    unsigned begin = rf[0];
    unsigned char *u = (unsigned char *)(base + rf[2]);
    unsigned ncode = u[2];                 /* CountOfCodes：USHORT 的槽数，不是码条数 */
    unsigned frame_reg = u[3] & 0xf;
    unsigned frame_off = u[3] >> 4;
    unsigned off = (unsigned)(pc - base - begin);
    unsigned long long sp = *spio;
    int mach = 0;

    unsigned i = 0;
    while (i < ncode) {
        unsigned c = *(unsigned short *)(u + 4 + i * 2);
        unsigned code_off = c & 0xff;
        unsigned op = (c >> 8) & 0xf;
        unsigned info = (c >> 12) & 0xf;
        unsigned slots = 1;
        if (op == 1) slots = info ? 3 : 2;
        else if (op == 4 || op == 8) slots = 2;
        else if (op == 5 || op == 9) slots = 3;
        if (off >= code_off) {
            if (op == 0) {                        /* push 了某个非易失寄存器 */
                ctx[(0x78 + info * 8) / 8] = *(unsigned long long *)sp;
                sp += 8;
            } else if (op == 2) {                 /* sub rsp, 小量：信息*8+8 */
                sp += (unsigned long long)(info * 8 + 8);
            } else if (op == 1) {                 /* sub rsp, 大量 */
                unsigned long long sz;
                if (info == 0)
                    sz = (unsigned long long)(*(unsigned short *)(u + 4 + (i + 1) * 2)) * 8;
                else
                    sz = *(unsigned *)(u + 4 + (i + 1) * 2);
                sp += sz;
            } else if (op == 3) {                 /* mov rsp, 帧寄存器 - 偏移 */
                sp = ctx[(0x78 + frame_reg * 8) / 8] - (unsigned long long)frame_off * 16;
            } else if (op == 4 || op == 5) {      /* 保存的非易失寄存器（近/远偏移） */
                unsigned long long so;
                if (op == 4)
                    so = (unsigned long long)(*(unsigned short *)(u + 4 + (i + 1) * 2)) * 8;
                else
                    so = (unsigned long long)(*(unsigned short *)(u + 4 + (i + 1) * 2))
                       | ((unsigned long long)(*(unsigned short *)(u + 4 + (i + 2) * 2)) << 16);
                ctx[(0x78 + info * 8) / 8] = *(unsigned long long *)(sp + so);
            } else if (op == 8 || op == 9) {      /* 保存的 xmm（近/远偏移，偏移以 16 字节计） */
                unsigned long long so;
                if (op == 8)
                    so = (unsigned long long)(*(unsigned short *)(u + 4 + (i + 1) * 2)) * 16;
                else
                    so = ((unsigned long long)(*(unsigned short *)(u + 4 + (i + 1) * 2))
                        | ((unsigned long long)(*(unsigned short *)(u + 4 + (i + 2) * 2)) << 16)) * 16;
                unsigned char *dst = (unsigned char *)ctx + 0x1a0 + info * 16;
                unsigned char *src = (unsigned char *)(sp + so);
                for (int k = 0; k < 16; k++) dst[k] = src[k];
            } else if (op == 10) {                /* 机器帧：Rip/Cs/EFlags/Rsp/Ss 都在栈上 */
                if (info) sp += 8;                /* 前面多一个错误码 */
                ctx[0xf8 / 8] = *(unsigned long long *)sp;          /* Rip */
                ctx[0x98 / 8] = *(unsigned long long *)(sp + 24);   /* Rsp */
                *(unsigned *)((unsigned char *)ctx + 0x44) = *(unsigned *)(sp + 16);  /* EFlags */
                *(unsigned short *)((unsigned char *)ctx + 0x38) = *(unsigned short *)(sp + 8);
                *(unsigned short *)((unsigned char *)ctx + 0x42) = *(unsigned short *)(sp + 32);
                sp += 40;
                mach = 1;
            }
        }
        i += slots;
    }

    if (mach) {                                   /* 机器帧自带完整的 Rip/Rsp，别再取返回地址 */
        *spio = sp;
        if (depth == 0 && eframe) *eframe = sp;
        return 1;
    }

    if ((u[0] >> 3) & 4) {                        /* UNW_FLAG_CHAININFO：后面还挂着一段 */
        unsigned char *p = u + 4 + ncode * 2;   /* ncode 是槽数，链头紧跟着它 */
        p = (unsigned char *)(((unsigned long long)p + 3) & ~3ull);
        *spio = sp;
        return vunwind_one(base, pc, (unsigned *)p, ctx, spio, eframe, depth + 1);
    }

    unsigned long long ret = *(unsigned long long *)sp;
    ctx[0xf8 / 8] = ret;
    ctx[0x98 / 8] = sp + 8;
    *spio = sp + 8;
    if (depth == 0 && eframe) *eframe = sp + 8;
    return 1;
}

/* RtlVirtualUnwind：外面看到的那个。查表交进来的 RUNTIME_FUNCTION 出一帧。 */
__attribute__((ms_abi)) static int qk32_vunwind(long htype, unsigned long long base, unsigned long long pc,
                                               void *fnentry, unsigned long long *ctx,
                                               void **hdata, unsigned long long *eframe, void *cptrs) {
    (void)htype;
    (void)cptrs;
    if (hdata) *hdata = 0;
    if (eframe) *eframe = 0;
    if (!fnentry || !ctx) return 0;
    unsigned long long sp = ctx[0x98 / 8];
    /* Rsp 由 vunwind_one 自己写（机器帧那条路写的是帧里的值，不是 sp+8），
     * 这里不能再覆盖回去。 */
    return vunwind_one(base, pc, (unsigned *)fnentry, ctx, &sp, eframe, 0);
}

/* 撤完帧之后把 CONTEXT 装回寄存器、跳到 TargetIp——真 Windows 的 RtlUnwind 也是
 * 不返回的，它借着撤干净的栈直接跳进 cleanup。所以这里只能自己写跳板：
 * r11 当源指针，通用寄存器逐个装，再换 rsp，最后 jmp Rip。
 * xmm0-5 在 Win64 里是易失的、不用管；xmm6-15 非易失，得装回去。 */
__asm__(
".section .qkrsm,\"ax\",@progbits\n"
".globl qk32_resume\n"
"qk32_resume:\n"
"  mov %rdi, %r11\n"
"  mov 0x78(%r11), %rax\n"
"  mov 0x80(%r11), %rcx\n"
"  mov 0x88(%r11), %rdx\n"
"  mov 0x90(%r11), %rbx\n"
"  mov 0xa0(%r11), %rbp\n"
"  mov 0xa8(%r11), %rsi\n"
"  mov 0xb0(%r11), %rdi\n"
"  mov 0xb8(%r11), %r8\n"
"  mov 0xc0(%r11), %r9\n"
"  mov 0xc8(%r11), %r10\n"
"  mov 0xd8(%r11), %r12\n"
"  mov 0xe0(%r11), %r13\n"
"  mov 0xe8(%r11), %r14\n"
"  mov 0xf0(%r11), %r15\n"
"  movdqu 0x200(%r11), %xmm6\n"
"  movdqu 0x210(%r11), %xmm7\n"
"  movdqu 0x220(%r11), %xmm8\n"
"  movdqu 0x230(%r11), %xmm9\n"
"  movdqu 0x240(%r11), %xmm10\n"
"  movdqu 0x250(%r11), %xmm11\n"
"  movdqu 0x260(%r11), %xmm12\n"
"  movdqu 0x270(%r11), %xmm13\n"
"  movdqu 0x280(%r11), %xmm14\n"
"  movdqu 0x290(%r11), %xmm15\n"
"  mov 0x98(%r11), %rsp\n"
"  jmp *0xf8(%r11)\n"
".text\n"
);
extern void qk32_resume(unsigned long long *ctx) __attribute__((noreturn));

/* QK 版 RtlUnwind：真 Windows 从 TEB 里拿当前上下文，我们没有线程库，改成把
 * CONTEXT 显式交进来。从 ctx 的 Rip 一路往里撤，撤到 sp 碰到 target_frame 为止，
 * 然后 Rip 换成 target_ip，装回去跳过去。
 * 撤了几轮写进 ContextFlags 那个格子（0x30），方便样本核对。 */
__attribute__((ms_abi, noreturn)) static void qk32_unwind_ctx(unsigned long long *ctx,
                                                              unsigned long long target_frame,
                                                              unsigned long long target_ip)
{
    unsigned steps = 0;
    while (steps < 64) {
        unsigned long long sp = ctx[0x98 / 8];
        if (sp >= target_frame) break;
        unsigned long long pc = ctx[0xf8 / 8];
        unsigned *rf = (unsigned *)qk32_lookup_entry(pc, 0, 0);
        if (!rf) break;
        unsigned long long ef = 0;
        if (!vunwind_one(g_img, pc, rf, ctx, &sp, &ef, 0)) break;
        ctx[0x98 / 8] = sp;
        steps++;
    }
    ctx[0x30 / 8] = steps;
    ctx[0xf8 / 8] = target_ip;
    ctx[0x98 / 8] = target_frame;
    qk32_resume(ctx);
}


/* 进程堆：一次要 128 KiB 自己 bump，HeapFree 只当"收到了"。真程序的小分配九成
 * 落在这里，够用；要精确回收就等后面做真堆。 */
static long qk32_processheap(void) { return 1; }
static void *qk32_heapalloc(long heap, long flags, unsigned long long size) {
    (void)heap; (void)flags;
    if (!g_heap) {
        g_heap_cap = 131072;
        g_heap = sys_mmap(g_heap_cap, 3);
        if (!g_heap) return 0;
    }
    unsigned long long need = (size + 15) & ~15ull;
    if (g_heap_used + need > g_heap_cap) return 0;
    void *r = (char *)g_heap + g_heap_used;
    g_heap_used += (unsigned long)need;
    return r;
}
static int qk32_heapfree(long heap, long flags, void *ptr) { (void)heap; (void)flags; (void)ptr; return 1; }

static volatile unsigned long long g_fn_sleep __attribute__((used)) = (unsigned long long)&qk32_sleep;
static volatile unsigned long long g_fn_tick __attribute__((used)) = (unsigned long long)&qk32_tick;
static volatile unsigned long long g_fn_std __attribute__((used)) = (unsigned long long)&qk32_stdhandle;
static volatile unsigned long long g_fn_wc __attribute__((used)) = (unsigned long long)&qk32_writeconsole;
static volatile unsigned long long g_fn_valloc __attribute__((used)) = (unsigned long long)&qk32_valloc;
static volatile unsigned long long g_fn_vfree __attribute__((used)) = (unsigned long long)&qk32_vfree;
static volatile unsigned long long g_fn_cmdline __attribute__((used)) = (unsigned long long)&qk32_cmdline;
static volatile unsigned long long g_fn_modh __attribute__((used)) = (unsigned long long)&qk32_modhandle;
static volatile unsigned long long g_fn_gle __attribute__((used)) = (unsigned long long)&qk32_getlasterr;
static volatile unsigned long long g_fn_sle __attribute__((used)) = (unsigned long long)&qk32_setlasterr;
static volatile unsigned long long g_fn_lstrlen __attribute__((used)) = (unsigned long long)&qk32_lstrlen;
static volatile unsigned long long g_fn_exitt __attribute__((used)) = (unsigned long long)&qk32_exitthread;
static volatile unsigned long long g_fn_pheap __attribute__((used)) = (unsigned long long)&qk32_processheap;
static volatile unsigned long long g_fn_halloc __attribute__((used)) = (unsigned long long)&qk32_heapalloc;
static volatile unsigned long long g_fn_hfree __attribute__((used)) = (unsigned long long)&qk32_heapfree;

__attribute__((naked)) static void pe_lookup(void) {
    __asm__("mov g_fn_lfe(%rip), %rax\n\tmov %rcx, %rdi\n\tmov %rdx, %rsi\n\tmov %r8, %rdx\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_sleep(void) {
    __asm__("mov g_fn_sleep(%rip), %rax\n\tmov %rcx, %rdi\n\tsub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_tick(void) {
    __asm__("mov g_fn_tick(%rip), %rax\n\tsub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_stdhandle(void) {
    __asm__("mov g_fn_std(%rip), %rax\n\tmov %rcx, %rdi\n\tsub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_writeconsole(void) {
    __asm__("mov g_fn_wc(%rip), %rax\n\tmov %rcx, %rdi\n\tmov %rdx, %rsi\n\tmov %r8d, %edx\n\tmov %r9, %rcx\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_valloc(void) {
    __asm__("mov g_fn_valloc(%rip), %rax\n\tmov %rcx, %rdi\n\tmov %rdx, %rsi\n\tmov %r8, %rdx\n\tmov %r9, %rcx\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_vfree(void) {
    __asm__("mov g_fn_vfree(%rip), %rax\n\tmov %rcx, %rdi\n\tmov %rdx, %rsi\n\tmov %r8, %rdx\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_cmdline(void) {
    __asm__("mov g_fn_cmdline(%rip), %rax\n\tsub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_modhandle(void) {
    __asm__("mov g_fn_modh(%rip), %rax\n\tmov %rcx, %rdi\n\tsub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_getlasterr(void) {
    __asm__("mov g_fn_gle(%rip), %rax\n\tsub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_setlasterr(void) {
    __asm__("mov g_fn_sle(%rip), %rax\n\tmov %rcx, %rdi\n\tsub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_lstrlen(void) {
    __asm__("mov g_fn_lstrlen(%rip), %rax\n\tmov %rcx, %rdi\n\tsub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_exitthread(void) {
    __asm__("mov g_fn_exitt(%rip), %rax\n\tmov %rcx, %rdi\n\tsub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_processheap(void) {
    __asm__("mov g_fn_pheap(%rip), %rax\n\tsub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_heapalloc(void) {
    __asm__("mov g_fn_halloc(%rip), %rax\n\tmov %rcx, %rdi\n\tmov %rdx, %rsi\n\tmov %r8, %rdx\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_heapfree(void) {
    __asm__("mov g_fn_hfree(%rip), %rax\n\tmov %rcx, %rdi\n\tmov %rdx, %rsi\n\tmov %r8, %rdx\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}

/* ---------- 第三拨桩：TLS 槽与 CRT 开局件（b159） ----------
 * 真 msvcrt 的 mainCRTStartup 一进来就摸这些东西：TLS 槽、临界区、
 * SYSTEM_INFO、启动信息、版本号、进程线程号、代码页。它们大多是"占位即可"，
 * 但少一个就整份装载被拒——宁可给个诚实的空实现，也不让程序在门口倒下。
 * 一个内核 syscall 号都没新增。 */
#define QK_TLV 8

static unsigned long long g_tlv[QK_TLV];
static unsigned char g_tlv_used[QK_TLV];

static long qk32_tlsalloc(void) {
    for (int i = 0; i < QK_TLV; i++) {
        if (!g_tlv_used[i]) {
            g_tlv_used[i] = 1;
            g_tlv[i] = 0;
            return i;
        }
    }
    return -1;   /* TLS_OUT_OF_INDEXES 那个 -1 */
}
static int qk32_tlsfree(long i) {
    if (i < 0 || i >= QK_TLV || !g_tlv_used[i]) return 0;
    g_tlv_used[i] = 0;
    g_tlv[i] = 0;
    return 1;
}
static unsigned long long qk32_tlsget(long i) {
    if (i < 0 || i >= QK_TLV || !g_tlv_used[i]) return 0;
    return g_tlv[i];
}
static int qk32_tlsset(long i, unsigned long long v) {
    if (i < 0 || i >= QK_TLV || !g_tlv_used[i]) return 0;
    g_tlv[i] = v;
    return 1;
}

/* 临界区：本版单核抢占式，先当"占位 + 清零"用。真要做就等多核调度。
 * 结构头 40 字节，InitializeCriticalSection 至少要把它写干净。 */
static int qk32_initcs(void *p) {
    if (p) for (int i = 0; i < 40; i++) ((unsigned char *)p)[i] = 0;
    return 0;
}
static int qk32_entercs(void *p) { (void)p; return 0; }
static int qk32_leavecs(void *p) { (void)p; return 0; }
static int qk32_delcs(void *p) { (void)p; return 0; }

/* SYSTEM_INFO：按 Win64 的布局填 48 字节，页 4 KiB、单处理器、粒度 64 KiB。 */
static int qk32_sysinfo(void *p) {
    if (!p) return 0;
    unsigned char *b = (unsigned char *)p;
    for (int i = 0; i < 48; i++) b[i] = 0;
    *(unsigned short *)(b + 0) = 9;                               /* AMD64 */
    *(unsigned *)(b + 4) = 4096;                                  /* dwPageSize */
    *(unsigned long long *)(b + 8) = 0x10000ull;                  /* lpMinimum */
    *(unsigned long long *)(b + 16) = 0x7fffffffffffull;          /* lpMaximum */
    *(unsigned long long *)(b + 24) = 1;                          /* dwActiveProcessorMask */
    *(unsigned *)(b + 32) = 1;                                    /* dwNumberOfProcessors */
    *(unsigned *)(b + 36) = 8664;                                 /* dwProcessorType */
    *(unsigned *)(b + 40) = 0x10000;                              /* dwAllocationGranularity */
    *(unsigned short *)(b + 44) = 6;                              /* wProcessorLevel */
    *(unsigned short *)(b + 46) = 1;
    return 0;
}
/* STARTUPINFOA 68 字节，先全零 + cb 字段填 68。 */
static int qk32_startupinfo(void *p) {
    if (!p) return 0;
    unsigned char *b = (unsigned char *)p;
    for (int i = 0; i < 68; i++) b[i] = 0;
    *(unsigned *)(b + 0) = 68;
    return 0;
}
static long qk32_version(void) { return 0x00000A00; }  /* 10.0，高 16 位 build 先当 0 */
static long qk32_curproc(void) { return -1; }          /* 伪句柄 */
static long qk32_curthread(void) { return -2; }
static long qk32_curpid(void) { return 1; }
static long qk32_acp(void) { return 936; }             /* GBK，跟盘上文件名一路 */
static long qk32_ipfp(long f) { (void)f; return 0; }   /* 什么特性都说没有 */
static long qk32_getenv(const char *n, char *b, long c) { (void)n; (void)b; (void)c; return 0; }  /* 没有环境块 */

static volatile unsigned long long g_fn_tlv_alloc __attribute__((used)) = (unsigned long long)&qk32_tlsalloc;
static volatile unsigned long long g_fn_tlv_free __attribute__((used)) = (unsigned long long)&qk32_tlsfree;
static volatile unsigned long long g_fn_tlv_get __attribute__((used)) = (unsigned long long)&qk32_tlsget;
static volatile unsigned long long g_fn_tlv_set __attribute__((used)) = (unsigned long long)&qk32_tlsset;
static volatile unsigned long long g_fn_cs_init __attribute__((used)) = (unsigned long long)&qk32_initcs;
static volatile unsigned long long g_fn_cs_enter __attribute__((used)) = (unsigned long long)&qk32_entercs;
static volatile unsigned long long g_fn_cs_leave __attribute__((used)) = (unsigned long long)&qk32_leavecs;
static volatile unsigned long long g_fn_cs_del __attribute__((used)) = (unsigned long long)&qk32_delcs;
static volatile unsigned long long g_fn_sysinfo __attribute__((used)) = (unsigned long long)&qk32_sysinfo;
static volatile unsigned long long g_fn_startup __attribute__((used)) = (unsigned long long)&qk32_startupinfo;
static volatile unsigned long long g_fn_version __attribute__((used)) = (unsigned long long)&qk32_version;
static volatile unsigned long long g_fn_curproc __attribute__((used)) = (unsigned long long)&qk32_curproc;
static volatile unsigned long long g_fn_curthread __attribute__((used)) = (unsigned long long)&qk32_curthread;
static volatile unsigned long long g_fn_curpid __attribute__((used)) = (unsigned long long)&qk32_curpid;
static volatile unsigned long long g_fn_acp __attribute__((used)) = (unsigned long long)&qk32_acp;
static volatile unsigned long long g_fn_ipfp __attribute__((used)) = (unsigned long long)&qk32_ipfp;
static volatile unsigned long long g_fn_getenv __attribute__((used)) = (unsigned long long)&qk32_getenv;

__attribute__((naked)) static void pe_tlv_alloc(void) {
    __asm__("mov g_fn_tlv_alloc(%rip), %rax\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_tlv_free(void) {
    __asm__("mov g_fn_tlv_free(%rip), %rax\n\tmov %rcx, %rdi\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_tlv_get(void) {
    __asm__("mov g_fn_tlv_get(%rip), %rax\n\tmov %rcx, %rdi\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_tlv_set(void) {
    __asm__("mov g_fn_tlv_set(%rip), %rax\n\tmov %rcx, %rdi\n\tmov %rdx, %rsi\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_cs_init(void) {
    __asm__("mov g_fn_cs_init(%rip), %rax\n\tmov %rcx, %rdi\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_cs_enter(void) {
    __asm__("mov g_fn_cs_enter(%rip), %rax\n\tmov %rcx, %rdi\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_cs_leave(void) {
    __asm__("mov g_fn_cs_leave(%rip), %rax\n\tmov %rcx, %rdi\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_cs_del(void) {
    __asm__("mov g_fn_cs_del(%rip), %rax\n\tmov %rcx, %rdi\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_sysinfo(void) {
    __asm__("mov g_fn_sysinfo(%rip), %rax\n\tmov %rcx, %rdi\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_startup(void) {
    __asm__("mov g_fn_startup(%rip), %rax\n\tmov %rcx, %rdi\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_version(void) {
    __asm__("mov g_fn_version(%rip), %rax\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_curproc(void) {
    __asm__("mov g_fn_curproc(%rip), %rax\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_curthread(void) {
    __asm__("mov g_fn_curthread(%rip), %rax\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_curpid(void) {
    __asm__("mov g_fn_curpid(%rip), %rax\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_acp(void) {
    __asm__("mov g_fn_acp(%rip), %rax\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_ipfp(void) {
    __asm__("mov g_fn_ipfp(%rip), %rax\n\tmov %rcx, %rdi\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}
__attribute__((naked)) static void pe_getenv(void) {
    __asm__("mov g_fn_getenv(%rip), %rax\n\tmov %rcx, %rdi\n\tmov %rdx, %rsi\n\tmov %r8, %rdx\n\t"
            "sub $8, %rsp\n\tcall *%rax\n\tadd $8, %rsp\n\tret");
}

/* ---------- QK32 名字层 ----------
 * PE 导入表里的名字是 Win32 的，桩的形参布局也是 Win32 的；内核只认自己那套
 * syscall 名。这张表就是两者的接缝：一行一个 Win32 名 -> (QK 名, 桩, 号槽)。
 * 加一个新函数＝加一行，不用碰装载逻辑。
 *
 * 两种桩：QK32_SYSCALL 是一条 syscall 能办完的，号由内核冻结表解析；
 * QK32_CALL 要回 C 里办事的（比如读文件要问 fsd），没有号，桩直接调函数。 */
enum { QK32_SYSCALL = 1, QK32_CALL = 2 };

struct qk32_sym {
    const char *win;
    const char *qk;
    unsigned long long stub;
    volatile int *slot;
    int kind;
};

static const struct qk32_sym g_qk32[] = {
    {"WriteFile", "fsd:write", (unsigned long long)&pe_writefile, 0, QK32_CALL},
    {"ExitProcess", "exit", (unsigned long long)&pe_exitprocess, &g_exit_nr, QK32_SYSCALL},
    {"CreateFileA", "fsd:open", (unsigned long long)&pe_createfile, 0, QK32_CALL},
    {"ReadFile", "fsd:read", (unsigned long long)&pe_readfile, 0, QK32_CALL},
    {"CloseHandle", "fsd:close", (unsigned long long)&pe_closehandle, 0, QK32_CALL},
    {"FindFirstFileA", "fsd:list", (unsigned long long)&pe_findfirst, 0, QK32_CALL},
    {"FindNextFileA", "fsd:next", (unsigned long long)&pe_findnext, 0, QK32_CALL},
    {"FindClose", "fsd:end", (unsigned long long)&pe_findclose, 0, QK32_CALL},
    {"Sleep", "mono:sleep", (unsigned long long)&pe_sleep, 0, QK32_CALL},
    {"GetTickCount", "mono:tick", (unsigned long long)&pe_tick, 0, QK32_CALL},
    {"GetStdHandle", "mono:std", (unsigned long long)&pe_stdhandle, 0, QK32_CALL},
    {"WriteConsoleA", "fsd:write", (unsigned long long)&pe_writeconsole, 0, QK32_CALL},
    {"VirtualAlloc", "mono:valloc", (unsigned long long)&pe_valloc, 0, QK32_CALL},
    {"VirtualFree", "mono:vfree", (unsigned long long)&pe_vfree, 0, QK32_CALL},
    {"GetCommandLineA", "mono:cmdline", (unsigned long long)&pe_cmdline, 0, QK32_CALL},
    {"GetModuleHandleA", "mono:base", (unsigned long long)&pe_modhandle, 0, QK32_CALL},
    {"GetLastError", "mono:lasterr", (unsigned long long)&pe_getlasterr, 0, QK32_CALL},
    {"SetLastError", "mono:lasterr", (unsigned long long)&pe_setlasterr, 0, QK32_CALL},
    {"lstrlenA", "mono:strlen", (unsigned long long)&pe_lstrlen, 0, QK32_CALL},
    {"ExitThread", "mono:exitt", (unsigned long long)&pe_exitthread, 0, QK32_CALL},
    {"GetProcessHeap", "mono:heap", (unsigned long long)&pe_processheap, 0, QK32_CALL},
    {"HeapAlloc", "mono:heap", (unsigned long long)&pe_heapalloc, 0, QK32_CALL},
    {"HeapFree", "mono:heap", (unsigned long long)&pe_heapfree, 0, QK32_CALL},
    {"TlsAlloc", "mono:tls", (unsigned long long)&pe_tlv_alloc, 0, QK32_CALL},
    {"TlsFree", "mono:tls", (unsigned long long)&pe_tlv_free, 0, QK32_CALL},
    {"TlsGetValue", "mono:tls", (unsigned long long)&pe_tlv_get, 0, QK32_CALL},
    {"TlsSetValue", "mono:tls", (unsigned long long)&pe_tlv_set, 0, QK32_CALL},
    {"InitializeCriticalSection", "mono:cs", (unsigned long long)&pe_cs_init, 0, QK32_CALL},
    {"EnterCriticalSection", "mono:cs", (unsigned long long)&pe_cs_enter, 0, QK32_CALL},
    {"LeaveCriticalSection", "mono:cs", (unsigned long long)&pe_cs_leave, 0, QK32_CALL},
    {"DeleteCriticalSection", "mono:cs", (unsigned long long)&pe_cs_del, 0, QK32_CALL},
    {"GetSystemInfo", "mono:info", (unsigned long long)&pe_sysinfo, 0, QK32_CALL},
    {"GetStartupInfoA", "mono:info", (unsigned long long)&pe_startup, 0, QK32_CALL},
    {"GetVersion", "mono:info", (unsigned long long)&pe_version, 0, QK32_CALL},
    {"GetCurrentProcess", "mono:info", (unsigned long long)&pe_curproc, 0, QK32_CALL},
    {"GetCurrentThread", "mono:info", (unsigned long long)&pe_curthread, 0, QK32_CALL},
    {"GetCurrentProcessId", "mono:info", (unsigned long long)&pe_curpid, 0, QK32_CALL},
    {"GetACP", "mono:info", (unsigned long long)&pe_acp, 0, QK32_CALL},
    {"IsProcessorFeaturePresent", "mono:info", (unsigned long long)&pe_ipfp, 0, QK32_CALL},
    {"GetEnvironmentVariableA", "mono:env", (unsigned long long)&pe_getenv, 0, QK32_CALL},
    {"RtlLookupFunctionEntry", "mono:unwind", (unsigned long long)&pe_lookup, 0, QK32_CALL},
    {"RtlVirtualUnwind", "mono:unwind", (unsigned long long)&qk32_vunwind, 0, QK32_CALL},
    {"RtlUnwindCtx", "mono:unwind", (unsigned long long)&qk32_unwind_ctx, 0, QK32_CALL},
};

#define NQK32 ((int)(sizeof(g_qk32) / sizeof(g_qk32[0])))

static int sl(const char *s) {
    int n = 0;
    while (s && s[n]) n++;
    return n;
}

/* 不分大小写的等串 */
static int eqi(const char *a, const char *b) {
    while (*a && *b) {
        char x = *a, y = *b;
        if (x >= 'a' && x <= 'z') x = (char)(x - 32);
        if (y >= 'a' && y <= 'z') y = (char)(y - 32);
        if (x != y) return 0;
        a++; b++;
    }
    return *a == *b;
}

/* 装载失败的路径也要把镜像还掉：b155 第四轮撞上的就是第三轮"整份拒"没还，
 * 下一次 map_at 首选基址直接回 -17。 */
static unsigned long g_img_len;
static unsigned char *g_tls_blk;
static unsigned long g_tls_pages;

static int bail(int code) {
    if (g_img) {
        sys_munmap((void *)g_img, g_img_len);
        g_img = 0;
    }
    if (g_tls_blk) {
        sys_munmap(g_tls_blk, g_tls_pages);
        g_tls_blk = 0;
    }
    return code;
}

static int load_image(const unsigned char *f, int len, int force_shift) {
    g_img = 0;
    g_img_len = 0;
    g_tls_blk = 0;
    g_tls_pages = 0;
    g_exc_rva = 0;
    g_exc_cnt = 0;
    g_exc_eh = 0;
    p("[mono] 样本 "); pdec(len); p(" 字节\n");

    /* ---------- 一、头 ---------- */
    if (len < 0x40 || f[0] != 'M' || f[1] != 'Z') {
        p("[mono] 不是 MZ\n");
        return bail(1);
    }
    unsigned lfanew = rd32(f + 0x3C);
    if (lfanew + 24 > (unsigned)len) {
        p("[mono] e_lfanew 越界\n");
        return bail(2);
    }
    if (f[lfanew] != 'P' || f[lfanew + 1] != 'E' || f[lfanew + 2] || f[lfanew + 3]) {
        p("[mono] 没有 PE 签名\n");
        return bail(3);
    }
    const unsigned char *coff = f + lfanew + 4;
    unsigned machine = rd16(coff);
    unsigned nsec = rd16(coff + 2);
    unsigned optsz = rd16(coff + 16);
    unsigned chars = rd16(coff + 18);
    p("[mono] machine "); phex(machine);
    p(" 段 "); pdec((long)nsec);
    p(" 可选头 "); pdec((long)optsz);
    p(" 特征 "); phex(chars); p("\n");

    const unsigned char *opt = coff + 20;
    if (optsz < 112 || lfanew + 24 + optsz > (unsigned)len) {
        p("[mono] 可选头太短\n");
        return bail(4);
    }
    unsigned magic = rd16(opt);
    if (magic != 0x20B) {
        p("[mono] 不是 PE32+（magic "); phex(magic); p("），这一版只认 64 位\n");
        return bail(5);
    }
    unsigned entry = rd32(opt + 16);
    unsigned long long image_base = rd64(opt + 24);
    unsigned salign = rd32(opt + 32);
    unsigned falign = rd32(opt + 36);
    unsigned size_image = rd32(opt + 56);
    unsigned size_hdr = rd32(opt + 60);
    unsigned subsystem = rd16(opt + 68);
    p("[mono] entry "); phex(entry);
    p(" image_base "); phex(image_base);
    p(" align "); pdec((long)salign); p("/"); pdec((long)falign);
    p(" size_image "); phex(size_image);
    p(" headers "); phex(size_hdr);
    p(" subsystem "); pdec((long)subsystem); p("\n");

    if (nsec == 0 || nsec > MAXSEC) {
        p("[mono] 段数不对\n");
        return bail(6);
    }
    if ((salign & 0xFFF) || (size_image & 0xFFF) || size_image == 0) {
        p("[mono] 对齐不是页粒度，这一版只认 4 KiB 对齐\n");
        return bail(6);
    }

    /* ---------- 二、段表 ---------- */
    const unsigned char *sec = opt + optsz;
    if ((unsigned)(sec - f) + nsec * 40 > (unsigned)len) {
        p("[mono] 段表越界\n");
        return bail(7);
    }
    unsigned sva[MAXSEC], svs[MAXSEC], srs[MAXSEC], srp[MAXSEC];
    int code_ok = 0;
    for (unsigned i = 0; i < nsec; i++) {
        const unsigned char *s = sec + i * 40;
        char name[9];
        for (int k = 0; k < 8; k++) name[k] = (char)(s[k] ? s[k] : 0);
        name[8] = 0;
        sva[i] = rd32(s + 12);
        svs[i] = rd32(s + 8);
        srs[i] = rd32(s + 16);
        srp[i] = rd32(s + 20);
        p("[mono] 段 "); p(name);
        p(" va "); phex(sva[i]);
        p(" vsize "); pdec((long)svs[i]);
        p(" raw "); pdec((long)srs[i]);
        p(" at "); phex(srp[i]);
        p(" 特征 "); phex(rd32(s + 36)); p("\n");
        if (srp[i] + srs[i] > (unsigned)len) {
            p("[mono] 段体越界\n");
            return bail(8);
        }
        if (entry >= sva[i] && entry < sva[i] + (svs[i] ? svs[i] : srs[i])) {
            code_ok = 1;
        }
    }
    if (!code_ok) {
        p("[mono] 入口不在任何段里\n");
        return bail(9);
    }

    /* ---------- 三、装进地址空间 ---------- */
    void *hog = 0;
    if (force_shift) {
        /* 故意先用 map_at 把首选基址占住，逼加载器退回匿名映射；拿到镜像后
         * 立刻把这块还掉，这样"旧首选地址"是未映射的——重定位要是没做，
         * 样本的 mov rsi 就指到空地，不会像两边都有数据时那样蒙混过关。 */
        long h = sys_map_at((void *)image_base, (unsigned long)size_image, 3);
        if (h != (long)image_base) {
            p("[mono] 占位失败，码 "); pdec(h); p("\n");
            return bail(11);
        }
        hog = (void *)image_base;
    }
    void *img = 0;
    long at = sys_map_at((void *)image_base, (unsigned long)size_image, 7);
    if (at == (long)image_base) {
        img = (void *)image_base;
        p("[mono] 按首选基址落位\n");
    } else {
        p("[mono] 首选基址落不上（map_at 回 "); pdec(at);
        p("），退回匿名映射，交给重定位\n");
        img = sys_mmap((unsigned long)size_image, 7);
    }
    if (!img) {
        p("[mono] 映射 "); pdec((long)size_image); p(" 字节失败\n");
        return bail(11);
    }
    unsigned long long actual = (unsigned long long)img;
    if (hog) {
        sys_munmap(hog, (unsigned long)size_image);
        p("[mono] 占位块已还掉，旧首选地址现在是空地\n");
    }
    long long delta = (long long)(actual - image_base);
    p("[mono] 装载到 "); phex(actual);
    p("（首选 "); phex(image_base);
    p("，偏 "); pdec((long)delta); p(" 字节）\n");

    unsigned long long copied = 0;
    for (unsigned i = 0; i < nsec; i++) {
        unsigned n = srs[i];
        if (n) {
            unsigned char *dst = (unsigned char *)(actual + sva[i]);
            const unsigned char *src = f + srp[i];
            for (unsigned k = 0; k < n; k++) {
                dst[k] = src[k];
            }
            copied += n;
        }
    }
    /* PE 头不属于任何段，可真加载器照样把它映射进去——程序要读自己的
     * e_lfanew、数据目录、段表全靠这一块。b160 的 real6 就是撞在这：
     * 它从内存里读 PE 头，读到的全是零，于是"没有 TLS 目录"。 */
    unsigned hdr = size_hdr;
    if (hdr > (unsigned)len) hdr = (unsigned)len;
    if (hdr > size_image) hdr = size_image;
    for (unsigned i = 0; i < hdr; i++) {
        ((unsigned char *)actual)[i] = f[i];
    }
    copied += hdr;

    g_img = actual;
    g_img_len = (unsigned long)size_image;
    p("[mono] 段体拷完 "); pdec((long)copied); p(" 字节（含 PE 头 ");
    pdec((long)hdr); p("），其余按零\n");

    /* ---------- 四、重定位 ---------- */
    unsigned rel_rva = rd32(opt + 112 + 5 * 8);
    unsigned rel_sz = rd32(opt + 112 + 5 * 8 + 4);
    unsigned long rel_cnt = 0;
    if (rel_rva && rel_sz) {
        int hit = 0;
        unsigned off = 0;
        for (unsigned i = 0; i < nsec; i++) {
            unsigned sz = svs[i] ? svs[i] : srs[i];
            if (rel_rva >= sva[i] && rel_rva < sva[i] + sz) {
                off = srp[i] + (rel_rva - sva[i]);
                hit = 1;
                break;
            }
        }
        if (!hit || off + rel_sz > (unsigned)len) {
            p("[mono] 重定位表找不到位置\n");
            return bail(12);
        }
        const unsigned char *rb = f + off;
        unsigned pos = 0;
        while (pos + 8 <= rel_sz) {
            unsigned page = rd32(rb + pos);
            unsigned blk = rd32(rb + pos + 4);
            if (blk < 8 || pos + blk > rel_sz) {
                break;
            }
            unsigned n = (blk - 8) / 2;
            for (unsigned k = 0; k < n; k++) {
                unsigned ent = rd16(rb + pos + 8 + k * 2);
                unsigned type = ent >> 12;
                unsigned rva = page + (ent & 0xFFF);
                if (type == 0) {
                    continue; /* ABSOLUTE，填充用 */
                }
                if (type != 10) {
                    p("[mono] 遇到不认识的基址重定位 type ");
                    pdec((long)type);
                    p("（这一版只认 DIR64）\n");
                    return bail(13);
                }
                if (delta) {
                    unsigned long long *slot = (unsigned long long *)(actual + rva);
                    *slot = (unsigned long long)((long long)*slot + delta);
                }
                rel_cnt++;
            }
            pos += blk;
        }
        p("[mono] 重定位 DIR64 "); pdec((long)rel_cnt);
        p(" 条"); p(delta ? "，已按偏差修地址" : "，偏差为零不用改"); p("\n");
    } else {
        p("[mono] 没有重定位表");
        p(delta ? "，偏差不为零——按首选地址假设跑，可能是坏的\n" : "，偏差为零，可以直接跑\n");
    }

    /* ---------- 五、导入表 ----------
     * 必须在重定位之后填：IAT 里要写的是桩函数的运行期地址，是绝对值，
     * 不参与 .reloc。真 Windows 加载器也是这个顺序。 */
    unsigned imp_rva = rd32(opt + 112 + 1 * 8);
    unsigned imp_sz = rd32(opt + 112 + 1 * 8 + 4);
    unsigned long imp_cnt = 0;
    if (imp_rva && imp_sz) {
        if (imp_rva + imp_sz > size_image) {
            p("[mono] 导入目录越界\n");
            return bail(14);
        }
        unsigned d = 0;
        for (;;) {
            if (d * 20 + 20 > imp_sz || d > 16) {
                p("[mono] 导入描述符没收尾\n");
                return bail(14);
            }
            const unsigned char *ds = (const unsigned char *)(actual + imp_rva + d * 20);
            unsigned oft = rd32(ds);
            unsigned nam = rd32(ds + 12);
            unsigned ft = rd32(ds + 16);
            if (!nam) break;
            char *dll = (char *)(actual + nam);
            p("[mono] 导入 "); p(dll);
            if (!eqi(dll, "KERNEL32.dll")) {
                p(" —— 这一版只认 KERNEL32.dll\n");
                return bail(14);
            }
            p("：");
            if (oft + 8 > size_image || ft + 8 > size_image) {
                p("\n[mono] 导入槽越界\n");
                return bail(14);
            }
            for (unsigned k = 0;; k++) {
                unsigned long long e = *(unsigned long long *)(actual + oft + k * 8);
                if (!e) break;
                if (e & 0x8000000000000000ull) {
                    p("\n[mono] 这是序号导入，没有名字，这一版不认\n");
                    return bail(15);
                }
                char *fn = (char *)(actual + (unsigned)(e & 0x7FFFFFFF) + 2);
                const struct qk32_sym *sym = 0;
                for (int t = 0; t < NQK32; t++) {
                    if (eqi(fn, g_qk32[t].win)) {
                        sym = &g_qk32[t];
                        break;
                    }
                }
                if (!sym) {
                    p("\n[mono] 符号不认识："); p(fn);
                    p("（QK32 目前只有");
                    for (int t = 0; t < NQK32; t++) {
                        if (t) p("、");
                        p(g_qk32[t].win);
                    }
                    p("）\n");
                    return bail(15);
                }
                if (sym->kind == QK32_SYSCALL) {
                    /* 问内核：这个名字现在是几号。号对不上就整份拒，绝不"凑合填一个"。 */
                    long nr = sys_abi_find(sym->qk, sl(sym->qk));
                    if (nr < 0) {
                        p("\n[mono] 内核不认 "); p(sym->qk);
                        p("（abi_find 回 "); pdec(nr); p("）\n");
                        return bail(15);
                    }
                    if (*sym->slot >= 0 && *sym->slot != (int)nr) {
                        p("\n[mono] 同一个符号对出两个号："); p(sym->qk);
                        p(" 先前 "); pdec(*sym->slot); p("，这次 "); pdec(nr); p("\n");
                        return bail(15);
                    }
                    *sym->slot = (int)nr;
                    if (k) p("、");
                    p(fn); p("="); p(sym->qk); p(" 号 "); pdec(nr);
                } else {
                    /* 要回 C 办事的：桩里自己从 fn 槽取地址，装载这边只填 IAT。 */
                    if (k) p("、");
                    p(fn); p("="); p(sym->qk); p("（mono 内实现）");
                }
                *(unsigned long long *)(actual + ft + k * 8) = sym->stub;
                imp_cnt++;
                if (k >= 63) break;
            }
            p("\n");
            d++;
        }
        p("[mono] IAT 填好 "); pdec((long)imp_cnt); p(" 项\n");
    } else {
        p("[mono] 没有导入表");
        p(delta ? "\n" : "，样本不调任何外部函数\n");
    }

    /* ---------- 五点五、TLS 目录（数据目录第 9 项） ----------
     * b160：有 .tls 的程序靠 AddressOfIndex 那一格找自己的 TLS 块。
     * 这里给它一块页对齐的内存、把 raw data 拷进去、占一个 TLV 槽指向这块，
     * 再把槽号写回 AddressOfIndex——于是 TlsGetValue(*AddressOfIndex) 正好
     * 返回块基址，跟真 Windows 的约定一致。回调（AddressOfCallBacks）不跑。 */
    {
        unsigned tls_rva = rd32(opt + 112 + 9 * 8);
        unsigned tls_sz = rd32(opt + 112 + 9 * 8 + 4);
        if (tls_rva && tls_sz >= 40) {
            if (tls_rva + tls_sz > size_image) {
                p("[mono] TLS 目录越界\n");
                return bail(16);
            }
            const unsigned char *td = (const unsigned char *)(actual + tls_rva);
            unsigned long long s0 = rd64(td);
            unsigned long long e0 = rd64(td + 8);
            unsigned long long pidx = rd64(td + 16);
            unsigned long long pcb = rd64(td + 24);
            unsigned zero = rd32(td + 32);
            unsigned long long nraw = (e0 > s0) ? (e0 - s0) : 0;
            unsigned long need = (unsigned long)(nraw + zero);
            unsigned long pages = (need + 4095) & ~4095ul;
            if (!pages) pages = 4096;
            unsigned char *blk = (unsigned char *)sys_mmap(pages, 7);
            g_tls_blk = blk;
            g_tls_pages = pages;
            if (!blk) {
                p("[mono] TLS 块要不到内存\n");
                return bail(16);
            }
            for (unsigned long long i = 0; i < nraw; i++) {
                blk[i] = *(const unsigned char *)(actual + (s0 - image_base) + i);
            }
            int slot = -1;
            for (int i = 0; i < QK_TLV; i++) {
                if (!g_tlv_used[i]) {
                    slot = i;
                    g_tlv_used[i] = 1;
                    g_tlv[i] = (unsigned long long)blk;
                    break;
                }
            }
            if (slot < 0) {
                p("[mono] TLV 槽用光了，TLS 目录不接\n");
                return bail(16);
            }
            if (pidx) {
                *(unsigned *)(actual + (pidx - image_base)) = (unsigned)slot;
            }
            p("[mono] TLS 目录：raw ");
            pdec((long)nraw);
            p(" 字节 + 零填 ");
            pdec((long)zero);
            p("，块 ");
            phex((unsigned long long)blk);
            p("，索引 ");
            pdec(slot);
            p(pcb ? "（带回调，不跑）" : "");
            p("\n");
        } else {
            p("[mono] 没有 TLS 目录\n");
        }
    }

    /* ---------- 五点六、异常表（.pdata） ---------- */
    /* 数据目录第 3 项。每一项 12 字节：Begin/End/UnwindInfo 三个 RVA。这里只先
     * 认表、核范围、点一遍 UNWIND_INFO 的头，让 RtlLookupFunctionEntry 有的查；
     * 真展开（RtlVirtualUnwind 那套）还没做。 */
    unsigned exc_rva = rd32(opt + 112 + 3 * 8);
    unsigned exc_sz = rd32(opt + 112 + 3 * 8 + 4);
    g_exc_rva = 0;
    g_exc_cnt = 0;
    g_exc_eh = 0;
    if (exc_rva && exc_sz >= 12) {
        unsigned n = exc_sz / 12;
        unsigned good = 0, eh = 0;
        for (unsigned i = 0; i < n; i++) {
            unsigned *rf = (unsigned *)(actual + exc_rva + i * 12);
            if (rf[1] <= rf[0] || rf[1] > size_image) {
                p("[mono] 第 "); pdec((long)i); p(" 条异常项范围不对：");
                phex(rf[0]); p(" .. "); phex(rf[1]); p("\n");
                continue;
            }
            good++;
            unsigned ui = rf[2];
            if (ui + 4 <= size_image) {
                unsigned char *u = (unsigned char *)(actual + ui);
                if ((u[0] & 7) == 1 && ((u[0] >> 3) & 1)) eh++;
            }
        }
        g_exc_rva = exc_rva;
        g_exc_cnt = good;
        g_exc_eh = eh;
        p("[mono] 异常表："); pdec((long)n); p(" 条，可用 ");
        pdec((long)good); p(" 条，有处理器 "); pdec((long)eh); p(" 条\n");
    } else {
        p("[mono] 没有异常表\n");
    }

    /* ---------- 六、跳进去 ---------- */
    unsigned long long ep = actual + entry;
    p("[mono] 跳到入口 "); phex(ep); p("\n");
    int (*entry_fn)(void) = (int (*)(void))ep;
    int rc = entry_fn();
    p("[mono] 入口返回 "); pdec((long)rc);
    p("，镜像 "); pdec((long)size_image); p(" 字节这就还掉\n");
    return bail(0);
}

static unsigned char g_mut[4096];

static char g_argbuf[96];

static int ends_exe(const char *s) {
    int n = sl(s);
    if (n < 4) return 0;
    const char *e = s + n - 4;
    return (e[0] == '.' && (e[1] == 'e' || e[1] == 'E') && (e[2] == 'x' || e[2] == 'X') &&
            (e[3] == 'e' || e[3] == 'E'));
}

int main(void) {
    /* b158：先看有没有人来点名。kshell 的 run 会把 FILE [ARGS] 交给 spawn_image，
     * 内核存在任务块里，这里 sys_args 取出来。首词是 *.exe 就直接装它，
     * 整行原样当命令行（GetCommandLineA 拿到的就是这一行）；否则走自检那六轮。 */
    g_argbuf[0] = 0;
    long na = sys_args(g_argbuf, 90);
    if (na > 0) {
        g_argbuf[na < 90 ? na : 90] = 0;
        char nm[41];
        int k = 0;
        while (g_argbuf[k] && g_argbuf[k] != ' ' && k < 40) {
            nm[k] = g_argbuf[k];
            k++;
        }
        nm[k] = 0;
        if (ends_exe(nm)) {
            int c = 0;
            while (g_argbuf[c] && c < 150) {
                g_cmdline[c] = g_argbuf[c];
                c++;
            }
            g_cmdline[c] = 0;
            g_cmdline_fixed = 1;
            p("[mono] 命令行点名装："); p(g_cmdline); p("\n");
            int r = run_from_disk(nm);
            p("[mono] 点名那一轮返回 "); pdec(r); p("\n");
            return r;
        }
    }

    /* 先跟内核的冻结表对一次账：名字 -> 号。最后一个故意是没发过的名字，
     * 内核应当回 -2，证明它不是"总能查到点什么"。 */
    p("[mono] 内核冻结表点名：");
    const char *probe[] = {"read", "write", "exit", "sleep", "map_at", "abi_find", "nosuch"};
    for (int i = 0; i < (int)(sizeof(probe) / sizeof(probe[0])); i++) {
        if (i) p("，");
        p(probe[i]); p("="); pdec(sys_abi_find(probe[i], sl(probe[i])));
    }
    p("\n");

    p("[mono] === 第一轮：不占位，首选基址应当拿得到 ===\n");
    int r1 = load_image(g_pe_sample, g_pe_sample_len, 0);
    if (r1) {
        p("[mono] 第一轮失败，码 "); pdec((long)r1); p("\n");
        return r1;
    }
    p("[mono] === 第二轮：先占一页，逼它按偏差修地址 ===\n");
    int r2 = load_image(g_pe_sample, g_pe_sample_len, 1);
    if (r2) {
        p("[mono] 第二轮失败，码 "); pdec((long)r2); p("\n");
        return r2;
    }

    /* 第三轮：把 KERNEL32 里的 WriteFile 改成 WriteFilX，加载器必须拒绝，
     * 不能"找不到就当 0 填进 IAT"——那会变成跳到空指针。 */
    if (g_pe_sample_len > (int)sizeof(g_mut)) {
        p("[mono] 样本太大，没法做第三轮\n");
        return 16;
    }
    for (int i = 0; i < g_pe_sample_len; i++) g_mut[i] = g_pe_sample[i];
    /* 只改 .idata 里那个 hint/name 项：它前面是两个字节的 hint（全 0）。
     * 消息串里也有 "WriteFile" 这三个字（样本自己印的文案），不能误伤——
     * 上一版就是这么改错的，结果改的是打印文案，导入照样成功。 */
    int hit = 0;
    for (int i = 0; i + 11 <= g_pe_sample_len; i++) {
        if (g_mut[i] || g_mut[i + 1]) continue;
        const char *w = "WriteFile";
        int k = 0;
        while (k < 9 && (char)g_mut[i + 2 + k] == w[k]) k++;
        if (k == 9 && g_mut[i + 11] == 0) {
            g_mut[i + 10] = 'X'; /* WriteFile -> WriteFilX */
            hit = 1;
            break;
        }
    }
    if (!hit) {
        p("[mono] 样本里找不到 WriteFile，第三轮做不了\n");
        return 16;
    }
    p("[mono] === 第三轮：导入名改成 WriteFilX，应当被拒 ===\n");
    int r3 = load_image(g_mut, g_pe_sample_len, 0);
    if (r3 != 15) {
        p("[mono] 第三轮没被拒，码 "); pdec((long)r3); p("\n");
        return 17;
    }
    p("[mono] 三轮都通过：搬地址、按偏差重定位、导入表填 IAT；不认识的符号被拒\n");

    /* 第二块自证：同一条服务上连做 6 次读，每次自带答复端。桌面那边也在读写盘，
     * 共用一条 fs.rep 时这里会拿到别人的答复（首轮就是 -31）。6 次要字字一致。 */
    {
        char b[64];
        int ok = 0;
        int bad = -1;
        for (int i = 0; i < 6; i++) {
            int n = fs_read_at("readme.txt", 0, 48, b);
            if (n == 48) {
                ok++;
            } else if (bad < 0) {
                bad = n;
            }
        }
        p("[mono] 连读 6 次 readme.txt：成功 ");
        pdec(ok);
        p(" 次");
        if (bad >= 0) {
            p("，第一处失败码 ");
            pdec(bad);
        }
        p(ok == 6 ? "，答复各走各的\n" : "，答复被抢过\n");
    }

    /* 第四轮：不装内置样本，按名字从 QFS 里读一个 exe 出来装。
     * 顺便把目录列一遍——FindFirstFile/FindNextFile 是给 PE 用的那套。 */
    p("[mono] === 第四轮：从盘上装 demo.exe ===\n");
    {
        int ln = fs_list();
        p("[mono] 目录 ");
        pdec(ln);
        p(" 项：");
        for (int i = 0; i < ln && i < 6; i++) {
            if (i) {
                p("、");
            }
            p(g_list[i].name);
            p("(");
            pdec((long)g_list[i].size);
            p(")");
        }
        p("\n");
        int r4 = run_from_disk("demo.exe");
        if (r4 != 0) {
            p("[mono] 第四轮失败，码 ");
            pdec(r4);
            p("\n");
            return r4;
        }
        p("[mono] 第四轮装的是盘上那份，不是内置样本\n");
    }

    /* 第四轮半：真命令行。把盘上的 mono.qe 再拉一个，参数写 "real4.exe"；
     * 那个实例的 sys_args 会读到这一行，走"命令行点名装"的岔路，装 real4 并
     * 打完一整套桩再 exit。这一轮才是"带参数启动"的真凭据，不是模拟。 */
    p("[mono] === 命令行点名自测：带参数再拉一个 mono ===\n");
    {
        unsigned char *img = (unsigned char *)sys_mmap(1u << 20, 7);
        if (!img) {
            p("[mono] 拿不到 1 MiB 缓冲\n");
        } else {
            int n = read_all("mono.qe", img, 1u << 20);
            p("[mono] mono.qe 读到 "); pdec(n); p(" 字节\n");
            if (n > 0) {
                long t = sys_spawn_image(img, (unsigned)n, "real4.exe");
                p("[mono] spawn_image -> "); pdec(t); p("\n");
                if (t > 0) {
                    int code = 0;
                    long wr = -11;
                    for (int w = 0; w < 500; w++) {
                        code = 0;
                        wr = sys_wait_nb((int)t, &code);
                        if (wr != -11) break;
                        sys_sleep(10);
                    }
                    p("[mono] 子任务 "); pdec(t); p(" 收尸结果 "); pdec(wr);
                    p(" 退出码 "); pdec(code); p("\n");
                }
            }
            sys_munmap(img, 1u << 20);
        }
    }

    /* 第五轮：真链接器产物。gcc 编 ELF 目标，GNU ld 用 i386pep 直接链成 PE32+，
     * 节表、对齐、.idata/.reloc 全是链接器排的。它写串口后返回，不 exit。 */
    p("[mono] === 第五轮：GNU ld 链出来的真 PE ===\n");
    {
        int r5 = run_from_disk("real.exe");
        p("[mono] 第五轮返回 ");
        pdec(r5);
        p("\n");
        if (r5 != 0) {
            p("[mono] 第五轮失败，码 ");
            pdec(r5);
            p("\n");
        }
    }

    /* 第六轮：同一个真链接器，但这次带 import library。
     * dlltool 装不上，就用 ld --out-implib 从一个只有导出表的假 KERNEL32.dll
     * 反吐出标准 import library，源码里靠 __imp_WriteFile 取 IAT 槽再间接调，
     * 等价于 __declspec(dllimport)。这一轮是"真编译器产出的代码走 IAT 调 QK 桩"，
     * 最后 ExitProcess 收工，会带走 mono。 */
    p("[mono] === 第六轮：真导入库 + IAT ===\n");
    {
        int r6 = run_from_disk("real3.exe");
        p("[mono] 第六轮返回 ");
        pdec(r6);
        p("（写完就返回，ExitProcess 留给最后一轮）\n");
        if (r6 != 0) {
            p("[mono] 第六轮失败，码 ");
            pdec(r6);
            p("\n");
        }
    }

    /* 第七轮：CRT 开局件——TLS 槽、临界区、SYSTEM_INFO、STARTUPINFOA、
     * 版本号、进程号、代码页。它写完就返回。 */
    p("[mono] === 第七轮：CRT 开局件（TLS 槽、临界区、SYSTEM_INFO） ===\n");
    {
        int r7 = run_from_disk("real5.exe");
        p("[mono] 第七轮返回 ");
        pdec(r7);
        p("\n");
        if (r7 != 0) {
            p("[mono] 第七轮失败，码 ");
            pdec(r7);
            p("\n");
        }
    }

    /* 第八轮：TLS 目录。样本的 .tls 目录是链接后由 tools/mktls.py 挂上去的，
     * 程序自己按 PE 头去找、再拿 TlsGetValue 校块里的 raw。它写完就返回。 */
    p("[mono] === 第八轮：TLS 目录 ===\n");
    {
        int r8 = run_from_disk("real6.exe");
        p("[mono] 第八轮返回 ");
        pdec(r8);
        p("\n");
        if (r8 != 0) {
            p("[mono] 第八轮失败，码 ");
            pdec(r8);
            p("\n");
        }
    }

    /* 第九轮：异常表。样本拿自己的函数地址问 RtlLookupFunctionEntry，再自己
     * 按 PE 头把那张 RUNTIME_FUNCTION 读出来对。表是链接后由 tools/mkpdata.py
     * 挂的。它写完就返回。 */
    p("[mono] === 第九轮：异常表（.pdata） ===\n");
    {
        int r9 = run_from_disk("real7.exe");
        p("[mono] 第九轮返回 ");
        pdec(r9);
        p("\n");
        if (r9 != 0) {
            p("[mono] 第九轮失败，码 ");
            pdec(r9);
            p("\n");
        }
    }

    /* 第十轮：真的展开一帧。样本自己摆一个带序言的函数（push rbp / mov rsp,rbp /
     * sub rsp,0x40 / push rbx,rsi,rdi），把现场交出来，再看 RtlVirtualUnwind 能不能
     * 按 .xdata 里的六条展开码把寄存器从栈上找回、把 Rsp 退回调用者。 */
    p("[mono] === 第十轮：真展开（RtlVirtualUnwind） ===\n");
    {
        int r10 = run_from_disk("real8.exe");
        p("[mono] 第十轮返回 ");
        pdec(r10);
        p("\n");
        if (r10 != 0) {
            p("[mono] 第十轮失败，码 ");
            pdec(r10);
            p("\n");
        }
    }

    /* 第十二轮：撤一串帧。真三层调用链（栈切在样本自备的假栈上），
     * RtlUnwindCtx 一路往外撤到 launcher 帧底、装回寄存器再跳进续点；
     * 层2 的表拆成链头 + 续段，层3 存了一个 xmm6，另有一个机器帧。 */
    p("[mono] === 第十二轮：撤一串帧（RtlUnwind） ===\n");
    {
        int r12 = run_from_disk("real9.exe");
        p("[mono] 第十二轮返回 ");
        pdec(r12);
        p("（不返回说明它一路撤到底、跳进了续点）\n");
        if (r12 != 0) {
            p("[mono] 第十二轮失败，码 ");
            pdec(r12);
            p("\n");
        }
    }

    /* 第十一轮：一整套常用 KERNEL32 桩——标准输出句柄、时钟、睡眠、一页虚拟内存
     * 写读校验、模块基址、命令行、lstrlenA。这一轮末尾的 ExitProcess 会带走
     * mono，所以它必须排在最后。 */
    p("[mono] === 第九轮：一整套 KERNEL32 桩（最后一件，ExitProcess 收尾） ===\n");
    {
        int r11 = run_from_disk("real4.exe");
        p("[mono] 第十一轮返回 ");
        pdec(r11);
        p("（ExitProcess 会带走 mono，正常就不会回到这里）\n");
    }
    return 0;
}
