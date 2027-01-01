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
 * user32/gdi32、TLS 回调、SEH。b165 起 DLL 依赖递归装载、按名查导出、
 * LoadLibraryA/GetProcAddress/FreeLibrary 都通了，但"按序号导入"和
 * "转发导出"还没做。
 */
#include "libc.h"
#include "font8x16.h"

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

/* 读文件：返回字节数，负数表示失败（-4 文件不存在，-9 服务没起来）
 *
 * fsd 是异步的：偶尔会把上一条答复迟到，我们的请求和它的答复就会错位
 * （症状是请求 14 字节却收到 len=527，或者回一个 -4 说文件不存在）。
 * 回复只读、重发安全，所以这里做"发一次、验一次、不匹配就排空重发"，
 * 最多三次——比追着补协议字段便宜得多。 */
static int mono_fs_read(const char *path, unsigned off, unsigned want, void *buf, int cap) {
    if (mono_fs_svc() != 0) {
        return -9;
    }
    unsigned ask = want > (unsigned)cap ? (unsigned)cap : want;
    int last = -6;
    for (int attempt = 0; attempt < 3; attempt++) {
        mono_fs_drain();
        struct mono_fsreq q;
        unsigned char *qp = (unsigned char *)&q;
        for (unsigned i = 0; i < sizeof(q); i++) {
            qp[i] = 0;
        }
        q.op = 3;            /* FS_OP_READ */
        q.off = off;
        q.len = ask;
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
            last = -7;
            continue;
        }
        if (r.status < 0) {
            last = r.status;
            if (r.status == -4) {
                continue;   /* 也可能是迟到答复：排空再确认一次 */
            }
            continue;
        }
        unsigned got = r.len;
        if (got > ask) {          /* 超过自己请求的长度：这是错位的答复 */
            last = -6;
            continue;
        }
        if (got && mono_fs_wait(buf, (int)got) != 0) {
            last = -6;
            continue;
        }
        return (int)got;
    }
    return last;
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

/* ---------------- 模块表与 DLL 装载（b165） ----------------
 * MONO 里"已装载的模块"就一张小表：kernel32 是内建桩表（base 记 0x200，
 * 当 Win32 的 HMODULE 用），别的 DLL 从 QFS 卷上读、按段映射、修重定位、
 * 递归解析自己的导入表。加载深度最多 3 层，每层一份文件体缓冲——
 * 递归时外层还在按导入表读字节，共用一块缓冲会被内层覆盖。
 */
#define MONO_MOD_MAX 4
#define MONO_DLL_SLOTS 3
#define MONO_DLL_MAX (24 * 1024)
#define MONO_K32_HANDLE 0x200ULL

struct mono_mod {
    int used, builtin;
    char name[48];
    unsigned long long base;
    unsigned size;
};

static struct mono_mod g_mod[MONO_MOD_MAX];
static unsigned char g_dllbuf[MONO_DLL_SLOTS][MONO_DLL_MAX];
static int g_dll_depth;

static void *k32_lookup(const char *nm);      /* 下面才定义，先声明 */
static int mono_load_dll(const char *want);   /* 导入解析会递归用它 */

/* 把整个文件读进缓冲：fsd 单次上限 3000 字节，按偏移一段段要 */
static int mono_slurp(const char *path, unsigned char *buf, int cap) {
    unsigned off = 0;
    while (off < (unsigned)cap) {
        unsigned chunk = (unsigned)cap - off;
        if (chunk > MONO_HF_CHUNK) {
            chunk = MONO_HF_CHUNK;
        }
        int got = mono_fs_read(path, off, chunk, buf + off, (int)chunk);
        if (got < 0) {
            return got;
        }
        off += (unsigned)got;
        if ((unsigned)got < chunk) {
            break;
        }
    }
    return (int)off;
}

static int mono_mod_find(const char *nm) {
    for (int i = 0; i < MONO_MOD_MAX; i++) {
        if (g_mod[i].used && name_eq(g_mod[i].name, nm)) {
            return i;
        }
    }
    return -1;
}

