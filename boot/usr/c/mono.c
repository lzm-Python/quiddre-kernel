/* mono.qe —— QK 0.3 的 MONO 兼容层
 *
 * b148/b149 已经能：读头、按段拷体、按 .reloc 修 DIR64、跳到入口。
 * 这一版（b161）补的是"导入表"——真程序不可能不调 Win32：
 *
 *   1. 走 Import Directory（数据目录 1），逐条读 ILT，拿到 DLL 名与函数名
 *   2. 按名字查 kernel32 的最小桩表，把地址写进 IAT（IAT 可以被重定位影响，
 *      所以写地址用的是装载后的实际基址 actual + RVA）
 *   3. 桩函数自己用一段顶层 asm 把 Win64 调用约定（rcx/rdx/r8/r9）搬成
 *      QK 的 SysV 口径（rdi/rsi/rdx/rcx），再 jmp 进 C 实现——
 *      这样 PE 里的 call [IAT] 就是真的在调函数，不是打补丁跳回去。
 *
 * b163 起 PE 能读真文件：CreateFileA/ReadFile/CloseHandle 走 ring3 的
 * fsd 服务（fs.req/fs.rep），命令行也从 argv 拼出来给 GetCommandLineA。
 * b162 起桩表从 3 个扩到 9 个，并且拿"clang + lld-link 真编出来的 PE"做回归，
 * 不再只跑手搓字节的样本。仍然不做的：TLS 回调、异常表（SEH）、
 * user32/gdi32、DLL 依赖递归（只认 kernel32 一档）。
 */
#include "libc.h"

extern const unsigned char g_pe_sample[];
extern const int g_pe_sample_len;
/* 真 PE：tools/winpe/hello.c 用 clang+lld-link 编出来的，4 段、带 .reloc */
extern const unsigned char g_win_pe[];
extern const int g_win_pe_len;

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

/* 段表放全局：导入表、重定位都要按 RVA 找文件偏移，用同一份最省事 */
static unsigned g_sva[MAXSEC], g_svs[MAXSEC], g_srs[MAXSEC], g_srp[MAXSEC];
static unsigned g_nsec;

static unsigned rva2off(unsigned rva, int *ok) {
    for (unsigned i = 0; i < g_nsec; i++) {
        unsigned sz = g_svs[i] ? g_svs[i] : g_srs[i];
        if (rva >= g_sva[i] && rva < g_sva[i] + sz) {
            if (ok) *ok = 1;
            return g_srp[i] + (rva - g_sva[i]);
        }
    }
    if (ok) *ok = 0;
    return 0;
}

static int name_eq(const char *a, const char *b) {
    int i = 0;
    while (a[i] && b[i]) {
        if (a[i] != b[i]) return 0;
        i++;
    }
    return a[i] == 0 && b[i] == 0;
}

/* ---------------- kernel32 极小子集 ----------------
 * 注意：这三支的"外面那一层"在 asm 里，接收的是 Win64 口径的 rcx/rdx/r8/r9；
 * 进了 C 就是 QK 自己的 SysV 口径。返回 int 语义也按 Win32 来：成功 1，失败 0。
 */
long qk_k32_get_std_handle(long which) {
    (void)which;   /* STD_OUTPUT_HANDLE / STD_ERROR_HANDLE 一律回 1，串口/终端是同一个 */
    return 1;
}

long qk_k32_write_file(long h, const void *buf, long n, unsigned *written) {
    /* written 是 Win32 的 LPDWORD——4 字节。早先这里写成 long* 会顺手把上面
     * 4 字节踩掉，正好落在 PE 的返回地址槽上，于是 wstr 一 ret 就跳到 0。 */
    if (n < 0) {
        n = 0;
    }
    long rc = sys_write((int)h, buf, (size_t)n);
    if (written) {
        *written = rc < 0 ? 0u : (unsigned)rc;
    }
    return rc < 0 ? 0 : 1;
}

long qk_k32_exit_process(long code) {
    sys_exit((int)code);
    return 0;
}

