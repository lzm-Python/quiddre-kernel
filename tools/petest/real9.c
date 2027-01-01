/* REAL9.EXE：一层不够，撤一串。
 *
 * 拿三个真函数搭一条真调用链：launcher 把栈切到自己备的假栈上（真栈有红区、
 * 又被编译器复用，摆不住东西），再逐层 call 下去。三层各 push 一个非易失寄存器、
 * 各 sub 一段栈。最里面那层在 mid 处把现场交给 RtlUnwindCtx，让它一路往外撤到
 * launcher 的帧底为止，最后跳进 launcher 的续点。
 *
 * 顺带考三样：层2 的 UNWIND_INFO 拆成链头 + 续段（UNW_FLAG_CHAININFO）；层3 存
 * 了一个 xmm6（UWOP_SAVE_XMM128）；再单独摆一个机器帧给 UWOP_PUSH_MACHFRAME。
 *
 * 判据：撤了三轮、Rsp 停在 launcher 帧底、三个非易失寄存器回到 launcher 涂的
 * 魔数、xmm6 回到 launcher 里的值。 */

extern void *__imp_WriteConsoleA;
extern void *__imp_GetStdHandle;
extern void *__imp_GetModuleHandleA;
extern void *__imp_RtlLookupFunctionEntry;
extern void *__imp_RtlVirtualUnwind;
extern void *__imp_RtlUnwindCtx;

typedef void *(__attribute__((ms_abi)) *fn_std)(int);
typedef int (__attribute__((ms_abi)) *fn_wc)(void *, const void *, unsigned, unsigned *, void *);
typedef void *(__attribute__((ms_abi)) *fn_mod)(const char *);
typedef void *(__attribute__((ms_abi)) *fn_lfe)(unsigned long long, unsigned long long *, void *);
typedef void *(__attribute__((ms_abi)) *fn_vu)(long, unsigned long long, unsigned long long,
                                               void *, unsigned long long *, void **,
                                               unsigned long long *, void *);
typedef void (__attribute__((ms_abi)) *fn_un)(unsigned long long *,
                                                  unsigned long long, unsigned long long);

#define CTX_RBX 0x90
#define CTX_RSP 0x98
#define CTX_RBP 0xa0
#define CTX_RSI 0xa8
#define CTX_RDI 0xb0
#define CTX_RIP 0xf8
#define CTX_XMM(n) (0x1a0 + (n) * 16)

#define OUTER_MAGIC 0x0a0a0a0a0a0a0a0aull   /* launcher 涂的，展开后该回到它 */
#define INNER_MAGIC 0x5a5a5a5a5a5a5a5aull   /* 层3 里涂的，撤完必须没影 */
#define XMM_GOOD 0x1234567890abcdefull
#define XMM_BAD 0xdeadbeefdeadbeefull

static char g_buf[1400];
static int g_len;
static void *g_hout;
static unsigned char g_ctx[1232] __attribute__((aligned(16)));

unsigned char g_stack[2048] __attribute__((aligned(16), used));   /* 三层调用链用的假栈 */
unsigned char g_stack2[512] __attribute__((aligned(16), used));   /* 机器帧用 */
unsigned long long g_fake_sp __attribute__((used));
unsigned long long g_home_sp __attribute__((used));
unsigned long long g_unwound_ip __attribute__((used));
unsigned long long g_layer3_mid;
unsigned long long g_l3_sp;
unsigned long long g_l3_bp;
unsigned long long g_resume_sp __attribute__((used));
unsigned long long g_rbx_seen __attribute__((used));
unsigned long long g_rsi_seen __attribute__((used));
unsigned long long g_rdi_seen __attribute__((used));
static unsigned long long g_after_sp;
unsigned char g_xmm_seen[16] __attribute__((aligned(16), used));

