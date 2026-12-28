#include "k.h"
#include "io.h"

#define COM1 0x3F8

void serial_init(void) {
    outb(COM1 + 1, 0x00); /* disable interrupts */
    outb(COM1 + 3, 0x80); /* enable DLAB */
    outb(COM1 + 0, 0x01); /* divisor low: 115200 */
    outb(COM1 + 1, 0x00); /* divisor high */
    outb(COM1 + 3, 0x03); /* 8 bits, no parity, one stop bit */
    outb(COM1 + 2, 0xC7); /* FIFO enable, clear, 14-byte threshold */
    outb(COM1 + 4, 0x0B); /* IRQs off, RTS/DSR set */
}

static int serial_tx_ready(void) {
    return (inb(COM1 + 5) & 0x20) != 0;
}

void serial_putc(char c) {
    if (c == '\n') {
        serial_putc('\r');
    }
    int guard = 100000;
    while (!serial_tx_ready() && guard-- > 0) {
    }
    outb(COM1, (uint8_t)c);
}

void serial_write(const char *s) {
    while (*s) {
        serial_putc(*s++);
    }
}

/* b133：串口下行。真机上 VMware 抓不住合成键盘，宿主机只能从串口往这里灌字符。
 * 做法是把 ASCII 翻成 PS/2 set1 扫描码，塞进键盘驱动那条管道——
 * ring3 的 kbdsvc 照旧当它是键盘，内核不新增一条输入通道。 */

static const unsigned char g_sc_lo[128] = {
    /* 0x00 起，没定义的写 0 */
    [0x08] = 0x0E, [0x09] = 0x0F, [0x0A] = 0x1C, [0x0D] = 0x1C, [0x1B] = 0x1B,
    [0x20] = 0x39,
    ['0'] = 0x0B, ['1'] = 0x02, ['2'] = 0x03, ['3'] = 0x04, ['4'] = 0x05,
    ['5'] = 0x06, ['6'] = 0x07, ['7'] = 0x08, ['8'] = 0x09, ['9'] = 0x0A,
    ['a'] = 0x1E, ['b'] = 0x30, ['c'] = 0x2E, ['d'] = 0x20, ['e'] = 0x12,
    ['f'] = 0x21, ['g'] = 0x22, ['h'] = 0x23, ['i'] = 0x17, ['j'] = 0x24,
    ['k'] = 0x25, ['l'] = 0x26, ['m'] = 0x32, ['n'] = 0x31, ['o'] = 0x18,
    ['p'] = 0x19, ['q'] = 0x10, ['r'] = 0x13, ['s'] = 0x1F, ['t'] = 0x14,
    ['u'] = 0x16, ['v'] = 0x2F, ['w'] = 0x11, ['x'] = 0x2D, ['y'] = 0x15,
    ['z'] = 0x2C,
    ['-'] = 0x0C, ['='] = 0x0D, ['['] = 0x1A, [']'] = 0x1B, [';'] = 0x27,
    ['\''] = 0x28, ['`'] = 0x29, ['\\'] = 0x2B, [','] = 0x33, ['.'] = 0x34,
    ['/'] = 0x35,
};

/* 要按 Shift 才出得来的字符：大写字母和上档符号 */
static const unsigned char g_sc_hi[128] = {
    ['A'] = 0x1E, ['B'] = 0x30, ['C'] = 0x2E, ['D'] = 0x20, ['E'] = 0x12,
    ['F'] = 0x21, ['G'] = 0x22, ['H'] = 0x23, ['I'] = 0x17, ['J'] = 0x24,
    ['K'] = 0x25, ['L'] = 0x26, ['M'] = 0x32, ['N'] = 0x31, ['O'] = 0x18,
    ['P'] = 0x19, ['Q'] = 0x10, ['R'] = 0x13, ['S'] = 0x1F, ['T'] = 0x14,
    ['U'] = 0x16, ['V'] = 0x2F, ['W'] = 0x11, ['X'] = 0x2D, ['Y'] = 0x15,
    ['Z'] = 0x2C,
    ['_'] = 0x0C, ['+'] = 0x0D, ['{'] = 0x1A, ['}'] = 0x1B, [':'] = 0x27,
    ['"'] = 0x28, ['~'] = 0x29, ['|'] = 0x2B, ['<'] = 0x33, ['>'] = 0x34,
    ['?'] = 0x35, ['!'] = 0x02, ['@'] = 0x03, ['#'] = 0x04, ['$'] = 0x05,
    ['%'] = 0x06, ['^'] = 0x07, ['&'] = 0x08, ['*'] = 0x09, ['('] = 0x0A,
    [')'] = 0x0B,
};

static void serial_key(unsigned char c) {
    unsigned char sc = 0;
    int shift = 0;
    if (c >= 128) {
        return;
    }
    if (g_sc_hi[c]) {
        sc = g_sc_hi[c];
        shift = 1;
    } else if (g_sc_lo[c]) {
        sc = g_sc_lo[c];
    } else {
        return;
    }
    if (shift) {
        kbd_inject_scancode(0x2A);
    }
    kbd_inject_scancode(sc);
    kbd_inject_scancode((unsigned char)(sc | 0x80));
    if (shift) {
        kbd_inject_scancode(0xAA);
    }
}

/* 定时器每 tick 看一眼 COM1，有字节就翻成键击；没插串口也只是一次读寄存器 */
void serial_poll(void) {
    int budget = 32;
    while (budget-- > 0 && (inb(COM1 + 5) & 0x01)) {
        unsigned char c = inb(COM1);
        if (c == 0x7F) {
            c = 0x08;
        }
        serial_key(c);
    }
}