/* ---------------- ring3 文件服务客户端 ----------------
 * QK 里没有"内核替你开文件"这回事：文件全在 fsd.qe 手里，客户端连
 * fs.req / fs.rep 两条管道说话。这里就用同一份协议，只是对 PE 装成
 * CreateFileA 的样子——PE 那边看到的是句柄，我们这边是一张 8 槽小表，
 * 开文件时一次性读进 4 KiB 缓冲，ReadFile 只是从缓冲里搬。
 */
struct mono_fsreq {
    unsigned int op, off, len, flags;
    char name[40];
    unsigned int pad;
};
struct mono_fsrep {
    int status;
    unsigned int len, files, total, used;
    char model[41];
    unsigned char pad[3];
};

static int g_frq = -1;
static int g_frp = -1;

static int mono_fs_svc(void) {
    if (g_frq >= 0) {
        return 0;
    }
    int a = (int)sys_connect("fs.req");
    int b = (int)sys_connect("fs.rep");
    if (a < 0 || b < 0) {
        return -1;
    }
    g_frq = a;
    g_frp = b;
    sys_set_nonblock(g_frp, 1);
    return 0;
}

static int mono_fs_wait(void *dst, int len) {
    unsigned char *p = (unsigned char *)dst;
    int got = 0;
    for (int t = 0; t < 400 && got < len; t++) {
        long n = sys_read(g_frp, p + got, (size_t)(len - got));
        if (n > 0) {
            got += (int)n;
            t = 0;
        } else {
            sys_sleep(2);
        }
    }
    return got == len ? 0 : -1;
}

/* 发请求前先把回复管道排空：fsd 偶尔会把上一条的答复迟到，残字节会把
 * 后面每个请求的回复整体错位（表现是"读 14 字节拿到 527"这种荒谬数）。
 * 排空是幂等的，代价是几次非阻塞 read。 */
static void mono_fs_drain(void) {
    unsigned char junk[128];
    for (int t = 0; t < 16; t++) {
        long n = sys_read(g_frp, junk, sizeof(junk));
        if (n <= 0) {
            return;
        }
    }
}

/* 读文件：返回字节数，负数表示失败（-2 文件不存在，-9 服务没起来） */
static int mono_fs_read(const char *path, unsigned off, unsigned want, void *buf, int cap) {
    if (mono_fs_svc() != 0) {
        return -9;
    }
    mono_fs_drain();
    struct mono_fsreq q;
    unsigned char *qp = (unsigned char *)&q;
    for (unsigned i = 0; i < sizeof(q); i++) {
        qp[i] = 0;
    }
    q.op = 3;            /* FS_OP_READ */
    q.off = off;
    q.len = want;
    if (want > (unsigned)cap) {
        q.len = (unsigned)cap;
    }
    int k = 0;
    for (; path[k] && k < 39; k++) {
        q.name[k] = path[k];
    }
    q.name[k] = 0;
    if (sys_write(g_frq, &q, sizeof(q)) != (long)sizeof(q)) {
        return -8;
    }
    struct mono_fsrep r;
    if (mono_fs_wait(&r, (int)sizeof(r)) != 0) {
        return -7;
    }
    if (r.status != 0) {
        return r.status;
    }
    unsigned got = r.len;
    if (got > (unsigned)cap) {
        got = (unsigned)cap;
    }
    if (got && mono_fs_wait(buf, (int)got) != 0) {
        return -6;
    }
    return (int)got;
}

/* 列目录：fsd 的 LIST 回 "名字 大小\n" 的整段文本，用来一次问出文件大小 */
static int mono_fs_list(void *buf, int cap) {
    if (mono_fs_svc() != 0) {
        return -9;
    }
    mono_fs_drain();
    struct mono_fsreq q;
    unsigned char *qp = (unsigned char *)&q;
    for (unsigned i = 0; i < sizeof(q); i++) {
        qp[i] = 0;
    }
    q.op = 2;            /* FS_OP_LIST */
    if (sys_write(g_frq, &q, sizeof(q)) != (long)sizeof(q)) {
        return -8;
    }
    struct mono_fsrep r;
    if (mono_fs_wait(&r, (int)sizeof(r)) != 0) {
        p("[mono] LIST 没等到回复\n");
        return -7;
    }
    if (r.status != 0) {
        return r.status;
    }
    unsigned got = r.len;
    if (got > (unsigned)cap) {
        got = (unsigned)cap;
    }
    if (got && mono_fs_wait(buf, (int)got) != 0) {
        return -6;
    }
    return (int)got;
}

