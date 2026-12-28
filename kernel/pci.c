#include "k.h"
#include "io.h"

/* 第十七批：PCI 枚举（配置空间 0xCF8/0xCFC，只读） */

static uint32_t cfg_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) | (off & 0xFC);
    outl(0xCF8, addr);
    return inl(0xCFC);
}

static void cfg_write32(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v) {
    uint32_t addr = 0x80000000u | ((uint32_t)bus << 16) | ((uint32_t)slot << 11) |
                    ((uint32_t)func << 8) | (off & 0xFC);
    outl(0xCF8, addr);
    outl(0xCFC, v);
}

static int append(char *buf, int max, int n, const char *s) {
    for (int i = 0; s[i] && n < max - 1; i++) {
        buf[n++] = s[i];
    }
    buf[n] = 0;
    return n;
}

static int append_num(char *buf, int max, int n, uint32_t v, int digits) {
    static const char hex[] = "0123456789abcdef";
    for (int d = digits - 1; d >= 0; d--) {
        if (n >= max - 1) {
            break;
        }
        buf[n++] = hex[(v >> (d * 4)) & 0xF];
    }
    buf[n] = 0;
    return n;
}

int pci_scan(char *buf, int max) {
    int n = 0;
    int found = 0;
    buf[0] = 0;
    for (int bus = 0; bus < 8 && n < max - 80; bus++) {
        for (int slot = 0; slot < 32; slot++) {
            for (int func = 0; func < 8; func++) {
                uint32_t v = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0);
                uint16_t vendor = (uint16_t)(v & 0xFFFF);
                if (vendor == 0xFFFF) {
                    if (func == 0) {
                        break;
                    }
                    continue;
                }
                uint32_t cls = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 8);
                n = append(buf, max, n, "PCI ");
                n = append_num(buf, max, n, (uint32_t)bus, 2);
                n = append(buf, max, n, ":");
                n = append_num(buf, max, n, (uint32_t)slot, 2);
                n = append(buf, max, n, ".");
                n = append_num(buf, max, n, (uint32_t)func, 1);
                n = append(buf, max, n, " ");
                n = append_num(buf, max, n, vendor, 4);
                n = append(buf, max, n, ":");
                n = append_num(buf, max, n, (v >> 16) & 0xFFFF, 4);
                n = append(buf, max, n, " class ");
                n = append_num(buf, max, n, (cls >> 24) & 0xFF, 2);
                n = append_num(buf, max, n, (cls >> 16) & 0xFF, 2);
                n = append(buf, max, n, "\n");
                found++;
                if (func == 0 && ((cfg_read((uint8_t)bus, (uint8_t)slot, 0, 0x0C) >> 16) & 0x80) == 0) {
                    break; /* 不是多功能设备 */
                }
            }
        }
    }
    return n;
}

/* 第十九批：找 AHCI 控制器（class 01 / subclass 06 / progIF 01） */
uint64_t pci_find_ahci(uint32_t *ports_out) {
    if (ports_out) {
        *ports_out = 0;
    }
    for (int bus = 0; bus < 8; bus++) {
        for (int slot = 0; slot < 32; slot++) {
            for (int func = 0; func < 8; func++) {
                uint32_t v = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0);
                if ((v & 0xFFFF) == 0xFFFF) {
                    if (func == 0) {
                        break;
                    }
                    continue;
                }
                uint32_t cls = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 8);
                uint32_t klass = (cls >> 24) & 0xFF;
                uint32_t sub = (cls >> 16) & 0xFF;
                uint32_t prog = (cls >> 8) & 0xFF;
                if (klass == 0x01 && sub == 0x06 && prog == 0x01) {
                    /* BAR5 = ABAR，64 位 */
                    uint32_t lo = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0x24);
                    uint32_t hi = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0x28);
                    uint64_t abar = (uint64_t)(lo & 0xFFFFFFF0u) | ((uint64_t)hi << 32);
                    /* 关键：打开 Memory Space + Bus Master，否则 DMA 取不到命令表 */
                    uint32_t cmd = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0x04);
                    kprintf("[pci] ahci cmd_reg=%x", cmd & 0xFFFFu);
                    if ((cmd & 0x6u) != 0x6u) {
                        cfg_write32((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0x04, cmd | 0x6u);
                        cmd = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0x04);
                        kprintf("[pci] ahci cmd_reg now=%x", cmd & 0xFFFFu);
                    }
                    return abar;
                }
                if (func == 0 && ((cfg_read((uint8_t)bus, (uint8_t)slot, 0, 0x0C) >> 16) & 0x80) == 0) {
                    break;
                }
            }
        }
    }
    return 0;
}

