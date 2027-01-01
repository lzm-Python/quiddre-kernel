#include "k.h"
#include "io.h"
#include <limine.h>

volatile uint64_t limine_base_revision[3] = LIMINE_BASE_REVISION(3);

static volatile struct limine_hhdm_request hhdm_request = {
    .id = LIMINE_HHDM_REQUEST_ID,
    .revision = 0,
};

/* 第四批：整盘 qfs.img 作为模块被引导器读进内存，ISO 因此自带文件系统 */
static volatile struct limine_module_request module_request = {
    .id = LIMINE_MODULE_REQUEST_ID,
    .revision = 0,
};

/* b131：引导器命令行。真机没法敲键盘，自检开关只能从这里来 */
static volatile struct limine_executable_cmdline_request cmdline_request = {
    .id = LIMINE_EXECUTABLE_CMDLINE_REQUEST_ID,
    .revision = 0,
};

const char *g_cmdline;
static int g_selftest;

const void *g_ramdisk;
uint64_t g_ramdisk_len;

/* ISO 里那张 qfs.img 由引导器读进内存，交给 fsd.qe 当内存盘 */
static void fs_take_module(void) {
    if (module_request.response && module_request.response->module_count > 0) {
        struct limine_file *f = module_request.response->modules[0];
        g_ramdisk = f->address;
        g_ramdisk_len = f->size;
        kprintf("[boot] ramdisk: %s, %lu KiB (given to fsd.qe)\n",
                f->path ? f->path : "?", (unsigned long)(f->size / 1024));
    }
}

/* b131：真机串口常常是开机后才挂上文件，早期内核日志会丢。
 * 桌面稳定运行 5 秒后再复述一遍关键情况，晚挂的串口也能拿到一份。 */
void k_late_report(void) {
    char u[128];
    uva_stats_str(u, (int)sizeof(u));
    kprintf("[QK] 五秒复述：版本 %s，任务 %d 个，%s\n",
            QK_VERSION, sched_count(), u);
}

/* b132：自检模式下允许桌面自己关机，宿主机才做得到"开机-自检-自己关"一键回归 */
int k_selftest(void) {
    return g_selftest;
}

uint64_t hhdm_offset(void) {
    return hhdm_request.response ? hhdm_request.response->offset : 0;
}

static void banner(void) {
    kprintf("\n");
    kprintf("==============================================\n");
    kprintf("  Quiddre Kernel " QK_VERSION " (" QK_CODENAME ")\n");
    kprintf("  page tables, scheduler, syscalls, irq; nothing else\n");
    kprintf("==============================================\n\n");
}