static int mono_mod_add(const char *nm, unsigned long long base, unsigned size, int builtin) {
    for (int i = 0; i < MONO_MOD_MAX; i++) {
        if (!g_mod[i].used) {
            int k = 0;
            for (; nm[k] && k < 47; k++) {
                g_mod[i].name[k] = nm[k];
            }
            g_mod[i].name[k] = 0;
            g_mod[i].used = 1;
            g_mod[i].builtin = builtin;
            g_mod[i].base = base;
            g_mod[i].size = size;
            return i;
        }
    }
    return -1;
}

/* 在已映射进来的模块里按名字查导出：走 Export Directory，名字表全是 RVA */
static unsigned long long mono_export_lookup(unsigned long long base, const char *nm) {
    if (!base) {
        return 0;
    }
    const unsigned char *h = (const unsigned char *)base;
    if (rd16(h) != 0x5A4D) {
        return 0;
    }
    unsigned lf = rd32(h + 0x3c);
    const unsigned char *pe = h + lf;
    if (rd32(pe) != 0x4550) {
        return 0;
    }
    unsigned optsz = rd16(pe + 0x14);
    const unsigned char *opt = pe + 0x18;
    unsigned exp_rva = rd32(opt + 112);          /* 数据目录 0：导出 */
    if (!exp_rva) {
        return 0;
    }
    const unsigned char *ed = (const unsigned char *)(base + exp_rva);
    unsigned ncnt = rd32(ed + 24);
    unsigned names_rva = rd32(ed + 32);
    unsigned funcs_rva = rd32(ed + 28);
    unsigned ords_rva = rd32(ed + 36);
    for (unsigned i = 0; i < ncnt && i < 4096; i++) {
        unsigned nrva = rd32((const unsigned char *)(base + names_rva) + i * 4);
        const char *s = (const char *)(base + nrva);
        if (!name_eq(s, nm)) {
            continue;
        }
        unsigned ord = rd16((const unsigned char *)(base + ords_rva) + i * 2);
        unsigned frva = rd32((const unsigned char *)(base + funcs_rva) + ord * 4);
        if (!frva) {
            return 0;
        }
        if (frva & 0x80000000u) {   /* 转发导出：先不做，报 0 让上层报错 */
            return 0;
        }
        return base + frva;
    }
    return 0;
}