/* 第二十一批：网卡要自己读配置空间，把底层的两个函数露出来。
 * 上层（net.c）不重复实现 0xCF8/0xCFC 那一套，PCI 的事只住在 pci.c。 */
uint32_t pci_cfg_read(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off) {
    return cfg_read(bus, slot, func, off);
}

void pci_cfg_write(uint8_t bus, uint8_t slot, uint8_t func, uint8_t off, uint32_t v) {
    cfg_write32(bus, slot, func, off, v);
}

/* 找一块以太网卡：优先点名 e1000 家族，认不出来就退到"Intel 的 class 02"。
 * 只认 Intel 是有意的——驱动只写了一份 e1000，把 Realtek 认进来只会白跑。 */
int pci_find_nic(struct pci_dev *out) {
    static const uint16_t ids[] = {0x100E, 0x100F, 0x1015, 0x10D3, 0x10F6, 0x1533, 0x153A, 0x15B8};
    int have_fallback = 0;
    struct pci_dev fb;
    for (int bus = 0; bus < 8; bus++) {
        for (int slot = 0; slot < 32; slot++) {
            for (int func = 0; func < 8; func++) {
                uint32_t v = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0);
                uint16_t vendor = (uint16_t)(v & 0xFFFF);
                if (vendor == 0xFFFF) {
                    if (func == 0) {
                        break;
                    }
                    continue;
                }
                uint16_t device = (uint16_t)((v >> 16) & 0xFFFF);
                uint32_t cls = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 8);
                int ethernet = (((cls >> 24) & 0xFF) == 0x02 && ((cls >> 16) & 0xFF) == 0x00);
                /* b144：8139 也进这张"认得的网卡"名单，否则 netd 永远看不见它，
                   I/O 版驱动只能一直留在内核里兜底 */
                int named = (vendor == 0x8086) || (vendor == 0x10EC && device == 0x8139);
                if (named) {
                    for (unsigned i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
                        if (device == ids[i]) {
                            goto take;
                        }
                    }
                }
                if (ethernet && named && !have_fallback) {
                    have_fallback = 1;
                    fb.bus = (uint8_t)bus;
                    fb.slot = (uint8_t)slot;
                    fb.func = (uint8_t)func;
                    fb.vendor = vendor;
                    fb.device = device;
                }
                if (func == 0 && ((cfg_read((uint8_t)bus, (uint8_t)slot, 0, 0x0C) >> 16) & 0x80) == 0) {
                    break;
                }
                continue;
            take:
                out->bus = (uint8_t)bus;
                out->slot = (uint8_t)slot;
                out->func = (uint8_t)func;
                out->vendor = vendor;
                out->device = device;
                for (int b = 0; b < 6; b++) {
                    out->bar[b] = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, (uint8_t)(0x10 + b * 4));
                }
                return 1;
            }
        }
    }
    if (have_fallback) {
        *out = fb;
        for (int b = 0; b < 6; b++) {
            out->bar[b] = cfg_read(fb.bus, fb.slot, fb.func, (uint8_t)(0x10 + b * 4));
        }
        return 1;
    }
    return 0;
}

/* Realtek 8139：老机器、QEMU 默认网卡。8139B/C/D 共用一个 device id，
 * 这里只按 0x8139 认，别的 810x 家族寄存器不一样，不硬套。 */
int pci_find_rtl(struct pci_dev *out) {
    for (int bus = 0; bus < 8; bus++) {
        for (int slot = 0; slot < 32; slot++) {
            for (int func = 0; func < 8; func++) {
                uint32_t v = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func, 0);
                if ((v & 0xFFFF) == 0xFFFF) {
                    if (func == 0) {
                        break;
                    }
                    continue;
                }
                if ((v & 0xFFFF) != 0x10EC || ((v >> 16) & 0xFFFF) != 0x8139) {
                    continue;
                }
                out->bus = (uint8_t)bus;
                out->slot = (uint8_t)slot;
                out->func = (uint8_t)func;
                out->vendor = (uint16_t)(v & 0xFFFF);
                out->device = (uint16_t)((v >> 16) & 0xFFFF);
                for (int i = 0; i < 6; i++) {
                    out->bar[i] = cfg_read((uint8_t)bus, (uint8_t)slot, (uint8_t)func,
                                           (uint8_t)(0x10 + i * 4));
                }
                return 1;
            }
        }
    }
    return 0;
}
