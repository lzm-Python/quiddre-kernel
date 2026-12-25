#include "k.h"
#include "io.h"
#include "../include/qkfs.h"

/*
 * QK 0.2 第十批：文件服务的内核侧客户端
 *
 * 内核里已经没有 ATA 端口编程，也没有 QFS 的磁盘布局了。它们搬到了 ring3 的
 * fsd.qe。内核这边只剩四件事：
 *   1. 起服务：把内嵌的 fsd.qe 装进一个独立地址空间，塞给它两条管道和一块窗口
 *   2. 发请求：一条 44 字节的请求记录走 req 管道
 *   3. 等答复：轮询 rep 管道（内核上下文不能"阻塞"，只能开着中断自旋）
 *   4. 搬数据：文件内容走那块 64 KiB 共享窗口，物理页两边都能摸到
 *
 * qfs_* 这套 API 名字保持不变，所以 gui.c / elf.c / file.c 不用重写——
 * 换掉的只是实现：从"直接读盘"变成"问服务"。
 */

#define FS_WIN_VA   0x5000000ull
#define FS_WIN_PGS  16                 /* 64 KiB 窗口 */
#define FS_WIN_BYTES (FS_WIN_PGS * 4096u)
#define FS_MOD_VA   0x6000000ull       /* ISO 里的 qfs.img 模块，喂给服务当内存盘 */

/* 请求/答复结构的定义搬到 include/qkfs.h，四处共用一份 */


extern char _binary_fsd_qe_start[];
extern char _binary_fsd_qe_end[];

static uint64_t g_win[FS_WIN_PGS];

/* 第十九批：AHCI 交给 ring3 的窗口与 DMA 区 */
#define AHCI_ABAR_VA 0x7000000ull
#define AHCI_DMA_VA  0x7100000ull
#define AHCI_DMA_PGS 6
static struct ahci_share g_ahci;
static uint64_t g_ahci_dma[AHCI_DMA_PGS];

static struct pipe *g_req;
static struct pipe *g_rep;
static int g_ready;
static int g_backend;
static struct qfs_entry g_table[FS_MAX_FILES];
static uint32_t g_files, g_total, g_used;
static char g_model[41];
static uint8_t g_rx[256];
static uint32_t g_rx_len;

/* 窗口是 16 张独立物理页，不一定连续：所有访问都必须按页算，不能当成一整块 */
static void win_write(uint32_t off, const void *src, uint32_t len) {
    const uint8_t *s = (const uint8_t *)src;
    for (uint32_t i = 0; i < len; i++) {
        uint32_t o = off + i;
        uint8_t *p = (uint8_t *)(g_win[o / 4096] + hhdm_offset());
        p[o % 4096] = s[i];
    }
}

static void win_read(uint32_t off, void *dst, uint32_t len) {
    uint8_t *d = (uint8_t *)dst;
    for (uint32_t i = 0; i < len; i++) {
        uint32_t o = off + i;
        const uint8_t *p = (const uint8_t *)(g_win[o / 4096] + hhdm_offset());
        d[i] = p[o % 4096];
    }
}

/* ---------- 请求/答复 ---------- */

static void rx_reset(void) { g_rx_len = 0; }

static int rx_take(struct qk_fsrep *out) {
    if (g_rx_len < sizeof(struct qk_fsrep)) {
        return 0;
    }
    for (unsigned i = 0; i < sizeof(struct qk_fsrep); i++) {
        ((uint8_t *)out)[i] = g_rx[i];
    }
    for (uint32_t i = sizeof(struct qk_fsrep); i < g_rx_len; i++) {
        g_rx[i - sizeof(struct qk_fsrep)] = g_rx[i];
    }
    g_rx_len -= sizeof(struct qk_fsrep);
    return 1;
}