/* 解析一份映射好的镜像的导入表：kernel32 走内建桩表，其余 DLL 递归装载 */
static int mono_fix_imports(const unsigned char *f, int len, unsigned long long actual) {
    unsigned lf = rd32(f + 0x3c);
    const unsigned char *optp = f + lf + 0x18;   /* 文件头 0x18 字节后是可选头 */
    unsigned imp_rva = rd32(optp + 112 + 1 * 8);
    unsigned imp_sz = rd32(optp + 112 + 1 * 8 + 4);
    if (!imp_rva || !imp_sz) {
        return 0;
    }
    unsigned nsec = rd16(f + lf + 6);
    unsigned secs = lf + 0x18 + rd16(f + lf + 0x14);
    int ok = 0;
    unsigned doff = 0;
    for (unsigned i = 0; i < nsec; i++) {
        const unsigned char *sc = f + secs + i * 40;
        unsigned va = rd32(sc + 12), vs = rd32(sc + 8) ? rd32(sc + 8) : rd32(sc + 16);
        unsigned rp = rd32(sc + 20);
        if (imp_rva >= va && imp_rva < va + vs) {
            doff = rp + (imp_rva - va);
            ok = 1;
            break;
        }
    }
    if (!ok) {
        p("[mono] 导入目录找不到位置\n");
        return 14;
    }
    unsigned cnt = 0;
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
        unsigned noff = 0;
        for (unsigned i = 0; i < nsec; i++) {
            const unsigned char *sc = f + secs + i * 40;
            unsigned va = rd32(sc + 12), vs = rd32(sc + 8) ? rd32(sc + 8) : rd32(sc + 16);
            unsigned rp = rd32(sc + 20);
            if (name_rva >= va && name_rva < va + vs) {
                noff = rp + (name_rva - va);
                ok2 = 1;
                break;
            }
        }
        if (!ok2) {
            p("[mono] DLL 名越界\n");
            return 15;
        }
        const char *dllname = (const char *)(f + noff);
        p("[mono] 导入 "); p(dllname); p("\n");
        int ok3 = 0;
        unsigned loff = 0;
        for (unsigned i = 0; i < nsec; i++) {
            const unsigned char *sc = f + secs + i * 40;
            unsigned va = rd32(sc + 12), vs = rd32(sc + 8) ? rd32(sc + 8) : rd32(sc + 16);
            unsigned rp = rd32(sc + 20);
            if (ilt_rva >= va && ilt_rva < va + vs) {
                loff = rp + (ilt_rva - va);
                ok3 = 1;
                break;
            }
        }
        if (!ok3) {
            p("[mono] ILT 越界\n");
            return 15;
        }
        int is_k32 = name_eq(dllname, "kernel32.dll");
        int mi = -1;
        if (!is_k32) {
            mi = mono_load_dll(dllname);
            if (mi < 0) {
                p("[mono] DLL 装载失败："); p(dllname); p("\n");
                return 18;
            }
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
            unsigned hoff = 0;
            unsigned hrva = (unsigned)ent;
            for (unsigned i = 0; i < nsec; i++) {
                const unsigned char *sc = f + secs + i * 40;
                unsigned va = rd32(sc + 12), vs = rd32(sc + 8) ? rd32(sc + 8) : rd32(sc + 16);
                unsigned rp = rd32(sc + 20);
                if (hrva >= va && hrva < va + vs) {
                    hoff = rp + (hrva - va);
                    ok4 = 1;
                    break;
                }
            }
            if (!ok4) {
                p("[mono] 导入名越界\n");
                return 15;
            }
            const char *nm = (const char *)(f + hoff + 2);   /* 跳过 2 字节 hint */
            void *fn = 0;
            if (is_k32) {
                fn = k32_lookup(nm);
            } else {
                fn = (void *)(unsigned long)mono_export_lookup(g_mod[mi].base, nm);
            }
            p("[mono]   "); p(nm); p(" -> ");
            if (!fn) {
                p("没有对应的桩\n");
                return 17;
            }
            phex((unsigned long long)fn); p("\n");
            *(unsigned long long *)(actual + slot + k * 8) = (unsigned long long)fn;
            cnt++;
        }
    }
    p("[mono] 导入 "); pdec((long)cnt); p(" 项，已全部写进 IAT\n");
    return 0;
}

