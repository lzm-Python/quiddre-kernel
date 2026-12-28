/* b134：驱动宿主（drvhost.qe）
 *
 * 键盘、鼠标这类老硬件以前是内核自己接中断、自己往翻译器管道里塞字节。
 * 现在内核只认"谁拥有"：drvhost 开机认领 kbd，中断带来的原始扫描码只进它的
 * 事件管道（fd 4），它再交给键盘翻译器（kbdsvc 的 fd 3，走 sys_kbd_feed）。
 *
 * 这一步的意义不在功能，而在位置：内核里再没有一条"键盘字节直通翻译器"的路，
 * 换人只要换这个 .qe；它崩了，内核把设备放回自由池，init 再把它拉起来。
 */
#include "libc.h"

int main(void) {
    long r = sys_ldev_claim(1);
    if (r < 0) {
        printf("[drvhost] 认领键盘失败：%d（别人拿着？）\n", (int)r);
        return 1;
    }
    int fd = (int)r;
    printf("[drvhost] 认领键盘成功，事件管道 fd=%d\n", fd);
    sys_set_nonblock(fd, 1);

    unsigned total = 0;
    for (;;) {
        unsigned char buf[32];
        int n = (int)sys_read(fd, buf, (int)sizeof(buf));
        if (n <= 0) {
            sys_sleep(3);
            continue;
        }
        total += (unsigned)n;
        /* 交给键盘翻译器：它只认扫描码，不关心这只手是 PS/2 还是串口 */
        if (sys_kbd_feed(buf, n) < 0) {
            /* 翻译器还没起来就先等等，字节留在下一轮重投 */
            sys_sleep(5);
            continue;
        }
        if (total >= 1000) {
            total = 0;
            char b[64];
            if (sys_ldev_stats(b, (int)sizeof(b)) > 0) {
                printf("[drvhost] %s\n", b);
            }
        }
    }
}
