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
 * 桩函数只有两个：WriteFile、ExitProcess。别的符号一律拒绝（宁可不跑，也不乱跳）。
 * 桩走"裸函数 + Windows 调用约定寄存器"：PE 传参在 rcx/rdx/r8，桩把 rdx/r8
 * 挪到 rsi/rdx，再把 rax 设成 QK 的 syscall 号，int 0x80。不可见的 ABI 转换全在这里。
 *
 * 仍然不做的：TLS 回调、异常表、资源、重定位以外的段属性、Win32 堆。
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

/* ---------- Win32 桩 ----------
 * PE 那边按 Windows x64 约定传参：rcx/rdx/r8/r9。桩是裸函数，第一件事就是把
 * 寄存器搬成 QK 的写法（rax=号，rdi/rsi/rdx），再 int 0x80。中间不碰栈，
 * 所以不会和 PE 的栈帧打架。
 *
 * b152 起，桩里的 syscall 号不再写死：从 g_*_nr 里读，那个值在装载时向内核的
 * 冻结表（abi_find）问出来。号要是被挪了，解析那一步就失败，不会静悄悄调到
 * 别的号上——b150 撞 88 号那次的教训。 */
static volatile int g_write_nr __attribute__((used)) = -1;
static volatile int g_exit_nr __attribute__((used)) = -1;

__attribute__((naked)) static long pe_writefile(void) {
    /* WriteFile(h, buf, n, written, ov): rcx=h rdx=buf r8=n
     * QK: write(fd, buf, n) = rdi fd、rsi buf、rdx n
     * 忽略 h 与 written——QK 只有标准输出一个去处。 */
    __asm__("mov g_write_nr(%rip), %eax\n\t"
            "mov %rdx, %rsi\n\t"
            "mov %r8, %rdx\n\t"
            "mov $1, %edi\n\t"
            "int $0x80\n\t"
            "ret");
}
__attribute__((naked)) static void pe_exitprocess(void) {
    /* ExitProcess(code): rcx=code。这一版固定按 0 退——QK 的 exit 只看 rdi。 */
    __asm__("mov g_exit_nr(%rip), %eax\n\t"
            "xor %edi, %edi\n\t"
            "int $0x80\n\t"
            "ret");
}

/* ---------- QK32 名字层 ----------
 * PE 导入表里的名字是 Win32 的，桩的形参布局也是 Win32 的；内核只认自己那套
 * syscall 名。这张表就是两者的接缝：一行一个 Win32 名 -> (QK 名, 桩, 号槽)。
 * 加一个新函数＝加一行，不用碰装载逻辑。 */
struct qk32_sym {
    const char *win;
    const char *qk;
    unsigned long long stub;
    volatile int *slot;
};

static const struct qk32_sym g_qk32[] = {
    {"WriteFile", "write", (unsigned long long)&pe_writefile, &g_write_nr},
    {"ExitProcess", "exit", (unsigned long long)&pe_exitprocess, &g_exit_nr},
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

    /* ---------- 五、导入表 ----------
     * 必须在重定位之后填：IAT 里要写的是桩函数的运行期地址，是绝对值，
     * 不参与 .reloc。真 Windows 加载器也是这个顺序。 */
    unsigned imp_rva = rd32(opt + 112 + 1 * 8);
    unsigned imp_sz = rd32(opt + 112 + 1 * 8 + 4);
    unsigned long imp_cnt = 0;
    if (imp_rva && imp_sz) {
        if (imp_rva + imp_sz > size_image) {
            p("[mono] 导入目录越界\n");
            return 14;
        }
        unsigned d = 0;
        for (;;) {
            if (d * 20 + 20 > imp_sz || d > 16) {
                p("[mono] 导入描述符没收尾\n");
                return 14;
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
                return 14;
            }
            p("：");
            if (oft + 8 > size_image || ft + 8 > size_image) {
                p("\n[mono] 导入槽越界\n");
                return 14;
            }
            for (unsigned k = 0;; k++) {
                unsigned long long e = *(unsigned long long *)(actual + oft + k * 8);
                if (!e) break;
                if (e & 0x8000000000000000ull) {
                    p("\n[mono] 这是序号导入，没有名字，这一版不认\n");
                    return 15;
                }
                char *fn = (char *)(actual + (unsigned)(e & 0x7FFFFFFF) + 2);
                unsigned long long stub = 0;
                volatile int *slot = 0;
                const char *qkname = 0;
                for (int t = 0; t < NQK32; t++) {
                    if (eqi(fn, g_qk32[t].win)) {
                        stub = g_qk32[t].stub;
                        slot = g_qk32[t].slot;
                        qkname = g_qk32[t].qk;
                        break;
                    }
                }
                if (!stub) {
                    p("\n[mono] 符号不认识："); p(fn);
                    p("（QK32 目前只有");
                    for (int t = 0; t < NQK32; t++) {
                        if (t) p("、");
                        p(g_qk32[t].win);
                    }
                    p("）\n");
                    return 15;
                }
                /* 问内核：这个名字现在是几号。号对不上就整份拒，绝不"凑合填一个"。 */
                long nr = sys_abi_find(qkname, sl(qkname));
                if (nr < 0) {
                    p("\n[mono] 内核不认 "); p(qkname);
                    p("（abi_find 回 "); pdec(nr); p("）\n");
                    return 15;
                }
                if (*slot >= 0 && *slot != (int)nr) {
                    p("\n[mono] 同一个符号对出两个号："); p(qkname);
                    p(" 先前 "); pdec(*slot); p("，这次 "); pdec(nr); p("\n");
                    return 15;
                }
                *slot = (int)nr;
                *(unsigned long long *)(actual + ft + k * 8) = stub;
                if (k) p("、");
                p(fn); p("="); p(qkname); p(" 号 "); pdec(nr);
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

    /* ---------- 六、跳进去 ---------- */
    unsigned long long ep = actual + entry;
    p("[mono] 跳到入口 "); phex(ep); p("\n");
    int (*entry_fn)(void) = (int (*)(void))ep;
    int rc = entry_fn();
    p("[mono] 入口返回 "); pdec((long)rc);
    p("，镜像 "); pdec((long)size_image); p(" 字节这就还掉\n");
    sys_munmap((void *)actual, (unsigned long)size_image);
    return 0;
}

static unsigned char g_mut[4096];

int main(void) {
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
    return 0;
}
