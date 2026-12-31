extern void *__imp_WriteFile;
extern void *__imp_ExitProcess;

static const char msg[] = "REAL3.EXE 走 IAT 调的 WriteFile，真链接器 + 真导入库\n";

/* 真 Windows PE 走的是微软 x64 约定（rcx/rdx/r8/r9），mono 的 Win32 桩也是按
 * 那个约定写的；本机 gcc 只会 SysV，所以调用点显式标 ms_abi 把参数搬对。 */
typedef int (__attribute__((ms_abi)) *fn_writefile)(void *, const void *, unsigned, unsigned *, void *);
typedef void (__attribute__((ms_abi)) *fn_exitprocess)(int);

void entry(void) {
    int n = 0;
    while (msg[n]) n++;
    unsigned w = 0;
    ((fn_writefile)__imp_WriteFile)((void *)1, msg, (unsigned)n, &w, 0);
    (void)w;
    /* 这一轮写完整就返回，把 ExitProcess 留给最后一轮（real4）收尾，
     * 否则 mono 会被它带走，后面的轮次跑不到。 */
}