/* 从 LIST 的文本里把某个名字的大小抠出来：名字后跟一个空格，再跟十进制数 */
static int mono_fs_size(const char *path, unsigned *out) {
    static char lb[3100];
    int n = mono_fs_list(lb, (int)sizeof(lb));
    if (n < 0) {
        return n;
    }
    int plen = 0;
    while (path[plen]) {
        plen++;
    }
    for (int i = 0; i + plen < n; i++) {
        if (i > 0 && lb[i - 1] != '\n') {
            continue;
        }
        int k = 0;
        while (k < plen && lb[i + k] == path[k]) {
            k++;
        }
        if (k != plen || lb[i + k] != ' ') {
            continue;
        }
        unsigned v = 0;
        int d = i + k + 1;
        while (d < n && lb[d] >= '0' && lb[d] <= '9') {
            v = v * 10u + (unsigned)(lb[d] - '0');
            d++;
        }
        *out = v;
        return 0;
    }
    return -4;   /* 目录里没有：当成找不到 */
}

/* ---------------- PE 看到的文件句柄 ----------------
 * INVALID_HANDLE_VALUE 用 -1 表示；有效句柄从 0x100 起。
 * 句柄里只留"名字 + 大小 + 当前读写位置"，不留整份内容——大文件靠按偏移
 * 向 fsd 分批要（fsd 单次上限 3000 字节），PE 要多少给多少，内存不跟着涨。
 */
#define MONO_HF_MAX 8
#define MONO_HF_CHUNK 3000   /* 和 fsd 的 READ 上限对齐，超过它会被静默截断 */

struct mono_hf {
    int used;
    unsigned size, pos;
    char name[40];
};

static struct mono_hf g_hf[MONO_HF_MAX];

/* Win32 的路径写法搬成 QK 的：去掉盘符，反斜杠换正斜杠，开头的斜杠也去掉 */
static void mono_path(const char *in, char *out, int cap) {
    int i = 0, o = 0;
    if (in[0] && in[1] == ':') {
        i = 2;
    }
    while (in[i] == '\\' || in[i] == '/') {
        i++;
    }
    for (; in[i] && o < cap - 1; i++) {
        out[o++] = (in[i] == '\\') ? '/' : in[i];
    }
    out[o] = 0;
}

/* 命令行：main 收 argv，这里拼成一行给 PE 的 GetCommandLineA/W 用 */
static char g_cmdline[192];
static unsigned short g_cmdline_w[192];

/* 兼容层全局：模块基址（GetModuleHandleA 唯一可信来源）、最近错误码 */
static unsigned long long g_image_base;
static unsigned long g_last_error;

/* 极简堆：只增不还。PE 里的 HeapAlloc 拿走的就是 compat 层自己这块静态区，
 * 不碰内核、不碰别的进程——先让"能分配、不重叠"成立，回收以后再说。 */
#define MONO_HEAP_MAX (256 * 1024)
static unsigned char g_heap[MONO_HEAP_MAX];
static unsigned g_heap_used;
static int g_heap_bad;

long qk_k32_get_process_heap(long unused) {
    (void)unused;
    return 1;   /* 句柄不校验：只有一个堆 */
}

long qk_k32_heap_alloc(long heap, long flags, long size) {
    (void)heap; (void)flags;
    if (size <= 0) {
        g_heap_bad = 1;
        return 0;
    }
    unsigned need = ((unsigned)size + 15u) & ~15u;
    if (g_heap_used + need > MONO_HEAP_MAX) {
        g_heap_bad = 1;
        return 0;
    }
    unsigned long long r = (unsigned long long)(unsigned long)g_heap + g_heap_used;
    g_heap_used += need;
    return (long)r;
}

long qk_k32_heap_free(long heap, long flags, long p) {
    (void)heap; (void)flags; (void)p;
    return 1;   /* 只增不还，free 恒成功 */
}

