/* MONO 的"真程序"测试样本 —— 目标平台 Windows x64（MSVC ABI）
 *
 * 这个文件由 tools/winpe/build.sh 用 clang --target=x86_64-pc-windows-msvc 编译，
 * 再由 lld-link 链接成 hello.exe，最后转成 boot/usr/c/mono_win_pe.c 里的字节数组。
 *
 * 特意做成"没有 CRT"的独立程序：入口就是 start，只从 kernel32 取函数，
 * 全走 IAT 间接调用；.data 里放两个字符串指针，逼 lld 生成 .reloc，
 * 这样在"首选基址拿不到"的路径上，重定位与导入填充必须同时正确才行。
 */
__declspec(dllimport) void *GetStdHandle(int which);
__declspec(dllimport) int WriteFile(void *h, const void *buf, unsigned n, unsigned *written, void *ov);
__declspec(dllimport) void *GetProcessHeap(void);
__declspec(dllimport) void *HeapAlloc(void *heap, unsigned flags, unsigned long long size);
__declspec(dllimport) void *GetModuleHandleA(const char *name);
__declspec(dllimport) void ExitProcess(int code);
__declspec(dllimport) void *CreateFileA(const char *name, unsigned access, unsigned share, void *sa,
                                        unsigned disp, unsigned flags, void *tmpl);
__declspec(dllimport) int ReadFile(void *h, void *buf, unsigned n, unsigned *readp, void *ov);
__declspec(dllimport) int CloseHandle(void *h);
__declspec(dllimport) unsigned GetFileSize(void *h, unsigned *high);
__declspec(dllimport) unsigned GetLastError(void);
__declspec(dllimport) char *GetCommandLineA(void);

/* 这两个指针故意不用 const：编译器只能从 .data 里读，于是必须留一条 DIR64，
 * 加载器不改它就是野指针。另放一个函数指针，逼 .data 里同时出现代码地址。 */
static const char *g_line1 = "真 PE 跑起来了：clang 编、lld-link 链，不是手搓字节\n";
static const char *g_line2 = "  这两个字符串的地址存在 .data 里，靠 DIR64 重定位改到实际基址\n";

static void wstr(void *h, const char *s) {
    unsigned n = 0, w = 0;
    while (s[n]) n++;
    WriteFile(h, s, n, &w, 0);
}

static void wnum(void *h, unsigned long long v) {
    char b[32];
    int i = 0;
    if (!v) b[i++] = '0';
    while (v) { b[i++] = (char)('0' + (v % 10)); v /= 10; }
    while (i > 0) { i--; unsigned w = 0; WriteFile(h, &b[i], 1, &w, 0); }
}

static void whex(void *h, unsigned long long v) {
    const char *d = "0123456789abcdef";
    char b[16];
    int i = 16;
    while (i > 0) { i--; b[i] = d[(unsigned)(v & 15)]; v >>= 4; }
    unsigned w = 0;
    WriteFile(h, b, 16, &w, 0);
}

static void (*volatile g_writer)(void *, const char *) = wstr;


int start(void) {
    void *out = GetStdHandle(-11);
    /* 故意走一次函数指针：.data 里存的是代码地址，也要 DIR64 修 */
    g_writer(out, g_line1);
    g_writer(out, g_line2);

    wstr(out, "  模块基址 0x");
    whex(out, (unsigned long long)GetModuleHandleA(0));
    wstr(out, "\n");

    void *heap = GetProcessHeap();
    char *p = (char *)HeapAlloc(heap, 0, 64);
    if (!p) {
        wstr(out, "  堆拿不到，失败\n");
        ExitProcess(3);
    }
    const char *src = "  堆上 64 字节拿到了，地址 0x";
    int i = 0;
    while (src[i]) { p[i] = src[i]; i++; }
    p[i] = 0;
    wstr(out, p);
    whex(out, (unsigned long long)p);
    wstr(out, "\n");

    char *q = (char *)HeapAlloc(heap, 0, 4096);
    wstr(out, "  再要一块 4096 字节，地址 0x");
    whex(out, (unsigned long long)q);
    wstr(out, "，两次不重叠：");
    wstr(out, (q && q >= p + 64 && q != p) ? "是\n" : "否\n");

    /* 读真文件：QK 的 QFS1 卷里有 readme.txt，走 fsd 服务取 100 字节 */
    wstr(out, "  读文件 readme.txt：");
    void *f = CreateFileA("C:\\readme.txt", 0x80000000u, 3, 0, 3, 0x80, 0);
    if (f == (void *)-1) {
        wstr(out, "打不开，GetLastError=");
        wnum(out, GetLastError());
        wstr(out, "\n");
    } else {
        char buf[128];
        unsigned got = 0;
        ReadFile(f, buf, 100, &got, 0);
        wstr(out, "拿到 ");
        wnum(out, got);
        wstr(out, " 字节，大小 ");
        wnum(out, GetFileSize(f, 0));
        wstr(out, "，正文开头：\n    ");
        int i = 0;
        while (i < (int)got && buf[i] != '\n' && i < 60) {
            unsigned w = 0;
            WriteFile(out, &buf[i], 1, &w, 0);
            i++;
        }
        wstr(out, "\n");
        CloseHandle(f);
    }

    void *nf = CreateFileA("no_such_file.txt", 0x80000000u, 3, 0, 3, 0x80, 0);
    wstr(out, "  读不存在的文件：句柄=");
    wstr(out, nf == (void *)-1 ? "INVALID" : "意外拿到了");
    wstr(out, "，GetLastError=");
    wnum(out, GetLastError());
    wstr(out, "（2 就是 ERROR_FILE_NOT_FOUND）\n");

    wstr(out, "  命令行：");
    wstr(out, GetCommandLineA());
    wstr(out, "\n");

    wstr(out, "  十二个导入全走 IAT：GetStdHandle / WriteFile / ExitProcess / GetProcessHeap / HeapAlloc /\n");
    wstr(out, "    GetModuleHandleA / GetCommandLineA / GetLastError / CreateFileA / ReadFile / CloseHandle / GetFileSize\n");
    return 0;
}
