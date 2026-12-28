/* b135：驱动宿主（drvhost.qe）
 *
 * 键盘、鼠标这两样老硬件归它所有：内核只把"有事"的字节投进事件管道（fd 4），
 * 端口 0x60/0x64 的读写权限也随认领一起交给它，由它自己读、自己清状态，
 * 再把字节喂给翻译器（kbdsvc / moused 各自的 fd 3）。
 *
 * 这一刀之后内核里既没有键盘字节直通翻译器的路，也没有键盘端口的读权限，
 * 换一块主板只要换这个 .qe；它崩了设备回自由池，init 再把它拉起来。
 */
#include "libc.h"

static inline unsigned char inb(unsigned short port) {
    unsigned char v;
    __asm__ volatile("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}

int main(void) {
    long rk = sys_ldev_claim(1);
    long rm = sys_ldev_claim(2);
    if (rk < 0) {
        printf("[drvhost] 认领键盘失败：%d\n", (int)rk);
        return 1;
    }
    if (rm < 0) {
        printf("[drvhost] 认领鼠标失败：%d（键盘照常）\n", (int)rm);
    }
    int kfd = (int)rk;
    int mfd = (int)rm;
    printf("[drvhost] 认领键盘 fd=%d，鼠标 fd=%d，端口 0x60/0x64 已到手\n", kfd, mfd);
    sys_set_nonblock(kfd, 1);
    if (mfd >= 0) {
        sys_set_nonblock(mfd, 1);
    }

    unsigned kbytes = 0, mbytes = 0, total = 0;
    for (;;) {
        int idle = 1;
        char ev;
        if (sys_read(kfd, &ev, 1) > 0) {
            idle = 0;
            /* 0x64 的状态位说还有数据就接着读，最多一次抽 16 个 */
            for (int i = 0; i < 16; i++) {
                if (!(inb(0x64) & 0x01)) {
                    break;
                }
                unsigned char sc = inb(0x60);
                if (sys_kbd_feed(&sc, 1) < 0) {
                    break;
                }
                kbytes++;
                total++;
            }
        }
        if (mfd >= 0 && sys_read(mfd, &ev, 1) > 0) {
            idle = 0;
            for (int i = 0; i < 16; i++) {
                if (!(inb(0x64) & 0x01)) {
                    break;
                }
                unsigned char b = inb(0x60);
                if (sys_mouse_feed(&b, 1) < 0) {
                    break;
                }
                mbytes++;
                total++;
            }
        }
        /* 鼠标链路第一次收到 50 字节时打一行，作为"鼠标也通了"的证据 */
        static int pm;
        if (!pm && mbytes >= 50) {
            pm = 1;
            char mb[80];
            if (sys_ldev_stats(mb, (int)sizeof(mb)) > 0) {
                printf("[drvhost] 鼠标通了：%s\n", mb);
            }
        }
        if (total >= 1000) {
            total = 0;
            char b[80];
            if (sys_ldev_stats(b, (int)sizeof(b)) > 0) {
                printf("[drvhost] %s（键盘 %u 字节，鼠标 %u 字节）\n", b, kbytes, mbytes);
            }
        }
        if (idle) {
            sys_sleep(2);
        }
    }
}
