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
    keyboard_init();
    mouse_init();
    fs_take_module();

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
    usb_probe();
    int usb_devs = usb_hid_init();
    (void)usb_devs;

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
    if (usb_devs > 0) {
        sched_spawn("usbh", usb_task);
    }
    if (sched_spawn("init", init_task) < 0) {
        panic("cannot spawn init");
    }
    sched_yield();

    for (;;) {
        sched_sleep(200);
    }
}
