/* mono.qe —— QK 0.3 的 MONO 兼容层
 *
 * 第一块（b148）只做"读懂"：DOS 头、PE 签名、COFF 头、PE32+ 可选头、段表。
 * 第二块（b149，本版）：真的把它装进地址空间并跳到入口——按段拷体、
 * 按 .reloc 做 DIR64 重定位、调用入口。样本自己用 int 0x80 写串口，再 ret 回来。
 *
 * 仍然不做的：导入表、TLS 回调、异常表、Win32 调用。样本刻意不带导入表，
 * 为的是先把"装载 + 重定位 + 执行"这条链走通，再去啃真程序。
 *
 * 注意：样本的机器码走 QK 的 int 0x80（rax=nr、rdi/rsi/rdx 三参），不是 Win32。
 * 它是"QK 里能跑的 PE"，离"Windows 程序"还差一层 API。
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
