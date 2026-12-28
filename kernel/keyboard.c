#include "k.h"
#include "io.h"

/*
 * 键盘只剩一件事：IRQ1 把原始扫描码丢进用户态驱动的管道。
 * 翻译、Shift、重复、事件流全在 ring3 的 kbdsvc.qe 里，内核不认字符。
 */

static struct pipe *g_pipe;

static void keyboard_irq(struct regs *r) {
    (void)r;
    uint8_t sc = inb(0x60);
    if (g_pipe && pipe_readers(g_pipe) > 0) {
        pipe_write(g_pipe, &sc, 1);
        sched_wake((uint64_t)g_pipe);
    }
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
void kbd_inject_scancode(unsigned char sc) {
    if (g_pipe && pipe_readers(g_pipe) > 0) {
        pipe_write(g_pipe, &sc, 1);
        sched_wake((uint64_t)g_pipe);
    }
}
