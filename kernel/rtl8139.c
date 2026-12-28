/* Realtek 8139：b146 起内核只保留"摘中断"这一件事
 *
 * 复位、建环、收发全在 netd.qe（走端口，属主拿着那段 I/O 位图）。
 * 内核这边还留着端口方向，是因为中断线只有内核能接：来帧了得把 ISR 摘掉，
 * 再叫醒睡在环上的 netd，不然电平一直拉着。
 */
#include "k.h"
#include "io.h"

#define RTL_IMR 0x3C
#define RTL_ISR 0x3E

static uint16_t g_io;

void rtl8139_bind(uint16_t io) { g_io = io; }

void rtl8139_irq_on(void) {
    if (!g_io) {
        return;
    }
    outw((uint16_t)(g_io + RTL_ISR), 0xFFFF);
    outw((uint16_t)(g_io + RTL_IMR), 0x0005);   /* ROK + TOK */
}

void rtl8139_irq_ack(void) {
    if (!g_io) {
        return;
    }
    inw((uint16_t)(g_io + RTL_ISR));             /* ISR 读清 */
}