/* 装一个 DLL：读文件、映射、修重定位、解析它自己的导入、登记进模块表 */
static int mono_load_dll(const char *want) {
    int i = mono_mod_find(want);
    if (i >= 0) {
        return i;
    }
    if (name_eq(want, "kernel32.dll")) {
        return mono_mod_add(want, MONO_K32_HANDLE, 0, 1);
    }
    if (g_dll_depth >= MONO_DLL_SLOTS) {
        return -1;
    }
    unsigned char *buf = g_dllbuf[g_dll_depth];
    int n = mono_slurp(want, buf, MONO_DLL_MAX);
    if (n < 0) {
        return -1;
    }
    const unsigned char *f = buf;
    if (rd16(f) != 0x5A4D) {
        return -2;
    }
    unsigned lf = rd32(f + 0x3c);
    if (lf + 0x120 > (unsigned)n || rd32(f + lf) != 0x4550) {
        return -2;
    }
    const unsigned char *pe = f + lf;
    unsigned nsec = rd16(pe + 6);
    unsigned optsz = rd16(pe + 0x14);
    const unsigned char *opt = pe + 0x18;
    if (rd16(opt) != 0x20B) {          /* 只收 PE32+，DLL 也一样 */
        return -2;
    }
    unsigned size_image = rd32(opt + 56);
    unsigned long long pref = rd64(opt + 24);
    p("[mono] 装 DLL "); p(want);
    p("，段 "); pdec((long)nsec);
    p("，映 "); pdec((long)size_image); p(" 字节\n");
    /* 不试怎么"恰好落在首选地址"：高位 VA（0x180000000 这一档）map_at 会回
     * 成功但落不了页，读出来全是零。DLL 一律走匿名映射，靠 .reloc 修地址。 */
    void *img = sys_mmap((unsigned long)size_image, 7);
    if (!img) {
        return -3;
    }
    unsigned long long actual = (unsigned long long)img;
    long long delta = (long long)(actual - pref);
    unsigned secs = (unsigned)(pe + 0x18 + optsz - f);
    /* 头部（含 MZ/PE/导出目录指针）不属于任何段，得单独拷到基址——
     * 少了这一步，运行时按基址读 MZ 全是零，导出表也就查不到。 */
    unsigned hdrs = rd32(opt + 60);
    if (hdrs > (unsigned)n) {
        hdrs = (unsigned)n;
    }
    if (hdrs > size_image) {
        hdrs = size_image;
    }
    for (unsigned k = 0; k < hdrs; k++) {
        ((unsigned char *)actual)[k] = f[k];
    }
    for (unsigned i = 0; i < nsec; i++) {
        const unsigned char *sc = f + secs + i * 40;
        unsigned vs = rd32(sc + 8), va = rd32(sc + 12), raw = rd32(sc + 16), rp = rd32(sc + 20);
        unsigned ncp = raw;
        if (ncp > vs && vs) {
            ncp = vs;
        }
        if (va + ncp > size_image) {
            ncp = size_image > va ? size_image - va : 0;
        }
        if (rp + ncp > (unsigned)n) {
            ncp = (unsigned)n > rp ? (unsigned)n - rp : 0;
        }
        unsigned char *dst = (unsigned char *)(actual + va);
        for (unsigned k = 0; k < ncp; k++) {
            dst[k] = f[rp + k];
        }
    }
    /* 重定位：搬过家就得按偏差修 DIR64 */
    unsigned rel_rva = rd32(opt + 112 + 5 * 8);
    unsigned rel_sz = rd32(opt + 112 + 5 * 8 + 4);
    if (delta && rel_rva && rel_sz) {
        unsigned off = 0;
        for (unsigned i = 0; i < nsec; i++) {
            const unsigned char *sc = f + secs + i * 40;
            unsigned vs = rd32(sc + 8), va = rd32(sc + 12), rp = rd32(sc + 20);
            if (rel_rva >= va && rel_rva < va + (vs ? vs : rd32(sc + 16))) {
                off = rp + (rel_rva - va);
                break;
            }
        }
        if (off && off + rel_sz <= (unsigned)n) {
            const unsigned char *rb = f + off;
            unsigned pos = 0;
            while (pos + 8 <= rel_sz) {
                unsigned page = rd32(rb + pos);
                unsigned blk = rd32(rb + pos + 4);
                if (blk < 8 || pos + blk > rel_sz) {
                    break;
                }
                unsigned m = (blk - 8) / 2;
                for (unsigned k = 0; k < m; k++) {
                    unsigned ent = rd16(rb + pos + 8 + k * 2);
                    if ((ent >> 12) != 10) {
                        continue;   /* DLL 里非 DIR64 的条目先跳，后续再收紧 */
                    }
                    unsigned long long *slotp =
                        (unsigned long long *)(actual + page + (ent & 0xFFF));
                    *slotp = (unsigned long long)((long long)*slotp + delta);
                }
                pos += blk;
            }
        }
    }
    int mi = mono_mod_add(want, actual, size_image, 0);
    if (mi < 0) {
        return -1;
    }
    g_dll_depth++;                 /* 下面的递归会用下一层文件缓冲 */
    int rc = mono_fix_imports(f, n, actual);
    g_dll_depth--;
    if (rc != 0) {
        g_mod[mi].used = 0;
        return -1;
    }
    p("[mono] DLL 就位："); p(want);
    p(" 基址 "); phex(actual); p("\n");
    return mi;
}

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
    if (!name) {
        return (long)g_image_base;          /* NULL：要的是主程序自己 */
    }
    int mi = mono_mod_find((const char *)(unsigned long)name);
    if (mi < 0) {
        g_last_error = 126;                 /* ERROR_MOD_NOT_FOUND */
        return 0;
    }
    return (long)g_mod[mi].base;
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