/* 内核上下文里的"等待"：开中断 hlt，让定时器和 fsd 都能跑 */
/* b58：开机那次 INFO 要等 fsd 扫完磁盘，没盘时 PIO 探测能磨到 4 s 以上，
 * 4 s 的通用期限会把整个文件服务判死（书签/历史跟着全部落不了盘）。
 * 默认 4 s，开机 INFO 期间临时放宽到 12 s。 */
static int g_wait_ms = 4000;

static int fs_wait(struct qk_fsrep *rep) {
    uint64_t start = timer_ticks();
    for (;;) {
        if (rx_take(rep)) {
            return 0;
        }
        int n = pipe_read(g_rep, g_rx + g_rx_len, sizeof(g_rx) - g_rx_len);
        if (n > 0) {
            g_rx_len += (uint32_t)n;
            continue;
        }
        if ((int)(timer_ticks() - start) > g_wait_ms) {
            kprintf("[fs] service timeout\n");
            return -1;
        }
        __asm__ volatile("sti; hlt" : : : "memory");
    }
}

static int fs_call2(uint32_t op, const char *name, uint32_t off, uint32_t len,
                    const void *in, void *out, struct qk_fsrep *rep_out) {
    if (!g_ready) {
        return -1;
    }
    struct qk_fsreq q;
    uint8_t *qp = (uint8_t *)&q;
    for (unsigned i = 0; i < sizeof(q); i++) {
        qp[i] = 0;
    }
    q.op = op;
    q.off = off;
    q.len = len;
    if (name) {
        int i = 0;
        for (; name[i] && i < 39; i++) {
            q.name[i] = name[i];
        }
        q.name[i] = 0;
    }
    if (in && len) {
        if (len > FS_WIN_BYTES) {
            return -2;
        }
        win_write(0, in, len);
    }
    rx_reset();
    int wrote = 0;
    uint64_t start = timer_ticks();
    while (wrote < (int)sizeof(q)) {
        int n = pipe_write(g_req, qp + wrote, sizeof(q) - wrote);
        if (n > 0) {
            wrote += n;
            continue;
        }
        if (timer_ticks() - start > 4000) {
            return -3;
        }
        __asm__ volatile("sti; hlt" : : : "memory");
    }

    struct qk_fsrep rep;
    if (fs_wait(&rep) != 0) {
        return -4;
    }
    if (rep_out) {
        *rep_out = rep;
    }
    if (rep.status < 0) {
        return rep.status;
    }
    if (out && rep.len) {
        uint32_t n = rep.len < len ? rep.len : len;
        win_read(0, out, n);
    }
    return (int)rep.len;
}

/* 只有 fs_list 用得到它，别处一律走 fs_call2 */
static int fs_call(uint32_t op, const char *name, uint32_t off, uint32_t len,
                   const void *in, void *out) {
    struct qk_fsrep rep;
    return fs_call2(op, name, off, len, in, out, &rep);
}

static void fs_refresh_info(struct qk_fsrep *rep) {
    g_files = rep->files;
    g_total = rep->total;
    g_used = rep->used;
    for (int i = 0; i < 41; i++) {
        g_model[i] = rep->model[i];
    }
}

static int fs_list(void) {
    int rc = fs_call(QK_FS_LIST, 0, 0, 0, 0, 0);
    if (rc < 0) {
        return rc;
    }
    win_read(0, g_table, sizeof(g_table));
    return 0;
}

/* ---------- 起服务 ---------- */

static int fs_map_window(uint64_t pml4, uint64_t va) {
    for (int i = 0; i < FS_WIN_PGS; i++) {
        if (!g_win[i]) {
            g_win[i] = pmm_alloc_page();
            if (!g_win[i]) {
                return -1;
            }
        }
        vmm_map_user_shared(pml4, va + (uint64_t)i * 4096, g_win[i]);
    }
    return 0;
}

