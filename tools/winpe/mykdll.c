/* MONO 的 DLL 样本：两个导出，其中一个自己还要导入 kernel32 的 WriteFile。
 * 这样一条链就能同时验到"静态导入触发依赖装载"和"依赖自己的导入被解析"。
 *
 * 另外故意放一个"非 const 指针的全局表"：只有这样才能逼出 .reloc 目录，
 * 装载器把 DLL 放到别的基址时才有 DIR64 可改（和 EXE 样本同一个套路）。
 */
__declspec(dllimport) void *GetStdHandle(int w);
__declspec(dllimport) int WriteFile(void *h, const void *b, unsigned n, unsigned *w, void *o);

static int slen(const char *s) { int n = 0; while (s[n]) n++; return n; }

static const char *const g_msg =
    "  (这行是 mykdll.dll 自己写出来的，它导入的 WriteFile 也被解析到了)\n";
static const char *volatile g_msg_keep = g_msg;   /* 逼出重定位条目 */

__declspec(dllexport) int dll_add(int a, int b) { return a + b; }

__declspec(dllexport) int dll_hello(void) {
    void *out = GetStdHandle(-11);
    const char *msg = g_msg_keep;
    unsigned w = 0;
    WriteFile(out, msg, (unsigned)slen(msg), &w, 0);
    return (int)w;
}