long qk_k32_get_module_handle(long name) {
    (void)name;
    return (long)g_image_base;
}

long qk_k32_get_command_line(void) {
    if (!g_cmdline[0]) {
        const char *d = "mono.exe";
        int i = 0;
        while (d[i]) { g_cmdline[i] = d[i]; i++; }
        g_cmdline[i] = 0;
    }
    return (long)(unsigned long)g_cmdline;
}

long qk_k32_get_command_line_w(void) {
    if (!g_cmdline_w[0]) {
        int i = 0;
        for (; g_cmdline[i] && i < 190; i++) {
            g_cmdline_w[i] = (unsigned short)g_cmdline[i];
        }
        g_cmdline_w[i] = 0;
    }
    return (long)(unsigned long)g_cmdline_w;
}

long qk_k32_get_last_error(long unused) {
    (void)unused;
    return (long)g_last_error;
}

long qk_k32_set_last_error(long code) {
    g_last_error = (unsigned long)code;
    return 0;
}

long qk_k32_get_file_size(long h, long high) {
    int idx = (int)h - 0x100;
    if (idx < 0 || idx >= MONO_HF_MAX || !g_hf[idx].used) {
        g_last_error = 6;   /* ERROR_INVALID_HANDLE */
        return -1;
    }
    if (high) {
        *(unsigned *)high = 0;   /* QFS 单个文件到不了 4 GiB，高 32 位恒 0 */
    }
    return (long)g_hf[idx].size;
}

long qk_k32_create_file(long name, long access, long share, long sa,
                        long disp, long flags, long tmpl) {
    (void)access; (void)share; (void)sa; (void)disp; (void)flags; (void)tmpl;
    int idx = -1;
    for (int i = 0; i < MONO_HF_MAX; i++) {
        if (!g_hf[i].used) {
            idx = i;
            break;
        }
    }
    if (idx < 0) {
        g_last_error = 0x3E;   /* ERROR_HANDLE_EOF：句柄表满了 */
        return -1;
    }
    char path[80];
    mono_path((const char *)(unsigned long)name, path, (int)sizeof(path));
    unsigned size = 0;
    int n = mono_fs_size(path, &size);
    if (n < 0) {
        /* fsd 找不到文件回 -4，Win32 那边对应 ERROR_FILE_NOT_FOUND(2)；
         * 其它失败一律 ERROR_ACCESS_DENIED(5)，别把错误揉成一句"失败"。 */
        g_last_error = (unsigned long)(-n == 4 ? 2 : 5);
        return -1;
    }
    g_hf[idx].used = 1;
    g_hf[idx].size = size;
    g_hf[idx].pos = 0;
    int k = 0;
    for (; path[k] && k < 39; k++) {
        g_hf[idx].name[k] = path[k];
    }
    g_hf[idx].name[k] = 0;
    return (long)(0x100 + idx);
}

long qk_k32_read_file(long h, void *buf, long n, unsigned *readp, long ov) {
    (void)ov;
    int idx = (int)h - 0x100;
    if (idx < 0 || idx >= MONO_HF_MAX || !g_hf[idx].used) {
        g_last_error = 6;
        if (readp) {
            *readp = 0;
        }
        return 0;
    }
    unsigned want = n > 0 ? (unsigned)n : 0;
    unsigned left = g_hf[idx].size > g_hf[idx].pos ? g_hf[idx].size - g_hf[idx].pos : 0;
    if (want > left) {
        want = left;   /* 到头了就少给，ReadFile 照 Win32 口径回成功 + 实读字节 */
    }
    unsigned done = 0;
    while (done < want) {
        unsigned chunk = want - done;
        if (chunk > MONO_HF_CHUNK) {
            chunk = MONO_HF_CHUNK;
        }
        int got = mono_fs_read(g_hf[idx].name, g_hf[idx].pos + done, chunk,
                               (unsigned char *)buf + done, (int)chunk);
        if (got < 0) {
            p("[mono] 读失败 code=");
            pdec(got);
            p(" off=");
            pdec((long)(g_hf[idx].pos + done));
            p(" want=");
            pdec((long)chunk);
            p("\n");
            g_last_error = 5;
            if (done == 0) {
                if (readp) {
                    *readp = 0;
                }
                return 0;
            }
            break;   /* 已经搬到一半：按短读处理，别把拿到的字节扔掉 */
        }
        done += (unsigned)got;
        if ((unsigned)got < chunk) {
            /* fsd 少给了：到底了。把大小校到真实长度，后续 GetFileSize 才准 */
            g_hf[idx].size = g_hf[idx].pos + done;
            break;
        }
    }
    g_hf[idx].pos += done;
    if (readp) {
        *readp = done;
    }
    return 1;
}

