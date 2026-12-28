#include "k.h"
#include "io.h"

/*
 * 键盘只剩一件事：IRQ1 把原始扫描码丢进用户态驱动的管道。
 * 翻译、Shift、重复、事件流全在 ring3 的 kbdsvc.qe 里，内核不认字符。
 */

static struct pipe *g_pipe;

/* b134/b135：有人认领之后，内核不再读 0x60，只往属主管道里投一个"有事"的字节；
 * 属主自己开了端口权限，自己去读、自己清状态。没有属主才走内核直连的老路。 */
static void kbd_legacy(uint8_t sc) {
    ldev_event(1);
    if (g_pipe && pipe_readers(g_pipe) > 0) {
        pipe_write(g_pipe, &sc, 1);
        sched_wake((uint64_t)g_pipe);
    }
}

static void keyboard_irq(struct regs *r) {
    (void)r;
    struct pipe *own = ldev_pipe(1);
    if (own) {
        uint8_t ev = 1;
        ldev_event(1);
        pipe_write(own, &ev, 1);
        sched_wake((uint64_t)own);
        return;
    }
    kbd_legacy(inb(0x60));
}

void keyboard_init(void) {
    while (inb(0x64) & 0x01) {
        (void)inb(0x60); /* drain */
    }
    irq_register(1, keyboard_irq);
    g_pipe = pipe_create();
    pipe_add_writer(g_pipe); /* 内核是写端，驱动读端永远不该看到 EOF */
    kprintf("[kbd] scancodes go to a ring3 driver, the kernel does not decode them\n");
}

struct pipe *keyboard_pipe(void) { return g_pipe; }

/* b133：别的输入源（现在是串口）也能往键盘管道里塞扫描码，
 * ring3 驱动分不出、也不需要分出这只手是 PS/2 还是 COM1 */
/* 串口是内核自己的虚拟键盘，不经过属主：有属主时也直接落进翻译器那条管道，
 * 否则属主读 0x60 会读到空，串口敲的字就丢了 */
void kbd_inject_scancode(unsigned char sc) {
    kbd_legacy(sc);
}
