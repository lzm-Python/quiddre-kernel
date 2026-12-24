/* QK 0.2 第十六批：常驻的 ring3 鼠标驱动
 *
 * 内核只把 AUX 字节从 fd 3 丢过来。三字节包、bit3 校验、符号扩展、
 * 绝对坐标、边界夹取全在这里。解出来的事件是 16 字节：
 *   { type=2, x, y, buttons }  —— 注册成 "mouse" 服务给 wm.qe 读。
 */
#include "libc.h"

struct disp {
    int w, h;
};

static int8_t dx_of(unsigned char b0, unsigned char b1) {
    int dx = b1;
    if (b0 & 0x10) {
        dx |= ~0xFF;
    }
    if (b0 & 0x40) {
        dx = 0;
    }
    return (int8_t)dx;
}

static int8_t dy_of(unsigned char b0, unsigned char b2) {
    int dy = b2;
    if (b0 & 0x20) {
        dy |= ~0xFF;
    }
    if (b0 & 0x80) {
        dy = 0;
    }
    return (int8_t)dy;
}

int main(void) {
    puts("[msd] moused: aux bytes in, absolute events out");

    int p[2];
    if (sys_pipe(p) != 0) {
        puts("[msd] pipe failed");
        return 1;
    }
    printf("[msd] register mouse -> %d\n", (int)sys_register("mouse", p[0]));

    struct disp d;
    d.w = 1280;
    d.h = 800;
    if (sys_display(&d) == 0 && d.w > 8 && d.h > 8) {
        printf("[msd] screen %dx%d\n", d.w, d.h);
    }

    int x = d.w / 2, y = d.h / 2, btn = 0;
    int wheel = (int)(sys_mouse_info() & 1);
    printf("[msd] wheel %s\n", wheel ? "on (4-byte packets)" : "off");
    sys_set_nonblock(3, 1);
    unsigned char pkt[4];
    int cycle = 0;
    int ev[4];
    ev[0] = 2;
    ev[1] = x;
    ev[2] = y;
    ev[3] = 0;
    sys_write(p[1], ev, sizeof(ev)); /* 先把光标位置告诉界面 */

    for (;;) {
        unsigned char b = 0;
        long n = sys_read(3, &b, 1);
        if (n <= 0) {
            sys_sleep(2);
            continue;
        }
        if (cycle == 0 && ((b & 0x08) == 0 || (b & 0xC0) != 0)) {
            continue;
        }
        pkt[cycle++] = b;
        int want = wheel ? 4 : 3;
        if (cycle < want) {
            continue;
        }
        cycle = 0;
        if (wheel) {
            /* 第四个字节：低四位是滚轮的有符号增量，bit4/5 是四五键，bit6/7 必须是 0 */
            int z = pkt[3] & 0x0F;
            if (z & 0x08) z -= 16;
            if (z) {
                int we[4];
                we[0] = 3;      /* type 3 = 滚轮 */
                we[1] = -z;     /* 向后滚(负 z) = 向下 */
                we[2] = x;
                we[3] = y;
                sys_write(p[1], we, sizeof(we));
            }
        }
        int dx = dx_of(pkt[0], pkt[1]);
        int dy = dy_of(pkt[0], pkt[2]);
        btn = pkt[0] & 0x07;
        x += dx;
        y -= dy; /* PS/2 的 y 轴向上为正 */
        if (x < 0) { x = 0; }
        if (y < 0) { y = 0; }
        if (x > d.w - 2) { x = d.w - 2; }
        if (y > d.h - 2) { y = d.h - 2; }
        ev[1] = x;
        ev[2] = y;
        ev[3] = btn;
        sys_write(p[1], ev, sizeof(ev));
    }
}