/* SetFilePointer(h, lo, hiptr, method)：method 0=开头 1=当前 2=结尾 */
long qk_k32_set_file_pointer(long h, long lo, long hiptr, long method) {
    int idx = (int)h - 0x100;
    if (idx < 0 || idx >= MONO_HF_MAX || !g_hf[idx].used) {
        g_last_error = 6;
        return -1;
    }
    long long hi = hiptr ? (long long)*(unsigned *)hiptr : 0;
    long long delta = (hi << 32) | (unsigned)lo;
    long long base = method == 0 ? 0 : (method == 1 ? (long long)g_hf[idx].pos
                                                     : (long long)g_hf[idx].size);
    long long np = base + delta;
    if (np < 0) {
        g_last_error = 0x57;   /* ERROR_INVALID_PARAMETER：不许退到文件前面 */
        return -1;
    }
    g_hf[idx].pos = (unsigned)np;
    return (long)g_hf[idx].pos;
}

long qk_k32_close_handle(long h) {
    int idx = (int)h - 0x100;
    if (idx >= 0 && idx < MONO_HF_MAX && g_hf[idx].used) {
        g_hf[idx].used = 0;
        return 1;
    }
    if (h >= 0 && h <= 2) {
        return 1;   /* 标准句柄给个大概，别让 PE 以为关了不行 */
    }
    g_last_error = 6;
    return 0;
}
void k32_GetStdHandle(void);
void k32_WriteFile(void);
void k32_ExitProcess(void);
void k32_GetProcessHeap(void);
void k32_HeapAlloc(void);
void k32_HeapFree(void);
void k32_GetModuleHandleA(void);
void k32_GetModuleHandleW(void);
void k32_GetCommandLineA(void);
void k32_GetCommandLineW(void);
void k32_GetLastError(void);
void k32_SetLastError(void);
void k32_CreateFileA(void);
void k32_ReadFile(void);
void k32_CloseHandle(void);
void k32_GetFileSize(void);
void k32_SetFilePointer(void);

