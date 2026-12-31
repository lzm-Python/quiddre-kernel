/* abi_harness.c —— 在 Linux 上按 mono 的规则把 hello.exe 装起来跑的对照台
 *
 * 为什么要有它：MONO 的桩层是"Win64 调用约定 ↔ QK 的 SysV 口径"的翻译，一旦
 * 参数宽度写错（比如 WriteFile 的 LPDWORD 写成 8 字节），崩在 QK 里只能看到
 * "rip=0"，没法定位。把同一个 PE、同一份桩代码搬到宿主上跑，一次就能复现，
 * 顺手还能用 ptrace 单步看到底是哪条 ret 跳飞的。
 *
 * 用法：clang -O1 -o abi_harness abi_harness.c && ./abi_harness <hello.exe>
 *      （桩里 sys_write 换成 write(2)，其余逻辑与 boot/usr/c/mono.c 保持一致）
 */
#define _GNU_SOURCE
/* 在 Linux 上把 hello.exe 按 mono 的规则装起来跑，专查 ABI 那层。
 * 桩用与 mono.c 一模一样的 asm 包装，只把 sys_write 换成 write(2)。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <signal.h>
#include <ucontext.h>
#include <sys/mman.h>

static unsigned long IMG = 0x40000000ul;

long qk_k32_get_std_handle(long which) { (void)which; return 1; }
long qk_k32_write_file(long h, const void *buf, long n, unsigned *written) {
    long rc = write((int)h, buf, (size_t)n);
    if (written) *written = rc < 0 ? 0u : (unsigned)rc;
    return rc < 0 ? 0 : 1;
}
long qk_k32_exit_process(long code) { exit((int)code); }
long qk_k32_get_process_heap(long u) { (void)u; return 1; }
char arena[256 * 1024];
unsigned used;
long qk_k32_heap_alloc(long heap, long flags, long size) {
    (void)heap; (void)flags;
    unsigned need = ((unsigned)size + 15u) & ~15u;
    unsigned long long r = (unsigned long long)(unsigned long)arena + used;
    used += need;
    return (long)r;
}
long qk_k32_heap_free(long h, long f, long p) { (void)h; (void)f; (void)p; return 1; }
long qk_k32_get_module_handle(long n) { (void)n; return (long)IMG; }
char cmd[] = "mono.exe";
long qk_k32_get_command_line(void) { return (long)(unsigned long)cmd; }
long qk_k32_get_last_error(long u) { (void)u; return 0; }
long qk_k32_set_last_error(long c) { (void)c; return 0; }

void k32_GetStdHandle(void); void k32_WriteFile(void); void k32_ExitProcess(void);
void k32_GetProcessHeap(void); void k32_HeapAlloc(void); void k32_HeapFree(void);
void k32_GetModuleHandleA(void); void k32_GetCommandLineA(void);

__asm__(
".text\n"
".macro K32_ENTER\n\tpushq %rdi\n\tpushq %rsi\n\tpushq %rbx\n.endm\n"
".macro K32_LEAVE\n\tpopq %rbx\n\tpopq %rsi\n\tpopq %rdi\n\tret\n.endm\n"
".globl k32_GetStdHandle\n""k32_GetStdHandle:\n\tK32_ENTER\n\tmovq %rcx, %rdi\n\tcall qk_k32_get_std_handle\n\tK32_LEAVE\n"
".globl k32_WriteFile\n""k32_WriteFile:\n\tK32_ENTER\n\tmovq %rcx, %rdi\n\tmovq %rdx, %rsi\n\tmovq %r8, %rdx\n\tmovq %r9, %rcx\n\tcall qk_k32_write_file\n\tK32_LEAVE\n"
".globl k32_ExitProcess\n""k32_ExitProcess:\n\tK32_ENTER\n\tmovq %rcx, %rdi\n\tcall qk_k32_exit_process\n\tK32_LEAVE\n"
".globl k32_GetProcessHeap\n""k32_GetProcessHeap:\n\tK32_ENTER\n\txorl %edi, %edi\n\tcall qk_k32_get_process_heap\n\tK32_LEAVE\n"
".globl k32_HeapAlloc\n""k32_HeapAlloc:\n\tK32_ENTER\n\tmovq %rcx, %rdi\n\tmovq %rdx, %rsi\n\tmovq %r8, %rdx\n\tcall qk_k32_heap_alloc\n\tK32_LEAVE\n"
".globl k32_HeapFree\n""k32_HeapFree:\n\tK32_ENTER\n\tmovq %rcx, %rdi\n\tmovq %rdx, %rsi\n\tmovq %r8, %rdx\n\tcall qk_k32_heap_free\n\tK32_LEAVE\n"
".globl k32_GetModuleHandleA\n""k32_GetModuleHandleA:\n\tK32_ENTER\n\tmovq %rcx, %rdi\n\tcall qk_k32_get_module_handle\n\tK32_LEAVE\n"
".globl k32_GetCommandLineA\n""k32_GetCommandLineA:\n\tK32_ENTER\n\tcall qk_k32_get_command_line\n\tK32_LEAVE\n"
);

static unsigned rd32(const unsigned char *p){return (unsigned)p[0]|((unsigned)p[1]<<8)|((unsigned)p[2]<<16)|((unsigned)p[3]<<24);}
static unsigned rd16(const unsigned char *p){return (unsigned)p[0]|((unsigned)p[1]<<8);}

struct ent { const char *nm; void *fn; };
static struct ent k32s[] = {
    {"GetStdHandle", (void*)k32_GetStdHandle},
    {"WriteFile", (void*)k32_WriteFile},
    {"ExitProcess", (void*)k32_ExitProcess},
    {"GetProcessHeap", (void*)k32_GetProcessHeap},
    {"HeapAlloc", (void*)k32_HeapAlloc},
    {"HeapFree", (void*)k32_HeapFree},
    {"GetModuleHandleA", (void*)k32_GetModuleHandleA},
    {"GetCommandLineA", (void*)k32_GetCommandLineA},
};

static void on_fault(int sig, siginfo_t *si, void *uc_) {
    ucontext_t *uc = (ucontext_t *)uc_;
    unsigned long long rsp = (unsigned long long)uc->uc_mcontext.gregs[15];
    printf("\n[harness] .data 槽 = %llx  code@0x4001000: %08x\n",
        *(unsigned long long *)(IMG + 0x3000), *(unsigned *)(IMG + 0x1000));
    printf("[harness] 栈顶: %llx %llx %llx\n", *(unsigned long long*)rsp,
        *(unsigned long long*)(rsp+8), *(unsigned long long*)(rsp+16));
    printf("\n[harness] 信号 %d 地址 %p rip=%llx rsp=%llx rbp=%llx\n", sig, si->si_addr,
        (unsigned long long)uc->uc_mcontext.gregs[(16)],
        (unsigned long long)uc->uc_mcontext.gregs[(15)],
        (unsigned long long)uc->uc_mcontext.gregs[(10)]);
    _exit(99);
}

int main(int argc, char **argv) {
    setvbuf(stdout, 0, _IONBF, 0);
    FILE *fp = fopen(argv[1], "rb");
    fseek(fp, 0, SEEK_END); long len = ftell(fp); fseek(fp, 0, SEEK_SET);
    unsigned char *f = malloc((size_t)len); if (fread(f, 1, (size_t)len, fp) != (size_t)len) return 1; fclose(fp);

    unsigned pe = rd32(f + 0x3c);
    unsigned nsec = rd16(f + pe + 6), optsz = rd16(f + pe + 20);
    const unsigned char *opt = f + pe + 24;
    unsigned entry = rd32(opt + 16), size_image = rd32(opt + 56);
    unsigned long long base = 0; memcpy(&base, opt + 24, 8);
    unsigned rel_rva = rd32(opt + 152), rel_sz = rd32(opt + 156);
    unsigned imp_rva = rd32(opt + 120);
    const unsigned char *sec = opt + optsz;

    void *img = mmap((void*)IMG, size_image, PROT_READ|PROT_WRITE|PROT_EXEC,
                     MAP_PRIVATE|MAP_ANONYMOUS|MAP_FIXED, -1, 0);
    if (img != (void*)IMG) { perror("mmap"); return 2; }

    unsigned sva[16], svs[16], srs[16], srp[16];
    unsigned nsec2 = nsec;
    for (unsigned i = 0; i < nsec; i++) {
        const unsigned char *s = sec + i * 40;
        svs[i] = rd32(s + 8); sva[i] = rd32(s + 12); srs[i] = rd32(s + 16); srp[i] = rd32(s + 20);
        memcpy((void*)(IMG + sva[i]), f + srp[i], srs[i]);
    }
    long long delta = (long long)(IMG - base);
    #define RVA2OFF(rva) ({ unsigned _r = (rva), _o = 0; \
        for (unsigned _i = 0; _i < nsec2; _i++) { unsigned _sz = svs[_i] ? svs[_i] : srs[_i]; \
            if (_r >= sva[_i] && _r < sva[_i] + _sz) { _o = srp[_i] + (_r - sva[_i]); break; } } _o; })
    unsigned pos = 0, nrel = 0;
    while (pos + 8 <= rel_sz) {
        unsigned page = rd32(f + RVA2OFF(rel_rva) + pos), blk = rd32(f + RVA2OFF(rel_rva) + pos + 4);
        if (blk < 8) break;
        for (unsigned k = 0; k < (blk - 8) / 2; k++) {
            unsigned ent = rd16(f + RVA2OFF(rel_rva) + pos + 8 + k * 2);
            unsigned type = ent >> 12, rva = page + (ent & 0xFFF);
            if (type == 0) continue;
            if (type != 10) { printf("重定位类型 %u 不支持\n", type); return 3; }
            *(unsigned long long *)(IMG + rva) += (unsigned long long)delta;
            nrel++;
        }
        pos += blk;
    }
    printf("[harness] reloc %u 条\n", nrel);

    unsigned d = imp_rva, nimp = 0;
    (void)nsec2;
    for (;;) {
        unsigned ilt = rd32(f + RVA2OFF(d)), nm = rd32(f + RVA2OFF(d) + 12), iat = rd32(f + RVA2OFF(d) + 16);
        if (!ilt && !nm && !iat) break;
        unsigned slot = iat ? iat : ilt;
        for (unsigned k = 0;; k++) {
            unsigned long long e; memcpy(&e, f + RVA2OFF(ilt) + k * 8, 8);
            if (!e) break;
            const char *name = (const char*)(f + RVA2OFF((unsigned)(e & 0xffffffff)) + 2);
            void *fn = 0;
            for (unsigned j = 0; j < sizeof(k32s)/sizeof(k32s[0]); j++)
                if (!strcmp(name, k32s[j].nm)) fn = k32s[j].fn;
            printf("[harness] %s -> %p\n", name, fn);
            if (!fn) return 4;
            *(unsigned long long *)(IMG + slot + k * 8) = (unsigned long long)fn;
            nimp++;
        }
        d += 20;
    }
    printf("[harness] 导入 %u 项，入口 %x\n", nimp, entry);

    struct sigaction sa; memset(&sa, 0, sizeof(sa));
    sa.sa_sigaction = on_fault; sa.sa_flags = SA_SIGINFO; sigaction(SIGSEGV, &sa, 0);

    /* 故意用与 mono 一样的方式进（普通 C 调用），并且先把栈清成 0xcc 便于看 */
    int (*fn)(void) = (int (*)(void))(IMG + entry);
    int rc = fn();
    printf("[harness] 返回 %d\n", rc);
    return 0;
}
