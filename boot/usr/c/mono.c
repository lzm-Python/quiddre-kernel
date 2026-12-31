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
 * 仍然不做的：TLS 回调、异常表（SEH）、user32/gdi32、DLL 依赖递归。
 */
#include "libc.h"

extern const unsigned char g_pe_sample[];
extern const int g_pe_sample_len;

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

long qk_k32_write_file(long h, const void *buf, long n, long *written) {
    if (n < 0) {
        n = 0;
    }
    long rc = sys_write((int)h, buf, (size_t)n);
    if (written) {
        *written = rc < 0 ? 0 : rc;
    }
    return rc < 0 ? 0 : 1;
}

long qk_k32_exit_process(long code) {
    sys_exit((int)code);
    return 0;
}

void k32_GetStdHandle(void);
void k32_WriteFile(void);
void k32_ExitProcess(void);

__asm__(
".text\n"
".globl k32_GetStdHandle\n"
".type k32_GetStdHandle,@function\n"
"k32_GetStdHandle:\n\t"
"movq %rcx, %rdi\n\t"
"jmp qk_k32_get_std_handle\n"
".globl k32_WriteFile\n"
".type k32_WriteFile,@function\n"
"k32_WriteFile:\n\t"
"movq %rcx, %rdi\n\t"
"movq %rdx, %rsi\n\t"
"movq %r8, %rdx\n\t"
"movq %r9, %rcx\n\t"
"jmp qk_k32_write_file\n"
".globl k32_ExitProcess\n"
".type k32_ExitProcess,@function\n"
"k32_ExitProcess:\n\t"
"movq %rcx, %rdi\n\t"
"jmp qk_k32_exit_process\n"
);

struct k32_ent {
    const char *nm;
    void (*fn)(void);
};

static const struct k32_ent g_k32[] = {
    { "GetStdHandle", k32_GetStdHandle },
    { "WriteFile", k32_WriteFile },
    { "ExitProcess", k32_ExitProcess },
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

int main(void) {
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
    p("[mono] 两轮都通过：偏差为零与偏差不为零两条路都跑到入口；下一版接导入表\n");
    return 0;
}