__asm__(
".text\n"
/* 每个桩都按同一套路：
 *   push rdi / push rsi / push rbx  ——  Win64 里这三个是"被调用方保存"，
 *   但 QK 的 C 代码是 SysV 口径，rdi/rsi 属于调用方可用，必须由桩自己护住。
 *   三次 push 顺带把 rsp 校到 16 字节对齐（进桩时 rsp%16==8）。
 *   搬完参数用 call 而不是 jmp：返回前还得把三个寄存器弹回来。
 */
".macro K32_ENTER\n\t"
"pushq %rdi\n\t"
"pushq %rsi\n\t"
"pushq %rbx\n"
".endm\n"
".macro K32_LEAVE\n\t"
"popq %rbx\n\t"
"popq %rsi\n\t"
"popq %rdi\n\t"
"ret\n"
".endm\n"

".globl k32_GetStdHandle\n"
".type k32_GetStdHandle,@function\n"
"k32_GetStdHandle:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"call qk_k32_get_std_handle\n\t"
"K32_LEAVE\n"

".globl k32_WriteFile\n"
".type k32_WriteFile,@function\n"
"k32_WriteFile:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"movq %rdx, %rsi\n\t"
"movq %r8, %rdx\n\t"
"movq %r9, %rcx\n\t"
"call qk_k32_write_file\n\t"
"K32_LEAVE\n"

".globl k32_ExitProcess\n"
".type k32_ExitProcess,@function\n"
"k32_ExitProcess:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"call qk_k32_exit_process\n\t"
"K32_LEAVE\n"

".globl k32_GetProcessHeap\n"
".type k32_GetProcessHeap,@function\n"
"k32_GetProcessHeap:\n\t"
"K32_ENTER\n\t"
"xorl %edi, %edi\n\t"
"call qk_k32_get_process_heap\n\t"
"K32_LEAVE\n"

".globl k32_HeapAlloc\n"
".type k32_HeapAlloc,@function\n"
"k32_HeapAlloc:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"movq %rdx, %rsi\n\t"
"movq %r8, %rdx\n\t"
"call qk_k32_heap_alloc\n\t"
"K32_LEAVE\n"

".globl k32_HeapFree\n"
".type k32_HeapFree,@function\n"
"k32_HeapFree:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"movq %rdx, %rsi\n\t"
"movq %r8, %rdx\n\t"
"call qk_k32_heap_free\n\t"
"K32_LEAVE\n"

".globl k32_GetModuleHandleA\n"
".type k32_GetModuleHandleA,@function\n"
"k32_GetModuleHandleA:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"call qk_k32_get_module_handle\n\t"
"K32_LEAVE\n"

".globl k32_GetModuleHandleW\n"
".type k32_GetModuleHandleW,@function\n"
"k32_GetModuleHandleW:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"call qk_k32_get_module_handle\n\t"
"K32_LEAVE\n"

".globl k32_GetCommandLineA\n"
".type k32_GetCommandLineA,@function\n"
"k32_GetCommandLineA:\n\t"
"K32_ENTER\n\t"
"call qk_k32_get_command_line\n\t"
"K32_LEAVE\n"

".globl k32_GetCommandLineW\n"
".type k32_GetCommandLineW,@function\n"
"k32_GetCommandLineW:\n\t"
"K32_ENTER\n\t"
"call qk_k32_get_command_line_w\n\t"
"K32_LEAVE\n"

".globl k32_GetLastError\n"
".type k32_GetLastError,@function\n"
"k32_GetLastError:\n\t"
"K32_ENTER\n\t"
"xorl %edi, %edi\n\t"
"call qk_k32_get_last_error\n\t"
"K32_LEAVE\n"

".globl k32_SetLastError\n"
".type k32_SetLastError,@function\n"
"k32_SetLastError:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"call qk_k32_set_last_error\n\t"
"K32_LEAVE\n"

".globl k32_CreateFileA\n"
".type k32_CreateFileA,@function\n"
"k32_CreateFileA:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"        /* name */
"movq %rdx, %rsi\n\t"        /* access */
"movq %r8, %rdx\n\t"         /* share */
"movq %r9, %rcx\n\t"         /* sa */
"movq 32(%rsp), %r8\n\t"      /* 第 5 个：创建方式，在调用者栈上 */
"movq 40(%rsp), %r9\n\t"      /* 第 6 个：flags */
"pushq $0\n\t"                /* 第 7 个：模板句柄，替成 0 */
"pushq $0\n\t"                /* 对齐用 */
"call qk_k32_create_file\n\t"
"addq $16, %rsp\n\t"
"K32_LEAVE\n"

".globl k32_ReadFile\n"
".type k32_ReadFile,@function\n"
"k32_ReadFile:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"movq %rdx, %rsi\n\t"
"movq %r8, %rdx\n\t"
"movq %r9, %rcx\n\t"
"movq 32(%rsp), %r8\n\t"      /* overlapped，没用，但位置得对 */
"call qk_k32_read_file\n\t"
"K32_LEAVE\n"

".globl k32_CloseHandle\n"
".type k32_CloseHandle,@function\n"
"k32_CloseHandle:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"call qk_k32_close_handle\n\t"
"K32_LEAVE\n"

".globl k32_SetFilePointer\n"
".type k32_SetFilePointer,@function\n"
"k32_SetFilePointer:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"movq %rdx, %rsi\n\t"
"movq %r8, %rdx\n\t"
"movq %r9, %rcx\n\t"
"call qk_k32_set_file_pointer\n\t"
"K32_LEAVE\n"

".globl k32_GetFileSize\n"
".type k32_GetFileSize,@function\n"
"k32_GetFileSize:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"movq %rdx, %rsi\n\t"
"call qk_k32_get_file_size\n\t"
"K32_LEAVE\n"
);

