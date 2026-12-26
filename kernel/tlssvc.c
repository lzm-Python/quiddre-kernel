#include "k.h"

/* QK 0.3 第二刀：tlsd.qe 常驻服务
 *
 * TLS 从内核搬进 ring3 之后，得有人在开机时把它拉起来——否则浏览器第一次
 * 取页还得等外壳去 spawn。这里照 netd 的老办法：从内嵌程序表里装载、
 * 置好就绪再放它跑。
 *
 * tlsd 自己不占内核的管道：它启动后注册 tls.req / tls.rep 两个名字，
 * 客户端按名字连过去。内核跟它之间一个字节都不走，这才是"搬出去"。
 */

extern const uint8_t _binary_tlsd_qe_start[];
extern const uint8_t _binary_tlsd_qe_end[];

static int g_tlsd = -1;

int tls_service_start(void) {
    if (g_tlsd >= 0) {
        return 0;
    }
    uint64_t len = (uint64_t)(_binary_tlsd_qe_end - _binary_tlsd_qe_start);
    if (len < 64) {
        kprintf("[tlssvc] 没有内嵌 tlsd.qe\n");
        return -1;
    }
    uint64_t pml4 = 0;
    int t = elf_load_blob_hold("tlsd", _binary_tlsd_qe_start, len, &pml4, 1);
    if (t < 0) {
        kprintf("[tlssvc] tlsd.qe 装载失败\n");
        return -1;
    }
    sched_go(t); /* 页表与栈都置好了，放它去注册服务 */
    g_tlsd = t;
    kprintf("[tlssvc] tlsd.qe 起来了，任务 %d（TLS 握手从此在 ring3）\n", t);
    return 0;
}