static void fs_map_ahci(uint64_t pml4) {
    g_ahci.abar_va = 0;
    kprintf("[fs] probe: scanning pci for AHCI\n");
    uint32_t ports = 0;
    uint64_t abar = pci_find_ahci(&ports);
    if (!abar) {
        kprintf("[fs] no AHCI controller, staying on PIO\n");
        return;
    }
    /* 寄存器窗口：8 KiB，两页，用户可见、关缓存 */
    uint64_t start = abar & ~0xFFFull;
    for (int i = 0; i < 2; i++) {
        vmm_map_user_flags(pml4, AHCI_ABAR_VA + (uint64_t)i * 4096, start + (uint64_t)i * 4096,
                           VMM_UP_RW | VMM_UP_NX | VMM_UP_PCD);
    }
    /* DMA 区：命令列表 / FIS / 命令表 / 4 页数据 */
    for (int i = 0; i < AHCI_DMA_PGS; i++) {
        uint64_t pg = pmm_alloc_page();
        if (!pg) {
            kprintf("[fs] no memory for AHCI DMA area\n");
            return;
        }
        g_ahci_dma[i] = pg;
        for (int k = 0; k < 1024; k++) {
            ((uint8_t *)(pg + hhdm_offset()))[k] = 0;
        }
        vmm_map_user_flags(pml4, AHCI_DMA_VA + (uint64_t)i * 4096, pg,
                           VMM_UP_RW | VMM_UP_NX | VMM_UP_PCD);
    }
    g_ahci.abar_va = (uint32_t)AHCI_ABAR_VA;
    g_ahci.clb_phys = (uint32_t)g_ahci_dma[0];
    g_ahci.fis_phys = (uint32_t)g_ahci_dma[1];
    g_ahci.cmdtbl_phys = (uint32_t)(g_ahci_dma[1] + 256);
    for (int i = 0; i < 4; i++) {
        g_ahci.data_phys[i] = (uint32_t)g_ahci_dma[2 + i];
    }
    g_ahci.data_va = (uint32_t)(AHCI_DMA_VA + 2 * 4096);
    g_ahci.ports = ports;
    g_ahci.version = 0;
    kprintf("[fs] AHCI at %p -> %p, dma %p\n", (void *)abar, (void *)AHCI_ABAR_VA, (void *)AHCI_DMA_VA);
}

const struct ahci_share *fs_ahci_share(void) { return &g_ahci; }