struct k32_ent {
    const char *nm;
    void (*fn)(void);
};

static const struct k32_ent g_k32[] = {
    { "GetStdHandle", k32_GetStdHandle },
    { "WriteFile", k32_WriteFile },
    { "ExitProcess", k32_ExitProcess },
    { "GetProcessHeap", k32_GetProcessHeap },
    { "HeapAlloc", k32_HeapAlloc },
    { "HeapFree", k32_HeapFree },
    { "GetModuleHandleA", k32_GetModuleHandleA },
    { "GetModuleHandleW", k32_GetModuleHandleW },
    { "GetCommandLineA", k32_GetCommandLineA },
    { "GetCommandLineW", k32_GetCommandLineW },
    { "GetLastError", k32_GetLastError },
    { "SetLastError", k32_SetLastError },
    { "CreateFileA", k32_CreateFileA },
    { "ReadFile", k32_ReadFile },
    { "CloseHandle", k32_CloseHandle },
    { "GetFileSize", k32_GetFileSize },
    { "SetFilePointer", k32_SetFilePointer },
};

static void *k32_lookup(const char *nm) {
    for (unsigned i = 0; i < sizeof(g_k32) / sizeof(g_k32[0]); i++) {
        if (name_eq(nm, g_k32[i].nm)) {
            return (void *)g_k32[i].fn;
        }
    }
    return 0;
}

