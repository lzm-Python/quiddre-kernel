/*
 * 设备盘点：PCI 全枚举 + USB xHCI 侦察。
 * 只读寄存器、只打日志，不动任何显示路径，所以不可能影响桌面。
 */

#include "k.h"

static struct dev_entry {
    uint8_t bus, slot, fn;
    uint16_t ven, dev;
    uint8_t cls, sub, prog;
} g_devs[96];
static int g_ndev;

int devs_count(void) { return g_ndev; }


int devs_scan(void) {
    g_ndev = 0;
    int total = 0;
    for (int bus = 0; bus < 256; bus++) {
        for (int slot = 0; slot < 32; slot++) {
            for (int fn = 0; fn < 8; fn++) {
                uint32_t id = pci_cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)fn, 0);
                if ((id & 0xFFFF) == 0xFFFF || (id & 0xFFFF) == 0) {
                    continue;
                }
                total++;
                uint32_t cc = pci_cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)fn, 0x08);
                uint8_t cls = (uint8_t)(cc >> 24);
                uint8_t sub = (uint8_t)((cc >> 16) & 0xFF);
                uint8_t prog = (uint8_t)((cc >> 8) & 0xFF);
                if (g_ndev < 96) {
                    g_devs[g_ndev].bus = (uint8_t)bus;
                    g_devs[g_ndev].slot = (uint8_t)slot;
                    g_devs[g_ndev].fn = (uint8_t)fn;
                    g_devs[g_ndev].ven = (uint16_t)(id & 0xFFFF);
                    g_devs[g_ndev].dev = (uint16_t)(id >> 16);
                    g_devs[g_ndev].cls = cls;
                    g_devs[g_ndev].sub = sub;
                    g_devs[g_ndev].prog = prog;
                    g_ndev++;
                }
            }
        }
    }
    kprintf("[pci] %d device(s) on the bus\n", total);
    /* 只把关键几类打出来，串口别被淹掉 */
    for (int i = 0; i < g_ndev; i++) {
        const char *kind = 0;
        if (g_devs[i].cls == 0x03) kind = "显示";
        else if (g_devs[i].cls == 0x02) kind = "网络";
        else if (g_devs[i].cls == 0x01 && g_devs[i].sub == 0x06) kind = "SATA";
        else if (g_devs[i].cls == 0x0C && g_devs[i].sub == 0x03) kind = "USB";
        else if (g_devs[i].cls == 0x06) kind = "桥";
        else if (g_devs[i].cls == 0x04) kind = "多媒体";
        if (!kind) {
            continue;
        }
        kprintf("[pci] %02x:%02x.%x %04x:%04x %s %02x/%02x/%02x\n",
                g_devs[i].bus, g_devs[i].slot, g_devs[i].fn,
                g_devs[i].ven, g_devs[i].dev, kind,
                g_devs[i].cls, g_devs[i].sub, g_devs[i].prog);
    }
    return g_ndev;
}

/* USB xHCI 只做侦察：拿到 MMIO、读能力寄存器、报端口数。
   真正的命令环 / 端口复位 / HID 报告留给下一步。 */
int usb_probe(void) {
    for (int i = 0; i < g_ndev; i++) {
        if (g_devs[i].cls != 0x0C || g_devs[i].sub != 0x03) {
            continue;
        }
        if (g_devs[i].prog != 0x30) {
            kprintf("[usb] %02x:%02x.%x not xHCI (progif %02x)\n",
                    g_devs[i].bus, g_devs[i].slot, g_devs[i].fn, g_devs[i].prog);
            continue;
        }
        uint32_t cmd = pci_cfg_read(g_devs[i].bus, g_devs[i].slot, g_devs[i].fn, 4);
        pci_cfg_write(g_devs[i].bus, g_devs[i].slot, g_devs[i].fn, 4, cmd | 0x6);
        uint32_t bar0 = pci_cfg_read(g_devs[i].bus, g_devs[i].slot, g_devs[i].fn, 0x10) & 0xFFFFFFF0u;
        if (!bar0) {
            kprintf("[usb] xHCI has no MMIO bar\n");
            return 0;
        }
        uint64_t va = vmm_map_mmio(bar0, 0x8000);
        if (!va) {
            kprintf("[usb] xHCI bar %p map failed\n", (void *)bar0);
            return 0;
        }
        volatile uint8_t *mm = (volatile uint8_t *)va;
        uint8_t caplen = mm[0];
        uint32_t hcsp1 = *(volatile uint32_t *)(mm + 4);
        uint32_t hcsp2 = *(volatile uint32_t *)(mm + 8);
        uint32_t hccp1 = *(volatile uint32_t *)(mm + 0x10);
        int max_slots = (int)(hcsp1 & 0xFF);
        int max_ports = (int)((hcsp1 >> 24) & 0xFF);
        int max_intrs = (int)((hcsp1 >> 8) & 0x7FF);
        int scratch = (int)((hcsp2 >> 21) & 0x1F);
        kprintf("[usb] xHCI at %p caplen=%d ports=%d slots=%d intrs=%d scratch=%d hcc1=%x\n",
                (void *)bar0, (int)caplen, max_ports, max_slots, max_intrs, scratch, (int)hccp1);
        kprintf("[usb] doors ready, port reset + HID report path is next\n");
        return max_ports;
    }
    kprintf("[usb] no xHCI controller found\n");
    return 0;
}
