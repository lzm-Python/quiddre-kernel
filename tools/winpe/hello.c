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
__declspec(dllimport) unsigned SetFilePointer(void *h, long lo, long *hi, unsigned method);
__declspec(dllimport) void *LoadLibraryA(const char *name);
__declspec(dllimport) void *GetProcAddress(void *hmod, const char *name);
__declspec(dllimport) void *GetModuleHandleA(const char *name);
/* 静态导入：这条一来，装载器就必须在跑之前把 mykdll.dll 装进来 */
__declspec(dllimport) int dll_add(int a, int b);
__declspec(dllimport) int dll_hello(void);
__declspec(dllimport) int MessageBoxA(void *hwnd, const char *text, const char *caption, unsigned type);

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

    /* 分批 + 移动指针：只有 16 字节的栈缓冲，靠两次 ReadFile 拿到两段 */
    void *s1 = CreateFileA("C:\\readme.txt", 0x80000000u, 3, 0, 3, 0x80, 0);
    if (s1 != (void *)-1) {
        char b1[16], b2[16];
        unsigned g1 = 0, g2 = 0;
        ReadFile(s1, b1, 14, &g1, 0);
        ReadFile(s1, b2, 14, &g2, 0);
        wstr(out, "  两段连读 14+14：");
        wnum(out, g1);
        wstr(out, "+");
        wnum(out, g2);
        wstr(out, "，第二段开头「");
        for (unsigned i = 0; i < g2 && i < 14; i++) {
            if (b2[i] == '\n' || b2[i] == 0) {
                break;
            }
            unsigned w = 0;
            WriteFile(out, &b2[i], 1, &w, 0);
        }
        wstr(out, "」\n");
        unsigned np = SetFilePointer(s1, 0, 0, 0);
        char b3[16];
        unsigned g3 = 0;
        ReadFile(s1, b3, 8, &g3, 0);
        wstr(out, "  指针回绕到 ");
        wnum(out, np);
        wstr(out, " 再读 8 字节：");
        for (unsigned i = 0; i < g3; i++) {
            unsigned w = 0;
            WriteFile(out, &b3[i], 1, &w, 0);
        }
        wstr(out, "\n");
        CloseHandle(s1);
    }

    /* 大文件：12 KB 的 big.txt，一次只读 1000，靠循环把整份搬完并核对总数 */
    void *bf = CreateFileA("big.txt", 0x80000000u, 3, 0, 3, 0x80, 0);
    wstr(out, "  大文件 big.txt：");
    if (bf == (void *)-1) {
        wstr(out, "打不开，GetLastError=");
        wnum(out, GetLastError());
        wstr(out, "\n");
    } else {
        unsigned total = GetFileSize(bf, 0);
        char chunk[1000];
        unsigned sum = 0, rounds = 0, got = 0;
        do {
            got = 0;
            ReadFile(bf, chunk, sizeof(chunk), &got, 0);
            sum += got;
            rounds++;
        } while (got > 0 && rounds < 64);
        wstr(out, "大小 ");
        wnum(out, total);
        wstr(out, "，循环 ");
        wnum(out, rounds);
        wstr(out, " 轮读回 ");
        wnum(out, sum);
        wstr(out, sum == total ? " 字节：对上了\n" : " 字节：对不上\n");
        CloseHandle(bf);
    }

    /* DLL：静态导入 + 运行时 LoadLibrary/GetProcAddress 各走一遍 */
    wstr(out, "  DLL 静态导入 dll_add(19,23)=");
    wnum(out, (unsigned)dll_add(19, 23));
    wstr(out, "\n");
    dll_hello();

    void *hm = LoadLibraryA("mykdll.dll");
    void *hs = GetModuleHandleA("mykdll.dll");
    wstr(out, "  LoadLibraryA 拿到 ");
    wstr(out, hm ? "句柄" : "NULL");
    wstr(out, hm == hs ? "，和 GetModuleHandleA 一致\n" : "，和 GetModuleHandleA 不一致\n");
    int (*fp)(int, int) = (int (*)(int, int))GetProcAddress(hm, "dll_add");
    wstr(out, "  GetProcAddress(dll_add) ");
    if (fp) {
        wstr(out, "调出来 = ");
        wnum(out, (unsigned)fp(30, 12));
        wstr(out, "\n");
    } else {
        wstr(out, "没找到\n");
    }
    void *bad = GetProcAddress(hm, "no_such_export");
    wstr(out, "  找一个不存在的导出：");
    wstr(out, bad ? "居然给了地址\n" : "NULL");
    if (!bad) {
        wstr(out, "，GetLastError=");
        wnum(out, GetLastError());
        wstr(out, "（127 就是 ERROR_PROC_NOT_FOUND）\n");
    }
    void *mkdir = LoadLibraryA("no_such.dll");
    wstr(out, "  装一个不存在的 DLL：");
    wstr(out, mkdir ? "居然成功了\n" : "NULL");
    if (!mkdir) {
        wstr(out, "，GetLastError=");
        wnum(out, GetLastError());
        wstr(out, "（126 就是 ERROR_MOD_NOT_FOUND）\n");
    }

    wstr(out, "  命令行：");
    wstr(out, GetCommandLineA());
    wstr(out, "\n");

    wstr(out, "  MessageBoxA 返回 ");
    wnum(out, (unsigned)MessageBoxA(0,
        "MONO on QK 0.3: this dialog is drawn by 32-bit pixels, not text mode.",
        "MONO / user32 #1", 0));
    wstr(out, "\n");

    wstr(out, "  kernel32 十三个导入全走 IAT，另加 mykdll.dll 的两个导出\n");
    return 0;
}
