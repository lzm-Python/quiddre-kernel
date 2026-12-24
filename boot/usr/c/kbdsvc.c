/* QK 0.2 第十六批：常驻的 ring3 键盘驱动
 *
 * 内核只把原始扫描码从 fd 3 丢过来，翻译、Shift 全在这里做。
 * 翻出来的字符注册成 "kbd" 服务，wm.qe 连着它读。驱动没有退出路径：
 * 它退出就等于键盘没了，所以内核会把它重新拉起来。
 */
#include "libc.h"

static const char map[128] = {
    0,   27,  '1', '2', '3', '4', '5', '6', '7', '8', '9', '0', '-', '=', '\b',
    '\t', 'q', 'w', 'e', 'r', 't', 'y', 'u', 'i', 'o', 'p', '[', ']', '\n',
    0,   'a', 's', 'd', 'f', 'g', 'h', 'j', 'k', 'l', ';', '\'', '`',
    0,   '\\', 'z', 'x', 'c', 'v', 'b', 'n', 'm', ',', '.', '/', 0,
    '*', 0,   ' ',
};

int main(void) {
    puts("[drv] kbdsvc: scancodes in, characters out, no kernel decoder");

    int p[2];
    if (sys_pipe(p) != 0) {
        puts("[drv] pipe failed");
        return 1;
    }
    printf("[drv] register kbd -> %d\n", (int)sys_register("kbd", p[0]));

    sys_set_nonblock(3, 1);
    int shift = 0, ctrl = 0, e0 = 0, alt = 0;
    for (;;) {
        unsigned char sc = 0;
        long n = sys_read(3, &sc, 1);
        if (n == 0) {
            sys_sleep(4);
            continue;
        }
        if (n < 0) {
            sys_sleep(2);
            continue;
        }
        if (sc == 0x1D) { ctrl = 1; continue; }
        if (sc == 0x9D) { ctrl = 0; continue; }
        if (sc == 0x38) { alt = 1; continue; }
        if (sc == 0xB8) { alt = 0; continue; }
        if (sc == 0xE0) { e0 = 1; continue; }
        if (e0) {
            /* 扩展键：方向/Home/End/Delete，翻成 dsk 能认的控制字节 */
            e0 = 0;
            char k = 0;
            switch (sc) {
            case 0x48: k = 0x11; break;  /* ↑ */
            case 0x50: k = 0x12; break;  /* ↓ */
            case 0x4B: k = 0x13; break;  /* ← */
            case 0x4D: k = 0x14; break;  /* → */
            case 0x47: k = 0x15; break;  /* Home */
            case 0x4F: k = 0x16; break;  /* End */
            case 0x53: k = 0x17; break;  /* Delete */
            case 0x49: k = 0x19; break;  /* PgUp */
            case 0x51: k = 0x1A; break;  /* PgDn */
            default:   break;
            }
            if (sc & 0x80) continue;
            /* b46：Alt+← / Alt+→ 单独编码，给浏览器后退/前进用 */
            if (alt && sc == 0x4B) {
                k = 0x1C;
            } else if (alt && sc == 0x4D) {
                k = 0x1D;
            }
            if (k) sys_write(p[1], &k, 1);
            continue;
        }
        if (sc == 0x2A || sc == 0x36) {
            shift = 1;
            continue;
        }
        if (sc == 0xAA || sc == 0xB6) {
            shift = 0;
            continue;
        }
        if (sc & 0x80) {
            continue;
        }
        /* b46：功能键。F3 切标签、F5 刷新 */
        if (sc >= 0x3B && sc <= 0x44) {
            if (sc == 0x3D) {
                char k = 0x07;
                sys_write(p[1], &k, 1);
            } else if (sc == 0x3F) {
                char k = 0x1E;
                sys_write(p[1], &k, 1);
            }
            continue;
        }
        char c = map[sc];
        if (!c) {
            continue;
        }
        /* b47 起 Alt 组合扩到 t/w/b/l，b49 再加 d（删书签）与 h（清历史） */
        if (alt && (c == 't' || c == 'w' || c == 'b' || c == 'l' || c == 'd' || c == 'h')) {
            char k = 0x0B;
            if (c == 'w') {
                k = 0x0F;
            } else if (c == 'b') {
                k = 0x10;
            } else if (c == 'l') {
                k = 0x0E;
            } else if (c == 'd') {
                k = 0x04;
            } else if (c == 'h') {
                k = 0x05;
            }
            sys_write(p[1], &k, 1);
            continue;
        }
        if (ctrl) {
            /* Ctrl+空格：中英切换，送给 dsk */
            if (c == ' ') {
                char k = 0x1F;
                sys_write(p[1], &k, 1);
            }
            continue;
        }
        if (alt && c == '\t') {
            /* Alt+Tab：切窗口，单独发一个码，别混进普通 Tab */
            char k = 0x18;
            sys_write(p[1], &k, 1);
            continue;
        }
        if (shift && c >= 'a' && c <= 'z') {
            c = (char)(c - 'a' + 'A');
        }
        long w = sys_write(p[1], &c, 1);
        if (w != 1) printf("[drv] write %c -> %d\n", c, (int)w);
    }
}
