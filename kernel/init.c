#include "k.h"

/*
 * QK 0.2 第十六批：内核只当 init / 监管者
 *
 * 内核里已经没有桌面、没有 shell、没有字符终端。它在开机时按顺序拉起四个 ring3 程序：
 *   fsd.qe     文件服务（ATA + QFS）
 *   kbdsvc.qe  键盘驱动（扫描码 -> "kbd" 字符流）
 *   moused.qe  鼠标驱动（AUX 字节 -> "mouse" 绝对坐标事件）
 *   wm.qe      界面（占屏、画窗口、跑终端）
 * 之后它只做四件事：分页、调度、系统调用、中断。界面挂了它负责再拉起来。
 */

static int g_kbd_tid = -1;
static int g_msd_tid = -1;
static int g_drv_tid = -1;
static int g_wm_tid = -1;
static int g_usb_tid = -1;
static int g_wm_runs;

static int blob_task(const char *name, struct pipe *feed, int feed_fd) {
    uint64_t len = 0;
    const struct kblob *b = kblob_find(name, &len);
    if (!b) {
        kprintf("[init] no built-in image for %s\n", name);
        return -1;
    }
    uint64_t pml4 = 0;
    int t = elf_load_blob(name, b->start, len, &pml4);
    if (t < 0) {
        return -1;
    }
    if (feed) {
        int fd = kfile_give_pipe_at(feed, 0, t, feed_fd);
        if (fd < 0) {
            kprintf("[init] %s: cannot hand over the pipe (%d)\n", name, fd);
        }
    }
    return t;
}

static int dead(int tid) {
    if (tid < 0) {
        return 1;
    }
    int st = sched_state(tid);
    return st == 0 || st == 4;
}

/* b21：命令行版优先——有 kshell.qe 就把屏交给它，没有才回到图形壳 */
static int start_shell(void) {
    uint64_t len = 0;
    if (!kblob_find("kshell.qe", &len)) {
        return -1;
    }
    if (screen_owner() >= 0) {
        screen_release(screen_owner());
    }
    int t = blob_task("kshell.qe", 0, -1);
    if (t < 0) {
        kprintf("[init] kshell.qe did not load\n");
        return -1;
    }
    g_wm_tid = t;
    g_wm_runs++;
    kprintf("[init] kshell.qe -> task %d (run %d), screen is his\n", t, g_wm_runs);
    return 0;
}

static int start_wm(void) {
    if (screen_owner() >= 0) {
        screen_release(screen_owner());
    }
    /* b22：新桌面壳 dsk.qe 优先，没有就退回旧壳 wm.qe */
    uint64_t dlen = 0;
    const char *ui = kblob_find("dsk.qe", &dlen) ? "dsk.qe" : "wm.qe";
    int t = blob_task(ui, 0, -1);
    if (t < 0) {
        kprintf("[init] %s did not load\n", ui);
        return -1;
    }
    g_wm_tid = t;
    g_wm_runs++;
    kprintf("[init] %s -> task %d (run %d), screen is his\n", ui, t, g_wm_runs);
    return 0;
}

/* 同一套内核，两副面孔：DESKTOP=1 编出来是 wm 优先，否则 kshell 优先。
 * 界面挂了两边都自动重拉，内核自己不带 UI。 */
static int start_ui(void) {
#if QK_DESKTOP_FIRST
    if (start_wm() == 0) {
        kprintf("[init] desktop edition ready\n");
        return 0;
    }
    return start_shell();
#else
    if (start_shell() == 0) {
        kprintf("[init] console edition: kshell.qe owns the screen\n");
        return 0;
    }
    return start_wm();
#endif
}

void init_task(void) {
    kprintf("[init] ramdisk %lu KiB -> fsd.qe\n", (unsigned long)(g_ramdisk_len / 1024));
    if (fs_service_start(g_ramdisk, g_ramdisk_len) == 0) {
        for (int i = 0; i < 400 && !fs_ready(); i++) {
            sched_sleep(10);
        }
        kprintf("[init] file service %s\n", fs_ready() ? "ready" : "NOT ready");
    } else {
        kprintf("[init] file service failed to start\n");
    }

    g_kbd_tid = blob_task("kbdsvc.qe", keyboard_pipe(), 3);
    kprintf("[init] kbdsvc.qe -> task %d\n", g_kbd_tid);

    g_msd_tid = blob_task("moused.qe", mouse_pipe(), 3);
    kprintf("[init] moused.qe -> task %d\n", g_msd_tid);

    /* b134：驱动宿主认领键盘。没有这个镜像就退回内核直连的老路 */
    g_drv_tid = blob_task("drvhost.qe", 0, -1);
    kprintf("[init] drvhost.qe -> task %d（认领键盘）\n", g_drv_tid);

    /* b136：USB 控制器探针。只认领 + 读登记位，不碰运行环，跟内核那套并存 */
    g_usb_tid = blob_task("drvusb.qe", 0, -1);
    kprintf("[init] drvusb.qe -> task %d\n", g_usb_tid);

    /* b148：MONO 的 PE 解析器只在自检态拉一次，跑通了解析再谈加载 */
    if (k_selftest()) {
        int mono_tid = blob_task("mono.qe", 0, -1);
        kprintf("[init] mono.qe -> task %d（PE 解析自检）\n", mono_tid);
    }

    if (start_ui() != 0) {
        /* 界面拉不起来也不能崩，内核自己活着等下一次 */
        kprintf("[init] no interface, kernel keeps running headless\n");
    }

    for (;;) {
        if (dead(g_wm_tid)) {
            if (g_wm_runs) {
                kprintf("[init] wm.qe is gone, bringing the interface back\n");
                sched_sleep(200);
            }
            start_ui();
        }
        if (dead(g_kbd_tid)) {
            g_kbd_tid = blob_task("kbdsvc.qe", keyboard_pipe(), 3);
            kprintf("[init] kbdsvc.qe restarted -> task %d\n", g_kbd_tid);
        }
        if (dead(g_drv_tid)) {
            g_drv_tid = blob_task("drvhost.qe", 0, -1);
            kprintf("[init] drvhost.qe restarted -> task %d\n", g_drv_tid);
        }
        if (dead(g_usb_tid)) {
            g_usb_tid = blob_task("drvusb.qe", 0, -1);
            kprintf("[init] drvusb.qe restarted -> task %d\n", g_usb_tid);
        }
        if (dead(g_msd_tid)) {
            g_msd_tid = blob_task("moused.qe", mouse_pipe(), 3);
            kprintf("[init] moused.qe restarted -> task %d\n", g_msd_tid);
        }
        sched_sleep(100);
    }
}