static int load_image(const unsigned char *f, int len, int force_shift) {
    p("[mono] 样本 "); pdec(len); p(" 字节\n");

    /* ---------- 一、头 ---------- */
    if (len < 0x40 || f[0] != 'M' || f[1] != 'Z') {
        p("[mono] 不是 MZ\n");
        return 1;
    }
    unsigned lfanew = rd32(f + 0x3C);
    if (lfanew + 24 > (unsigned)len) {
        p("[mono] e_lfanew 越界\n");
        return 2;
    }
    if (f[lfanew] != 'P' || f[lfanew + 1] != 'E' || f[lfanew + 2] || f[lfanew + 3]) {
        p("[mono] 没有 PE 签名\n");
        return 3;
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
        return 4;
    }
    unsigned magic = rd16(opt);
    if (magic != 0x20B) {
        p("[mono] 不是 PE32+（magic "); phex(magic); p("），这一版只认 64 位\n");
        return 5;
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
        return 6;
    }
    if ((salign & 0xFFF) || (size_image & 0xFFF) || size_image == 0) {
        p("[mono] 对齐不是页粒度，这一版只认 4 KiB 对齐\n");
        return 6;
    }

    /* ---------- 二、段表 ---------- */
    const unsigned char *sec = opt + optsz;
    if ((unsigned)(sec - f) + nsec * 40 > (unsigned)len) {
        p("[mono] 段表越界\n");
        return 7;
    }
    unsigned *sva = g_sva, *svs = g_svs, *srs = g_srs, *srp = g_srp;
    g_nsec = nsec;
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
            return 8;
        }
        if (entry >= sva[i] && entry < sva[i] + (svs[i] ? svs[i] : srs[i])) {
            code_ok = 1;
        }
    }
    if (!code_ok) {
        p("[mono] 入口不在任何段里\n");
        return 9;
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
            return 11;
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
        return 11;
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
    p("[mono] 段体拷完 "); pdec((long)copied); p(" 字节，其余按零\n");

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
            return 12;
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
                    return 13;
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

    /* ---------- 四点半、导入表 ---------- */
    g_image_base = (unsigned long long)actual;   /* GetModuleHandleA 就回这个 */
    g_heap_used = 0;
    unsigned imp_rva = rd32(opt + 112 + 1 * 8);
    unsigned imp_sz = rd32(opt + 112 + 1 * 8 + 4);
    unsigned imp_cnt = 0;
    if (imp_rva && imp_sz) {
        int ok = 0;
        unsigned doff = rva2off(imp_rva, &ok);
        if (!ok) {
            p("[mono] 导入目录找不到位置\n");
            return 14;
        }
        for (unsigned di = 0;; di++) {
            const unsigned char *d = f + doff + di * 20;
            if (doff + di * 20 + 20 > (unsigned)len) {
                p("[mono] 导入描述符越界\n");
                return 14;
            }
            unsigned ilt_rva = rd32(d), name_rva = rd32(d + 12), iat_rva = rd32(d + 16);
            if (!ilt_rva && !name_rva && !iat_rva) {
                break;
            }
            if (!ilt_rva) {
                ilt_rva = iat_rva;
            }
            int ok2 = 0;
            unsigned noff = rva2off(name_rva, &ok2);
            if (!ok2) {
                p("[mono] DLL 名越界\n");
                return 15;
            }
            p("[mono] 导入 "); p((const char *)(f + noff)); p("\n");
            int ok3 = 0;
            unsigned loff = rva2off(ilt_rva, &ok3);
            if (!ok3) {
                p("[mono] ILT 越界\n");
                return 15;
            }
            unsigned slot = iat_rva ? iat_rva : ilt_rva;
            for (unsigned k = 0;; k++) {
                unsigned long long ent = rd64(f + loff + k * 8);
                if (!ent) {
                    break;
                }
                if (ent & 0x8000000000000000ull) {
                    p("[mono] 按序号导入这一版不做\n");
                    return 16;
                }
                int ok4 = 0;
                unsigned hoff = rva2off((unsigned)ent, &ok4);
                if (!ok4) {
                    p("[mono] 导入名越界\n");
                    return 15;
                }
                const char *nm = (const char *)(f + hoff + 2);   /* 跳过 2 字节 hint */
                void *fn = k32_lookup(nm);
                p("[mono]   "); p(nm); p(" -> ");
                if (!fn) {
                    p("没有对应的桩\n");
                    return 17;
                }
                phex((unsigned long long)fn); p("\n");
                *(unsigned long long *)(actual + slot + k * 8) = (unsigned long long)fn;
                p("[mono]     IAT 槽 "); phex((unsigned long long)(actual + slot + k * 8));
                p(" = "); phex((unsigned long long)fn); p("\n");
                imp_cnt++;
            }
        }
        p("[mono] 导入 "); pdec((long)imp_cnt); p(" 项，已全部写进 IAT\n");
    } else {
        p("[mono] 没有导入表（纯 QK 样本）\n");
    }

    /* ---------- 五、跳进去 ---------- */
    unsigned long long ep = actual + entry;
    p("[mono] 跳到入口 "); phex(ep); p("\n");
    int (*entry_fn)(void) = (int (*)(void))ep;
    int rc = entry_fn();
    p("[mono] 入口返回 "); pdec((long)rc);
    p("，镜像 "); pdec((long)size_image); p(" 字节这就还掉\n");
    sys_munmap((void *)actual, (unsigned long)size_image);
    return 0;
}

int main(int argc, char **argv) {
    /* 把 argv 拼成一行 Windows 风格的命令行，PE 里的 GetCommandLineA 就回这个 */
    int o = 0;
    for (int i = 0; i < argc && o < 180; i++) {
        if (i) {
            g_cmdline[o++] = ' ';
        }
        for (int k = 0; argv[i][k] && o < 180; k++) {
            g_cmdline[o++] = argv[i][k];
        }
    }
    g_cmdline[o] = 0;
    if (o) {
        p("[mono] 命令行 ");
        p(g_cmdline);
        p("\n");
    }

    p("[mono] === 第一轮：不占位，首选基址应当拿得到 ===\n");
    int r1 = load_image(g_pe_sample, g_pe_sample_len, 0);
    if (r1) {
        p("[mono] 第一轮失败，码 "); pdec((long)r1); p("\n");
        return r1;
    }
    p("[mono] === 第二轮：真 PE（clang + lld-link）＋先占一页逼出偏差 ===\n");
    int r2 = load_image(g_win_pe, g_win_pe_len, 1);
    if (r2) {
        p("[mono] 第二轮失败，码 "); pdec((long)r2); p("\n");
        return r2;
    }
    p("[mono] 两轮都通过：偏差为零与偏差不为零两条路都跑到入口；下一版接导入表\n");
    return 0;
}