long qk_k32_load_library(long name) {
    if (!name) {
        g_last_error = 87;
        return 0;
    }
    int mi = mono_load_dll((const char *)(unsigned long)name);
    if (mi < 0) {
        g_last_error = 126;   /* ERROR_MOD_NOT_FOUND */
        return 0;
    }
    return (long)g_mod[mi].base;
}

long qk_k32_get_proc_address(long hmod, long name) {
    if (!name) {
        g_last_error = 87;
        return 0;
    }
    const char *nm = (const char *)(unsigned long)name;
    if ((unsigned long long)hmod == MONO_K32_HANDLE) {
        void *fn = k32_lookup(nm);
        if (fn) {
            return (long)(unsigned long)fn;
        }
        g_last_error = 127;   /* ERROR_PROC_NOT_FOUND */
        return 0;
    }
    unsigned long long va = mono_export_lookup((unsigned long long)hmod, nm);
    if (!va) {
        g_last_error = 127;
        return 0;
    }
    return (long)va;
}

long qk_k32_free_library(long hmod) {
    (void)hmod;
    return 1;   /* 卸载不做：镜像留着，重复 LoadLibrary 直接命中模块表 */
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


/* ---------------- user32 第一步：MessageBoxA（b166） ----------------
 * 屏幕归 dsk.qe，MONO 不能直接画帧缓冲。走内核给 ring3 的"画布"：
 * sys_surface(w,h) 把一块像素内存映射到 0x7000000，我们往里面写像素；
 * dsk 那侧已经有一条现成的"画布浮层"通道（sys 87 surface_grab），
 * 会把活着的画布整块抄出来贴成桌面上的卡片。所以一个控制台 PE 调
 * MessageBoxA，用户是真的能在桌面上看到一扇窗。
 *
 * 这一版只画、不接鼠标：没有输入通道（dsk 独占 kbdsvc/moused），
 * 所以停几秒就回 IDOK。消息循环留给下一步。
 */
#define MONO_SURF_VA 0x7000000u
#define MONO_SURF_W 420
#define MONO_SURF_H 220

static unsigned *g_surf;
static int g_surf_ok;
static int g_btn_x, g_btn_y, g_btn_w, g_btn_h;   /* OK 按钮在画布里的位置 */

static int mono_surface(int w, int h) {
    if (g_surf_ok) {
        return 0;
    }
    long r = sys_surface(w, h);
    if (r != 0) {
        p("[mono] 要画布失败，码 "); pdec(r); p("\n");
        return (int)r;
    }
    g_surf = (unsigned *)MONO_SURF_VA;
    g_surf_ok = 1;
    return 0;
}

static unsigned *surf_row(int y) {
    return g_surf + (unsigned long)(unsigned)MONO_SURF_W * (unsigned)y;
}

static void sfill(int x, int y, int w, int h, unsigned c) {
    if (x < 0) { w += x; x = 0; }
    if (y < 0) { h += y; y = 0; }
    if (x + w > MONO_SURF_W) { w = MONO_SURF_W - x; }
    if (y + h > MONO_SURF_H) { h = MONO_SURF_H - y; }
    if (w <= 0 || h <= 0) {
        return;
    }
    for (int j = 0; j < h; j++) {
        unsigned *row = surf_row(y + j);
        for (int i = 0; i < w; i++) {
            row[x + i] = c;
        }
    }
}

static void sborder(int x, int y, int w, int h, unsigned c) {
    sfill(x, y, w, 1, c);
    sfill(x, y + h - 1, w, 1, c);
    sfill(x, y, 1, h, c);
    sfill(x + w - 1, y, 1, h, c);
}

/* 只画 ASCII：字模是 dsk 用的同一套 8x16，中文等以后接 cjk16 */
static void stext(int x, int y, const char *s, unsigned fg) {
    for (int k = 0; s[k] && x + FONT_W <= MONO_SURF_W; k++, x += FONT_W) {
        unsigned cp = (unsigned char)s[k];
        if (cp < FONT_FIRST || cp > FONT_LAST) {
            cp = '?';
        }
        const unsigned char *g = font8x16[cp - FONT_FIRST];
        for (int j = 0; j < FONT_H; j++) {
            if (y + j < 0 || y + j >= MONO_SURF_H) {
                continue;
            }
            unsigned *row = surf_row(y + j);
            unsigned char bits = g[j];
            for (int i = 0; i < FONT_W; i++) {
                if (bits & (0x80 >> i)) {
                    int xx = x + i;
                    if (xx >= 0 && xx < MONO_SURF_W) {
                        row[xx] = fg;
                    }
                }
            }
        }
    }
}

static int stext_len(const char *s) {
    int n = 0;
    while (s && s[n]) {
        n++;
    }
    return n;
}

/* 画一扇 Win32 味道的模态框：标题条 + 正文（自动折行）+ OK 按钮 */
static void mono_draw_msgbox(const char *text, const char *caption) {
    const unsigned bg = 0xF5F6F8, bar = 0x2F6FE0, ink = 0x1F2430, line = 0xD8DCE6;
    const unsigned btn = 0xDCE6F8;
    sfill(0, 0, MONO_SURF_W, MONO_SURF_H, bg);
    sfill(0, 0, MONO_SURF_W, 30, bar);
    stext(12, 7, caption ? caption : "MONO", 0xFFFFFF);
    /* 右上角一个"关闭点"，纯装饰 */
    sfill(MONO_SURF_W - 22, 11, 8, 8, 0xFFFFFF);
    sfill(0, 30, MONO_SURF_W, 1, line);
    sborder(0, 0, MONO_SURF_W, MONO_SURF_H, line);

    int per = (MONO_SURF_W - 32) / FONT_W;      /* 一行能放几个字符 */
    if (per < 8) {
        per = 8;
    }
    int x = 16, y = 46;
    int n = stext_len(text);
    char buf[128];
    for (int i = 0; i < n && y + FONT_H < MONO_SURF_H - 60;) {
        int m = 0;
        int last_space = -1;
        while (i < n && m < per && m < (int)sizeof(buf) - 1) {
            char c = text[i];
            if (c == '\n') {
                i++;
                break;
            }
            buf[m++] = c;
            if (c == ' ') {
                last_space = m - 1;
            }
            i++;
        }
        if (i < n && m >= per && last_space > 0) {   /* 尽量在空格处折 */
            i -= (m - last_space - 1);
            m = last_space + 1;
        }
        buf[m] = 0;
        stext(x, y, buf, ink);
        y += FONT_H + 4;
    }

    int bw = 90, bh = 30;
    int bx = MONO_SURF_W - bw - 18, by = MONO_SURF_H - bh - 16;
    g_btn_x = bx;
    g_btn_y = by;
    g_btn_w = bw;
    g_btn_h = bh;
    sfill(bx, by, bw, bh, btn);
    sborder(bx, by, bw, bh, bar);
    stext(bx + (bw - 2 * FONT_W) / 2, by + 7, "OK", bar);
    sfill(MONO_SURF_W - 1, 0, 1, MONO_SURF_H, line);
}

static int mono_msgbox(const char *text, const char *caption) {
    if (mono_surface(MONO_SURF_W, MONO_SURF_H) != 0) {
        return 0;
    }
    mono_draw_msgbox(text, caption);
    p("[mono] MessageBox 画到画布 0x7000000，正文 ");
    pdec((long)stext_len(text));
    p(" 字节，桌面会把它贴成卡片\n");
    /* b167：点击通路。dsk 独占鼠标，但点在画布卡片上时它会把这一下按
       转发给画布属主（90 号），我们在这里取（91 号）。落在 OK 按钮上
       就按下态重画一下再回 IDOK；没人点就 15 秒超时，别把程序挂死。 */
    p("[mono] MessageBox 在等点击（OK 在画布 ");
    pdec(g_btn_x);
    p(",");
    pdec(g_btn_y);
    p(" ");
    pdec(g_btn_w);
    p("x");
    pdec(g_btn_h);
    p("）\n");
    int ev[12];
    for (int t = 0; t < 1500; t++) {
        long n = sys_surface_events(ev, 4);
        for (int i = 0; i < n; i++) {
            int ex = ev[i * 3 + 0], ey = ev[i * 3 + 1], ek = ev[i * 3 + 2];
            p("[mono] MessageBox 收到事件 kind=");
            pdec(ek);
            p(" 画布坐标 ");
            pdec(ex);
            p(",");
            pdec(ey);
            p("\n");
            if (ek == 1 && ex >= g_btn_x && ex < g_btn_x + g_btn_w &&
                ey >= g_btn_y && ey < g_btn_y + g_btn_h) {
                sfill(g_btn_x, g_btn_y, g_btn_w, g_btn_h, 0xB9CDF2);
                sborder(g_btn_x, g_btn_y, g_btn_w, g_btn_h, 0x2F6FE0);
                stext(g_btn_x + (g_btn_w - 2 * FONT_W) / 2, g_btn_y + 7, "OK", 0x1F2430);
                p("[mono] MessageBox 点到确定，回 IDOK\n");
                return 1;
            }
        }
        sys_sleep(10);
    }
    p("[mono] MessageBox 超时（没人点确定），回 IDOK\n");
    return 1;             /* IDOK */
}

long qk_k32_message_box(long hwnd, long text, long caption, long type) {
    (void)hwnd; (void)type;
    return (long)mono_msgbox((const char *)(unsigned long)text,
                             (const char *)(unsigned long)caption);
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
void k32_LoadLibraryA(void);
void k32_GetProcAddress(void);
void k32_FreeLibrary(void);
void k32_MessageBoxA(void);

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

".globl k32_MessageBoxA\n"
".type k32_MessageBoxA,@function\n"
"k32_MessageBoxA:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"movq %rdx, %rsi\n\t"
"movq %r8, %rdx\n\t"
"movq %r9, %rcx\n\t"
"call qk_k32_message_box\n\t"
"K32_LEAVE\n"

".globl k32_LoadLibraryA\n"
".type k32_LoadLibraryA,@function\n"
"k32_LoadLibraryA:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"call qk_k32_load_library\n\t"
"K32_LEAVE\n"

".globl k32_GetProcAddress\n"
".type k32_GetProcAddress,@function\n"
"k32_GetProcAddress:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"movq %rdx, %rsi\n\t"
"call qk_k32_get_proc_address\n\t"
"K32_LEAVE\n"

".globl k32_FreeLibrary\n"
".type k32_FreeLibrary,@function\n"
"k32_FreeLibrary:\n\t"
"K32_ENTER\n\t"
"movq %rcx, %rdi\n\t"
"call qk_k32_free_library\n\t"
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
    { "LoadLibraryA", k32_LoadLibraryA },
    { "GetProcAddress", k32_GetProcAddress },
    { "FreeLibrary", k32_FreeLibrary },
    { "MessageBoxA", k32_MessageBoxA },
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
    g_image_base = (unsigned long long)actual;   /* GetModuleHandleA(NULL) 就回这个 */
    g_heap_used = 0;
    {
        int irc = mono_fix_imports(f, len, actual);
        if (irc != 0) {
            return irc;
        }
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