static void flush(void) {
    unsigned w = 0;
    ((fn_wc)__imp_WriteConsoleA)(g_hout, g_buf, (unsigned)g_len, &w, 0);
    g_len = 0;
}
static void pc(char c) { if (g_len < 1340) g_buf[g_len++] = c; }
static void ps(const char *s) { while (*s) pc(*s++); }
static void pd(unsigned long long v) {
    char t[24]; int n = 0;
    if (!v) { pc('0'); return; }
    while (v) { t[n++] = (char)('0' + (v % 10)); v /= 10; }
    while (n) pc(t[--n]);
}
static void px(unsigned long long v) {
    char t[24]; int n = 0;
    ps("0x");
    if (!v) { pc('0'); return; }
    while (v) { unsigned d = (unsigned)(v & 15); t[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10); v >>= 4; }
    while (n) pc(t[--n]);
}

/* 结论整块写：逐字符写会被别的进程的日志插进来，还会丢字节。 */
static char g_obuf[1200];
static unsigned g_oi;
static void oc(const char *t) { while (*t && g_oi < sizeof g_obuf - 64) g_obuf[g_oi++] = *t++; }
static void ocx(unsigned long long v)
{
    oc("0x");
    for (int k = 60; k >= 0; k -= 4) {
        int d = (int)((v >> k) & 0xf);
        if (g_oi < sizeof g_obuf - 8) g_obuf[g_oi++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
    }
}
static long wblk(long fd, const void *b, long n)
{
    register long rax __asm__("rax") = 1;
    __asm__ volatile("int $0x80" : "+a"(rax) : "D"(fd), "S"(b), "d"(n)
                     : "memory", "rcx", "r11");
    return rax;
}
static void oflush(void) { if (g_oi) wblk(1, g_obuf, (long)g_oi); g_oi = 0; }

static unsigned long long rd(unsigned o) { return *(unsigned long long *)(g_ctx + o); }
static void wr(unsigned o, unsigned long long v) { *(unsigned long long *)(g_ctx + o) = v; }

/* 三层，序言必须跟 mkpdata.py 的 QK_L1/QK_L2/QK_L3 一一对上：
 *   层1：push rbp / mov rsp,rbp / sub 0x10 / push rdi
 *   层2：push rbp / mov rsp,rbp / sub 0x30 / push rsi
 *   层3：push rbp / mov rsp,rbp / push rbx / sub 0x20 / 存 xmm6@0x10(rsp) */
__attribute__((naked, noinline, used, section(".qkfn3"))) void qk_layer1(void)
{
    __asm__(
        "push %rbp\n\t"
        "mov %rsp, %rbp\n\t"
        "sub $0x10, %rsp\n\t"
        "push %rdi\n\t"
        "call qk_layer2\n\t"
        "pop %rdi\n\t"
        "mov %rbp, %rsp\n\t"
        "pop %rbp\n\t"
        "ret\n\t");
}

__attribute__((naked, noinline, used, section(".qkfn4"))) void qk_layer2(void)
{
    __asm__(
        "push %rbp\n\t"
        "mov %rsp, %rbp\n\t"
        "sub $0x30, %rsp\n\t"
        "push %rsi\n\t"
        "call qk_layer3\n\t"
        "pop %rsi\n\t"
        "mov %rbp, %rsp\n\t"
        "pop %rbp\n\t"
        "ret\n\t");
}

void on_mid3(void);

__attribute__((naked, noinline, used, section(".qkfn5"))) void qk_layer3(void)
{
    __asm__(
        "push %rbp\n\t"
        "mov %rsp, %rbp\n\t"
        "push %rbx\n\t"
        "sub $0x20, %rsp\n\t"
        "movabs $0x1234567890abcdef, %rax\n\t"
        "movq %rax, %xmm6\n\t"
        "movups %xmm6, 0x10(%rsp)\n\t"
        ".globl qk_layer3_mid\n\t"
        "qk_layer3_mid:\n\t"
        "lea qk_layer3_mid(%rip), %rax\n\t"
        "mov %rax, g_layer3_mid(%rip)\n\t"
        "mov %rsp, g_l3_sp(%rip)\n\t"
        "mov %rbp, g_l3_bp(%rip)\n\t"
        "call on_mid3\n\t"
        "mov %rbp, %rsp\n\t"
        "pop %rbx\n\t"
        "mov %rbp, %rsp\n\t"
        "pop %rbp\n\t"
        "ret\n\t");
}

/* 机器帧：这条码只有在真异常帧上才会出现，样本里摆一个假的给解释器认。 */
__attribute__((naked, noinline, used, section(".qkfn6"))) void qk_trap(void)
{
    __asm__("ret\n\t");
}

__attribute__((naked, noinline, used, section(".qklnch"))) static void launcher(void)
{
    __asm__(
        "lea 1f(%rip), %rax\n\t"
        "mov %rax, g_unwound_ip(%rip)\n\t"
        "mov %rsp, g_home_sp(%rip)\n\t"
        "movabs $0x0a0a0a0a0a0a0a0a, %rbx\n\t"
        "movabs $0x0a0a0a0a0a0a0a0a, %rsi\n\t"
        "movabs $0x0a0a0a0a0a0a0a0a, %rdi\n\t"
        "movabs $0x1234567890abcdef, %rax\n\t"
        "movq %rax, %xmm6\n\t"
        "mov g_fake_sp(%rip), %rsp\n\t"
        "sub $8, %rsp\n\t"
        "call qk_layer1\n\t"
        "1:\n\t"
        "mov %rsp, g_resume_sp(%rip)\n\t"
        "mov %rbx, g_rbx_seen(%rip)\n\t"
        "mov %rsi, g_rsi_seen(%rip)\n\t"
        "mov %rdi, g_rdi_seen(%rip)\n\t"
        "movdqu %xmm6, g_xmm_seen(%rip)\n\t"
        "mov g_home_sp(%rip), %rsp\n\t"
        "call on_unwound\n\t"
        "ret\n\t");
}

void on_unwound(void);

void on_mid3(void)
{
    /* 到这已经在层3 帧里了：栈是假栈，摆的是真现场，不是猜的。 */
    /* 别在这里读 rsp/rbp：进了 C 函数，栈已经是 on_mid3 自己的了。
     * 层3 在 call 之前把真现场存进了 g_l3_sp / g_l3_bp。 */
    unsigned long long sp = g_l3_sp, bp = g_l3_bp;

    /* 把寄存器涂成另一组魔数：展开要真从栈上读，读回来的就不是它们 */
    __asm__ __volatile__(
        "movabs $0x5a5a5a5a5a5a5a5a, %%rbx\n\t"
        "movabs $0x5a5a5a5a5a5a5a5a, %%rsi\n\t"
        "movabs $0x5a5a5a5a5a5a5a5a, %%rdi\n\t"
        "movabs $0xdeadbeefdeadbeef, %%rax\n\t"
        "movq %%rax, %%xmm6\n\t" ::: "rax", "rbx", "rsi", "rdi", "xmm6");

    for (unsigned i = 0; i < 1232; i++) g_ctx[i] = 0;
    wr(CTX_RIP, g_layer3_mid);
    wr(CTX_RSP, sp);
    wr(CTX_RBP, bp);
    wr(CTX_RBX, INNER_MAGIC);
    wr(CTX_RSI, INNER_MAGIC);
    wr(CTX_RDI, INNER_MAGIC);

    ps("  层3 帧内：sp "); px(sp); ps(" rbp "); px(bp); ps("\n");
    ps("  以前摆好的 xmm6@rsp+0x10 = "); px(*(unsigned long long *)(sp + 0x10)); ps("\n");
    flush();

    /* 撤到 launcher 的帧底：它 call qk_layer1 之前 rsp = 假栈顶 - 8。 */
    ((fn_un)__imp_RtlUnwindCtx)((unsigned long long *)g_ctx, g_fake_sp - 8, g_unwound_ip);
    /* 不返回：撤干净之后直接跳进 launcher 的续点。 */
    for (;;) { }
}

void on_unwound(void)
{
    unsigned steps = *(unsigned *)(g_ctx + 0x30);
    unsigned long long xmm = *(unsigned long long *)g_xmm_seen;

    oc("  撤完落在 "); ocx(g_resume_sp);
    oc("（launcher 帧底 "); ocx(g_fake_sp - 8); oc("）\n");
    oc("  撤了几轮 "); ocx(steps);
    oc("，Rip 换成了 "); ocx(rd(CTX_RIP));
    oc("（续点 "); ocx(g_unwound_ip); oc("）\n");
    oc("  非易失寄存器 rbx "); ocx(g_rbx_seen);
    oc(" rsi "); ocx(g_rsi_seen);
    oc(" rdi "); ocx(g_rdi_seen); oc("\n");
    oc("  xmm6 回来 "); ocx(xmm); oc("\n");

    oc(g_resume_sp == g_fake_sp - 8 ? "  停在 launcher 帧底（对）\n"
                                    : "  没停在 launcher 帧底（错）\n");
    oc(steps == 3 ? "  撤了三轮，三层都过了一遍（对）\n"
                  : "  撤的轮数不对（错）\n");
    oc(rd(CTX_RIP) == g_unwound_ip ? "  Rip 换成 target_ip（对）\n"
                                   : "  Rip 没换成 target_ip（错）\n");
    oc((g_rbx_seen == OUTER_MAGIC && g_rsi_seen == OUTER_MAGIC && g_rdi_seen == OUTER_MAGIC)
           ? "  三个非易失寄存器回到 launcher 涂的值（对）\n"
           : "  三个非易失寄存器没回到 launcher 的值（错）\n");
    oc(xmm == XMM_GOOD ? "  xmm6 从栈上找回来了（对）\n"
                       : "  xmm6 没找回来（错）\n");
    oflush();
}

/* 机器帧：Rip/Cs/EFlags/Rsp/Ss 依次压在栈上，前面多一个错误码。 */
static void test_machframe(unsigned long long base, const char *tag)
{
    unsigned long long R = (unsigned long long)(g_stack2 + 256);
    unsigned long long *q;
    q = (unsigned long long *)(R + 0x00); *q = 0x80000003ull;          /* 错误码 */
    q = (unsigned long long *)(R + 0x08); *q = 0x1122334455667788ull;  /* Rip */
    q = (unsigned long long *)(R + 0x10); *q = 0x33ull;                /* Cs */
    q = (unsigned long long *)(R + 0x18); *q = 0x246ull;               /* RFlags */
    q = (unsigned long long *)(R + 0x20); *q = 0x1ff0000ull;           /* Rsp */
    q = (unsigned long long *)(R + 0x28); *q = 0x2bull;                /* Ss */

    unsigned long long ib = 0;
    unsigned *rf = (unsigned *)((fn_lfe)__imp_RtlLookupFunctionEntry)(
        (unsigned long long)qk_trap, &ib, 0);
    if (!rf) {
        ps("  "); ps(tag); ps("：机器帧那条查表回 0（错）\n");
        return;
    }

    for (unsigned i = 0; i < 1232; i++) g_ctx[i] = 0;
    wr(CTX_RSP, R);
    wr(CTX_RIP, (unsigned long long)qk_trap);

    void *hd = 0;
    unsigned long long ef = 0;
    ((fn_vu)__imp_RtlVirtualUnwind)(0, base, (unsigned long long)qk_trap, rf,
                                    (unsigned long long *)g_ctx, &hd, &ef, 0);

    unsigned eflags = *(unsigned *)(g_ctx + 0x44);
    unsigned short cs = *(unsigned short *)(g_ctx + 0x38);
    unsigned short ss = *(unsigned short *)(g_ctx + 0x42);
    oc("  机器帧撤完：Rip "); ocx(rd(CTX_RIP));
    oc(" Rsp "); ocx(rd(CTX_RSP)); oc(" EFlags "); ocx(eflags);
    oc(" Cs "); ocx(cs); oc(" Ss "); ocx(ss); oc("\n");
    oc((rd(CTX_RIP) == 0x1122334455667788ull && rd(CTX_RSP) == 0x1ff0000ull &&
        eflags == 0x246 && cs == 0x33 && ss == 0x2b)
           ? "  机器帧五样都从栈上取出来了（对）\n"
           : "  机器帧没取全（错）\n");
    oflush();
}

void entry(void) {
    g_hout = ((fn_std)__imp_GetStdHandle)(-11);
    unsigned long long base = (unsigned long long)((fn_mod)__imp_GetModuleHandleA)(0);
    g_fake_sp = ((unsigned long long)g_stack + sizeof g_stack) & ~15ull;

    ps("REAL9.EXE 撤一串帧\n");
    flush();

    test_machframe(base, "机器帧");

    launcher();
    g_after_sp = g_home_sp;

    ps("REAL9.EXE 收工\n");
    flush();
}