void kmain_main(void) {
    serial_init();
    serial_write("\n[QK] serial console up, 115200 8N1\n");

    if (!LIMINE_BASE_REVISION_SUPPORTED(limine_base_revision)) {
        serial_write("[QK] unsupported limine base revision\n");
        for (;;) {
            cpu_halt();
        }
    }

    fb_init();
    banner();

    kprintf("[boot] physical memory\n");
    pmm_init();
    cow_init(); /* QK 0.3：CoW 的引用表，紧跟物理内存就位 */
    kprintf("[boot] gdt + tss\n");
    gdt_init();
    kprintf("[boot] idt + pic\n");
    idt_init();
    kprintf("[boot] own page tables, switching cr3\n");
    vmm_init();
    heap_init();
    slab_init(); /* QK 0.3：小对象分配器，堆就位后再挂 */
    kprintf("[boot] heap at %p, %lu KiB\n",
            (void *)VMM_HEAP_BASE, (unsigned long)(heap_mapped() / 1024));
    apic_init(); /* 拿不到 MADT 就自己退回 8259 */
    timer_init();
    stackguard_init();
    cap_init();
    acpi_init();
    /* 管道池必须先就位，否则键盘/鼠标驱动那条管道会被 pipe_init 清掉 */
    kfile_init();
    pipe_init();
    shm_init();
    ioport_init();
    ldev_init();
    keyboard_init();
    mouse_init();
    fs_take_module();

    /* b131：留下命令行；带 qk.selftest 就登记成环境变量，
     * 桌面起来后自己跑那几支自证程序，结果走串口。 */
    if (cmdline_request.response && cmdline_request.response->cmdline) {
        g_cmdline = cmdline_request.response->cmdline;
    }
    if (g_cmdline && g_cmdline[0]) {
        kprintf("[boot] cmdline: %s\n", g_cmdline);
        const char *f = g_cmdline;
        int hit = 0;
        while (*f) {
            const char *k = "qk.selftest";
            int i = 0;
            while (k[i] && f[i] == k[i]) {
                i++;
            }
            if (!k[i]) {
                hit = 1;
                break;
            }
            f++;
        }
        if (hit) {
            g_selftest = 1;
            k_env_add("QK_SELFTEST=1");
            kprintf("[boot] 自检开关打开：桌面起来后跑 mtest/cowtest/fdtest/extest\n");
        }
    } else {
        kprintf("[boot] cmdline: (空)\n");
    }

    /* QK 0.3 / MONRO 第一步：命令行写 qk.shell=W|Ma|Ub|Ho（也认 qk_shell=），
       就把壳名塞进环境变量 QK_SHELL，桌面起来时读一次，换一套长相。
       不写就什么都不做，保持原样。 */
    if (g_cmdline && g_cmdline[0]) {
        static const char *keys[2] = { "qk.shell=", "qk_shell=" };
        const char *val = 0;
        for (int ki = 0; ki < 2 && !val; ki++) {
            const char *k = keys[ki];
            const char *f = g_cmdline;
            while (*f) {
                int i = 0;
                while (k[i] && f[i] == k[i]) {
                    i++;
                }
                if (!k[i]) {
                    val = f + i;
                    break;
                }
                f++;
            }
        }
        if (val && val[0]) {
            char *e = 0;
            int n = 0;
            while (val[n] && val[n] != ' ' && val[n] != '\t' && n < 15) {
                n++;
            }
            char *buf = (char *)kmalloc((uint64_t)n + 10);
            if (buf) {
                const char *pre = "QK_SHELL=";
                int i = 0;
                while (pre[i]) {
                    buf[i] = pre[i];
                    i++;
                }
                for (int j = 0; j < n; j++) {
                    char ch = val[j];
                    if (ch >= 'a' && ch <= 'z') {
                        ch = (char)(ch - 'a' + 'A');
                    }
                    buf[i + j] = ch;
                }
                buf[i + n] = 0;
                k_env_add(buf);
                kprintf("[boot] 外壳开关：%s\n", buf);
            }
            (void)e;
        }
    }

    /* b167：qk.autoclick=x,y —— 给桌面一个自动点一次的测试开关。
       点击通路（dsk 命中测试 → 90 号投递 → 画布属主 91 号取）没法靠
       HMP 的鼠标注入复现，就在引导行里塞一个坐标，桌面起来后自己点一下。 */
    if (g_cmdline && g_cmdline[0]) {
        const char *k = "qk.autoclick=";
        const char *f = g_cmdline;
        const char *hit = 0;
        while (*f) {
            int i = 0;
            while (k[i] && f[i] == k[i]) {
                i++;
            }
            if (!k[i]) {
                hit = f + i;
                break;
            }
            f++;
        }
        if (hit && hit[0]) {
            int n = 0;
            while (hit[n] && hit[n] != ' ' && hit[n] != '\t' && n < 15) {
                n++;
            }
            char *buf = (char *)kmalloc((uint64_t)n + 16);
            if (buf) {
                const char *pre = "QK_AUTOCLICK=";
                int i = 0;
                while (pre[i]) {
                    buf[i] = pre[i];
                    i++;
                }
                for (int j = 0; j < n; j++) {
                    buf[i + j] = hit[j];
                }
                buf[i + n] = 0;
                k_env_add(buf);
                kprintf("[boot] 自动点击开关：%s\n", buf);
            }
        }
    }

    /* 第二十一批：网卡只在这里认一次。认到了就起一个自检线程，
     * 认不到整段安静跳过——没有网卡不该影响一台单机桌面。 */
    /* 第二十三批：TLS 的底座先自证——向量对不上，后面握手全是空谈 */
    kprintf("[boot] crypto\n");
    /* QK 0.3：密码学自检跟着 TLS 一起搬进 ring3（tlsd self 里跑） */

    /* b59：先把显卡拿下来。SVGA II 能接手就把画布换到 VRAM，
     * 接不了（QEMU 标准 VGA / 真机独显）就继续用开机那块帧缓冲。 */
    kprintf("[boot] display\n");
    disp_init();
    edid_probe();          /* 只读固件搬来的 EDID，不改模式 */
    kprintf("[boot] pci inventory\n");
    devs_scan();
    /* QK 0.3：把 PCI 设备登记成"可认领的资源"，内核不再替它们写驱动 */
    devow_init();
    kprintf("[boot] usb\n");
    /* b141：xHCI 全权交给 ring3 的 drvusb.qe，内核只保留 PCI 侦察（usb_probe） */
    usb_probe();

    /* b51：网络初始化挪到调度器起来之后——netd.qe 是个 ring3 进程，
     * 调度器还没跑的时候把它拉起来，它连第一行日志都发不出去。 */
    slab_selftest();
    /* QK 0.3 第三刀：mm 区间表上线 + 用户指针统一校验自证 */
    mm_boot_report();
    uva_selftest();
    abi_boot_report();

    kprintf("[boot] interrupts on\n");
    cpu_sti();

    kprintf("[boot] scheduler online\n");
    sched_boot();

    sched_spawn("netd", net_task);
    /* b141：内核不再拉起 usbh，USB 由 drvusb.qe 在 ring3 驱动 */
    if (sched_spawn("init", init_task) < 0) {
        panic("cannot spawn init");
    }
    sched_yield();

    for (;;) {
        sched_sleep(200);
    }
}
