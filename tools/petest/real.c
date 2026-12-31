static long sc3(long n, long a, long b, long c) {
    long r;
    __asm__ volatile("int $0x80" : "=a"(r) : "a"(n), "D"(a), "S"(b), "d"(c));
    return r;
}
static const char msg[] = "REAL.EXE 由 GNU ld 直接链接出来，mono 装起来了\n";
void entry(void) {
    int n = 0;
    while (msg[n]) n++;
    sc3(1, 1, (long)msg, n);
    /* 不 exit：这一轮跑完要回 mono，后面还有一轮走 IAT 的。 */
}
