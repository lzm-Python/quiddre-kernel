/* mono.qe —— QK 0.3 的 MONO 兼容层第一块：PE 解析器
 *
 * 这一版只做"读懂"：DOS 头、PE 签名、COFF 头、PE32+ 可选头、段表，
 * 全部按文件里的原始偏移读，不假设对齐。读懂了才有资格谈加载与 API。
 *
 * 不做的：导入表、重定位、TLS 回调、异常表、Win32 调用。这些要一层层来，
 * 一年内能把 kernel32 里 CreateFileW/ReadFile/WriteFile/VirtualAlloc 这四类
 * 跑通就算合格，整本 Win32 不现实。
 *
 * 样本是内嵌的最小 PE32+（mono_sample.c），故意不带导入表：
 * 先验证解析器对"合法但极简"的东西不误判，再去啃真程序。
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

int main(void) {
    const unsigned char *f = g_pe_sample;
    int len = g_pe_sample_len;
    p("[mono] 样本 "); pdec(len); p(" 字节\n");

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

    const unsigned char *sec = opt + optsz;
    if ((unsigned)(sec - f) + nsec * 40 > (unsigned)len) {
        p("[mono] 段表越界\n");
        return 6;
    }
    unsigned code_rva = 0, code_size = 0;
    for (unsigned i = 0; i < nsec; i++) {
        const unsigned char *s = sec + i * 40;
        char name[9];
        for (int k = 0; k < 8; k++) name[k] = (char)(s[k] ? s[k] : 0);
        name[8] = 0;
        unsigned vsize = rd32(s + 8), va = rd32(s + 12);
        unsigned rsize = rd32(s + 16), rptr = rd32(s + 20);
        unsigned sc = rd32(s + 36);
        p("[mono] 段 "); p(name);
        p(" va "); phex(va);
        p(" vsize "); pdec((long)vsize);
        p(" raw "); pdec((long)rsize);
        p(" at "); phex(rptr);
        p(" 特征 "); phex(sc); p("\n");
        if (entry >= va && entry < va + (vsize ? vsize : rsize)) {
            code_rva = va;
            code_size = rsize;
        }
        if (rptr + rsize > (unsigned)len) {
            p("[mono] 段体越界\n");
            return 7;
        }
    }
    if (!code_rva) {
        p("[mono] 入口不在任何段里\n");
        return 8;
    }
    p("[mono] 入口落在段 va "); phex(code_rva);
    p("（段体 "); pdec((long)code_size); p(" 字节）\n");
    p("[mono] 解析通过：这一版只读懂，不执行；下一版接导入表与重定位\n");
    return 0;
}
