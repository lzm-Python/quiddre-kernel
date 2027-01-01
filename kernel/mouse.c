#include "k.h"
#include "io.h"

/*
 * PS/2 鼠标只剩 IRQ12 转发：8042 的 AUX 字节原样进用户态驱动。
 * 三字节包、符号扩展、绝对坐标、夹边界、按钮位，全部在 moused.qe 里。
 */

static struct pipe *g_pipe;
static int g_raw;
static int g_wheel; /* 1 = IntelliMouse 四字节包，滚轮可用 */

static void mouse_wait_write(void) {
    for (int i = 0; i < 100000; i++) {
        if ((inb(0x64) & 0x02) == 0) {
            return;
        }
    }
}

static void mouse_wait_read(void) {
    for (int i = 0; i < 100000; i++) {
        if (inb(0x64) & 0x01) {
            return;
        }
    }
}

static void mouse_write(uint8_t v) {
    mouse_wait_write();
    outb(0x64, 0xD4);
    mouse_wait_write();
    outb(0x60, v);
}

static uint8_t mouse_read(void) {
    mouse_wait_read();
    return inb(0x60);
}

static void mouse_irq(struct regs *r) {
    (void)r;
    uint8_t st = inb(0x64);
    if (!(st & 0x21)) {
        return;
    }
    ldev_event(2);
    struct pipe *own = ldev_pipe(2);
    if (own) {
        /* 属主自己读 0x60（端口跟着所有权交出去了） */
        uint8_t ev = 1;
        pipe_write(own, &ev, 1);
        sched_wake((uint64_t)own);
        return;
    }
    uint8_t b = inb(0x60);
    g_raw++;
    if (g_pipe && pipe_readers(g_pipe) > 0) {
        pipe_write(g_pipe, &b, 1);
        sched_wake((uint64_t)g_pipe);
    }
}

void mouse_init(void) {
    for (int i = 0; i < 32 && (inb(0x64) & 0x01); i++) {
        (void)inb(0x60);
    }
    irq_register(12, mouse_irq);

    mouse_wait_write();
    outb(0x64, 0xA8);
    outb(0x64, 0x20);
    mouse_wait_read();
    uint8_t cfg = inb(0x60);
    cfg |= 0x02;
    cfg &= (uint8_t)~0x20;
    mouse_wait_write();
    outb(0x64, 0x60);
    mouse_wait_write();
    outb(0x60, cfg);

    mouse_write(0xF6);
    (void)mouse_read();

    /* 试着把鼠标叫成 IntelliMouse：200/100/80 三档采样率 + 读 id，id=3 说明
       它肯发四字节包，第三个字节的低四位就是滚轮。叫不动就退回三字节。 */
    mouse_write(0xF3);
    (void)mouse_read();
    mouse_write(0xC8);
    (void)mouse_read();
    mouse_write(0xF3);
    (void)mouse_read();
    mouse_write(0x64);
    (void)mouse_read();
    mouse_write(0xF3);
    (void)mouse_read();
    mouse_write(0x50);
    (void)mouse_read();
    mouse_write(0xF2);
    /* F2 先回一个 ACK(0xFA)，id 在它后面。以前把 ACK 当 id，于是永远判成
       "wheel off"，四字节包根本没开过 —— 1.9.10 修这里 */
    uint8_t id = 0;
    for (int i = 0; i < 4; i++) {
        id = mouse_read();
        if (id != 0xFA) {
            break;
        }
    }
    g_wheel = (id == 0x03);
    if (g_wheel) {
        mouse_write(0xF3);
        (void)mouse_read();
        mouse_write(0x64); /* 回到 100 档 */
        (void)mouse_read();
    }
    mouse_write(0xF4);
    (void)mouse_read();

    for (int i = 0; i < 64; i++) {
        if (!(inb(0x64) & 0x01)) {
            break;
        }
        (void)inb(0x60);
    }
    g_pipe = pipe_create();
    pipe_add_writer(g_pipe);
    kprintf("[ms] aux bytes go to a ring3 driver, the kernel does not build packets\n");
    kprintf("[ms] mouse id 0x%x, wheel %s\n", (unsigned)id, g_wheel ? "on" : "off");
}

struct pipe *mouse_pipe(void) { return g_pipe; }
int mouse_raw_bytes(void) { return g_raw; }
int mouse_wheel(void) { return g_wheel; }