int fs_service_start(const void *ramdisk, uint64_t ramdisk_len) {
    uint64_t blob_len = (uint64_t)(_binary_fsd_qe_end - _binary_fsd_qe_start);
    if (blob_len < 64) {
        kprintf("[fs] no embedded fsd.qe\n");
        return -1;
    }
    g_req = pipe_create();
    pipe_add_writer(g_req);
    pipe_add_reader(g_req);
    g_rep = pipe_create();
    pipe_add_writer(g_rep);
    pipe_add_reader(g_rep);

    uint64_t pml4 = 0;
    int t = elf_load_blob_hold("fsd", (const uint8_t *)_binary_fsd_qe_start, blob_len, &pml4, 1);
    if (t < 0) {
        kprintf("[fs] cannot load fsd.qe\n");
        return -1;
    }
    fs_map_ahci(pml4);
    if (fs_map_window(pml4, FS_WIN_VA) != 0) {
        kprintf("[fs] no memory for the window\n");
        return -1;
    }
    if (ramdisk && ramdisk_len) {
        const uint8_t *r = (const uint8_t *)ramdisk;
        uint64_t pgs = (ramdisk_len + 4095) / 4096;
        for (uint64_t i = 0; i < pgs; i++) {
            uint64_t va = (uint64_t)r + i * 4096;
            uint64_t phys = vmm_user_phys(va);
            if (!phys && va >= hhdm_offset()) {
                phys = va - hhdm_offset();
            }
            if (!phys) {
                break;
            }
            vmm_map_user_shared(pml4, FS_MOD_VA + i * 4096, phys);
        }
        kprintf("[fs] ramdisk %lu KiB mapped at %p\n",
                (unsigned long)(ramdisk_len / 1024), (void *)FS_MOD_VA);
    }
    /* 两条管道：fd 3 读请求，fd 4 写答复 */
    kfile_give_pipe_at(g_req, 0, t, 3);
    kfile_give_pipe_at(g_rep, 1, t, 4);
    kprintf("[fs] fsd.qe running as task %d, window %lu KiB\n",
            t, (unsigned long)(FS_WIN_BYTES / 1024));
    sched_go(t); /* fd 3/4 已经安置好，现在才让 fsd 跑 */

    g_ready = 1;
    struct qk_fsrep rep;
    /* b58：没插盘的时候 fsd 的 PIO 探测能磨好几秒，主机一忙就顶到期限外。
     * 失败不代表服务死了，只是这一问没赶上 —— 重问几次再下结论。 */
    int rc = -4;
    for (int attempt = 0; attempt < 3; attempt++) {
        g_wait_ms = 12000;
        rc = fs_call2(QK_FS_INFO, 0, ramdisk_len ? 1u : 0u, (uint32_t)ramdisk_len, 0, 0, &rep);
        g_wait_ms = 4000;
        if (rc >= 0) {
            break;
        }
        kprintf("[fs] no answer yet (rc %d), retry %d\n", rc, attempt + 1);
        sched_sleep(100);
    }
    if (rc < 0) {
        kprintf("[fs] fsd did not answer (rc %d)\n", rc);
        g_ready = 0;
        return -1;
    }
    fs_refresh_info(&rep);
    g_backend = QFS_ATA;
    fs_list();
    kprintf("[fs] service ready: %s, %lu files, %lu of %lu sectors used\n",
            g_model[0] ? g_model : "no disk", (unsigned long)g_files,
            (unsigned long)g_used, (unsigned long)g_total);
    return 0;
}

/* ---------- 原来 qfs.c 的那套 API，现在全是 RPC ---------- */

int qfs_mounted(void) { return g_ready && g_backend != QFS_NONE; }

/* b21：把表里的文件名按 "名字 大小\n" 抄出来，给上层的 shell 做 ls。
 * 表本身在内核里（fsd.qe 起来时整表读进 g_table），所以不用再走一次 RPC。 */
int qfs_list_names(char *buf, int max) {
    int n = 0;
    if (!g_ready || !buf || max <= 0) {
        return 0;
    }
    for (uint32_t i = 0; i < g_files && i < FS_MAX_FILES; i++) {
        const char *nm = g_table[i].name;
        if (!nm[0]) {
            continue;
        }
        int ln = 0;
        while (ln < 39 && nm[ln]) {
            ln++;
        }
        if (n + ln + 14 >= max) {
            break;
        }
        for (int k = 0; k < ln; k++) {
            buf[n++] = nm[k];
        }
        buf[n++] = ' ';
        uint32_t sz = g_table[i].size;
        char tmp[12];
        int tl = 0;
        if (sz == 0) {
            tmp[tl++] = '0';
        }
        while (sz > 0) {
            tmp[tl++] = (char)('0' + (sz % 10));
            sz /= 10;
        }
        while (tl > 0) {
            buf[n++] = tmp[--tl];
        }
        buf[n++] = '\n';
    }
    return n;
}

int qfs_backend(void) { return g_backend; }
uint32_t qfs_files(void) { return g_files; }
uint32_t qfs_total_sectors(void) { return g_total; }
uint32_t fs_used_sectors(void) { return g_used; }
const char *fs_model(void) { return g_model; }
uint32_t fs_sectors(void) { return g_total; }
int fs_ready(void) { return g_ready; }

/* 第十八批收尾：qfs_* 薄壳已全部删除，内核里没有任何代码再去翻文件表。
 * fs 的一切都走 fsd.qe，内核只负责开服务、传窗口、收答复。 */
