/* QK 0.2 第十批：用户态文件服务 fsd.qe
 *
 * 从内核搬出来的东西全在这里：ATA PIO 的端口编程、QFS 的超级块/文件表/
 * 写路径/格式化。内核现在只会发 44 字节的请求，再用 64 KiB 窗口搬数据。
 *
 * 端口能直接 in/out，是因为内核在 TSS 里给 ring3 开了 0x1F0..0x1F7 和
 * 0x3F6..0x3F7 的 IO 位图——这是"驱动搬出去"的物理前提。
 */
#include "qkfs.h"
#include "libc.h"

#define ATA_DATA   0x1F0
#define ATA_ERROR  0x1F1
#define ATA_SECCNT 0x1F2
#define ATA_LBA0   0x1F3
#define ATA_LBA1   0x1F4
#define ATA_LBA2   0x1F5
#define ATA_DRIVE  0x1F6
#define ATA_STATUS 0x1F7
#define ATA_CMD    0x1F7
#define ATA_CTRL   0x3F6

#define ST_ERR 0x01
#define ST_DRQ 0x08
#define ST_DF  0x20
#define ST_BSY 0x80

#define QFS_MAGIC     0x31534651u
#define QFS_TABLE_SEC 1
#define QFS_TABLE_LEN 64 /* b20：表 512 项 x 64 B = 32 KiB */
#define QFS_MAX_FILES 512
#define QFS_DATA_SEC  128

#define WIN_VA  ((volatile unsigned char *)0x5000000)
#define WIN_BYTES (64u * 1024u)
#define MOD_VA ((const unsigned char *)0x6000000)

/* 和 kernel/fsrpc.c 里的结构逐字节一致 */
/* fsreq/fsrep 的定义在 include/qkfs.h 里，四处共用一份 */
struct qfs_entry {
    char name[40];
    unsigned int start, size, flags, reserved[3];
};
struct qfs_super {
    unsigned int magic, version, block_size, file_count;
    unsigned int table_sector, data_sector, total_sectors, reserved[3];
};



/* 写权限占位符：等能力位做完之前，只有带这个口令的请求能动盘 */
/* 第十七批：不再写死口令，开机向内核领一个随机授权字，只有 fsd/wm/init 领得到 */
static unsigned int g_admin;

static inline unsigned char inb(unsigned short port) {
    unsigned char r;
    __asm__ volatile("inb %1, %0" : "=a"(r) : "Nd"(port));
    return r;
}
static inline void outb(unsigned short port, unsigned char v) {
    __asm__ volatile("outb %0, %1" : : "a"(v), "Nd"(port));
}
static inline unsigned short inw(unsigned short port) {
    unsigned short r;
    __asm__ volatile("inw %1, %0" : "=a"(r) : "Nd"(port));
    return r;
}
static inline void outw(unsigned short port, unsigned short v) {
    __asm__ volatile("outw %0, %1" : : "a"(v), "Nd"(port));
}

static struct qfs_super g_sb;
static struct qfs_entry g_table[QFS_MAX_FILES];
static unsigned char g_sec[512] __attribute__((aligned(16)));
static int g_present;
static int g_backend; /* 0 无 1 ata 2 ramdisk */
static char g_model[41];
static unsigned int g_sectors;
static unsigned int g_ata_sec;   /* 真实盘扇区数：QFS 镜像的 total 会盖掉 g_sectors，配置扇区不能跟着漂 */
static unsigned int g_mod_len;

/* ---------------- ATA PIO ---------------- */

static void delay400(void) {
    for (int i = 0; i < 4; i++) {
        (void)inb(ATA_CTRL);
    }
}

static int wait_status(unsigned char mask, unsigned char want, unsigned int spins) {
    for (unsigned int i = 0; i < spins; i++) {
        unsigned char s = inb(ATA_STATUS);
        if (s == 0xFF) {
            return -1;
        }
        if ((s & ST_BSY) == 0) {
            if (s & (ST_ERR | ST_DF)) {
                return -2;
            }
            if ((s & mask) == want) {
                return 0;
            }
        }
    }
    return -3;
}

static int ata_init(void) {
    g_present = 0;
    outb(ATA_DRIVE, 0xA0);
    delay400();
    outb(ATA_SECCNT, 0);
    outb(ATA_LBA0, 0);
    outb(ATA_LBA1, 0);
    outb(ATA_LBA2, 0);
    outb(ATA_CMD, 0xEC);
    delay400();
    if (inb(ATA_STATUS) == 0) {
        return 0;
    }
    if (wait_status(0, 0, 200000) < 0) {
        return 0;
    }
    if (inb(ATA_LBA1) != 0 || inb(ATA_LBA2) != 0) {
        return 0;
    }
    if (wait_status(ST_DRQ, ST_DRQ, 200000) < 0) {
        return 0;
    }
    unsigned char id[512];
    for (int i = 0; i < 256; i++) {
        unsigned short w = inw(ATA_DATA);
        id[i * 2] = (unsigned char)(w & 0xFF);
        id[i * 2 + 1] = (unsigned char)(w >> 8);
    }
    for (int i = 0; i < 20; i++) {
        g_model[i * 2] = (char)id[54 + i * 2 + 1];
        g_model[i * 2 + 1] = (char)id[54 + i * 2];
    }
    g_model[40] = 0;
    for (int i = 39; i >= 0 && g_model[i] == ' '; i--) {
        g_model[i] = 0;
    }
    unsigned int lo = (unsigned int)id[120] | ((unsigned int)id[121] << 8) |
                      ((unsigned int)id[122] << 16) | ((unsigned int)id[123] << 24);
    unsigned int hi = (unsigned int)id[124] | ((unsigned int)id[125] << 8) |
                      ((unsigned int)id[126] << 16) | ((unsigned int)id[127] << 24);
    /* words 124-127 不是容量，只有 120-123 才是 LBA28 扇区数；
       之前 hi 优先，读出来是 224MB 这种假容量，盘尾地址直接越界 */
    g_sectors = lo ? lo : hi;
    g_ata_sec = g_sectors;
    g_present = 1;
    return 1;
}

static int ata_read512(unsigned int lba) {
    if (!g_present) {
        return -1;
    }
    if (wait_status(0, 0, 200000) < 0) {
        return -2;
    }
    outb(ATA_DRIVE, (unsigned char)(0xE0 | ((lba >> 24) & 0x0F)));
    delay400();
    outb(ATA_SECCNT, 1);
    outb(ATA_LBA0, (unsigned char)(lba & 0xFF));
    outb(ATA_LBA1, (unsigned char)((lba >> 8) & 0xFF));
    outb(ATA_LBA2, (unsigned char)((lba >> 16) & 0xFF));
    outb(ATA_CMD, 0x20);
    if (wait_status(ST_DRQ, ST_DRQ, 200000) < 0) {
        return -3;
    }
    for (int i = 0; i < 256; i++) {
        unsigned short w = inw(ATA_DATA);
        g_sec[i * 2] = (unsigned char)(w & 0xFF);
        g_sec[i * 2 + 1] = (unsigned char)(w >> 8);
    }
    return 0;
}

static int ata_write512(unsigned int lba) {
    if (!g_present) {
        return -1;
    }
    if (wait_status(0, 0, 200000) < 0) {
        return -2;
    }
    outb(ATA_DRIVE, (unsigned char)(0xE0 | ((lba >> 24) & 0x0F)));
    delay400();
    outb(ATA_SECCNT, 1);
    outb(ATA_LBA0, (unsigned char)(lba & 0xFF));
    outb(ATA_LBA1, (unsigned char)((lba >> 8) & 0xFF));
    outb(ATA_LBA2, (unsigned char)((lba >> 16) & 0xFF));
    outb(ATA_CMD, 0x30);
    if (wait_status(ST_DRQ, ST_DRQ, 200000) < 0) {
        return -3;
    }
    for (int i = 0; i < 256; i++) {
        unsigned short w = (unsigned short)(g_sec[i * 2] | (g_sec[i * 2 + 1] << 8));
        outw(ATA_DATA, w);
    }
    if (wait_status(0, 0, 200000) < 0) {
        return -4;
    }
    return 0;
}


/* ---------------- AHCI：VMware/新机器上的真盘 ---------------- */
/* 内核把寄存器窗口映射到 0x7000000、DMA 区到 0x7100000，物理地址通过 sys_ahci 交下来。
 * 结构必须和 kernel/k.h 的 struct ahci_share 一致。 */
struct ahci_share {
    unsigned int abar_va;
    unsigned int clb_phys;
    unsigned int fis_phys;
    unsigned int cmdtbl_phys;
    unsigned int data_phys[4];
    unsigned int data_va;
    unsigned int ports;
    unsigned int version;
};

#define AHCI_GHC 0x04
#define AHCI_PI  0x0C
#define AHCI_VS  0x10
#define AHCI_P   0x100

#define AHCI_VA_CLB  ((volatile unsigned int *)0x7100000)
#define AHCI_VA_FIS  ((volatile unsigned char *)0x7101000)
#define AHCI_VA_TBL  ((volatile unsigned char *)0x7101100)
#define AHCI_VA_DATA ((unsigned char *)0x7102000)

static int g_ahci_port = -1;
static volatile unsigned int *g_ab;
static unsigned int g_cmdtbl_pa;
static unsigned int g_data_pa[4];

static unsigned int ahci_r(unsigned int off) { return g_ab[off / 4]; }
static void ahci_w(unsigned int off, unsigned int v) {
    g_ab[off / 4] = v;
    __asm__ volatile("mfence" ::: "memory");
}

/* 发一条 ATA 命令：nsec 扇区，write 0/1，数据在 0x7102000 起的 16 KiB 里 */
/* mode: 0 = 读写（write 决定方向）, 1 = IDENTIFY, 2 = FLUSH CACHE EXT */
static int ahci_issue(unsigned int lba, unsigned int nsec, int write, int mode) {
    int is_identify = (mode == 1);
    int is_flush = (mode == 2);
    if (g_ahci_port < 0) {
        return -1;
    }
    unsigned int base = AHCI_P * (unsigned int)(g_ahci_port + 1);
    /* 上一单还没落地时先等它落地：VMware 有时 CI 清得比 STATUS 慢，
       一上来就判死会让后面每一单都失败。 */
    for (int i = 0; i < 500000; i++) {
        if ((ahci_r(base + 0x38) & 1u) == 0) {
            break;
        }
        if (i > 499000) {
            printf("[fsd] ahci busy ci=%x tfd=%x\n", ahci_r(base + 0x38), ahci_r(base + 0x20));
            return -2;
        }
    }
    {
        unsigned int tfd = ahci_r(base + 0x20);
        if (tfd & 0x21u) {
            ahci_w(base + 0x20, tfd & 0x21u); /* ERR/DF 写 1 清 */
        }
    }
    for (int i = 0; i < 256; i++) {
        AHCI_VA_FIS[i] = 0;
    }
    /* cf 与 tb 是同一块内存（命令表）。以前先写 cf 再清 tb，会把 FIS 抹成全 0，
       HBA 收到空 FIS 直接 ABRT 且 CI 不清。这里只保留一份指针。 */
    volatile unsigned char *cf = (volatile unsigned char *)(unsigned long)0x7101100;
    for (int i = 0; i < 256; i++) {
        cf[i] = 0;
    }
    cf[0] = 0x27;   /* FIS: host to device */
    cf[1] = 0x80;   /* command */
    if (is_identify) {
        cf[2] = 0xEC;
        cf[12] = 0;
        cf[13] = 0;
    } else if (is_flush) {
        /* 别拿 WRITE DMA EXT 凑数：扇区数写 0 等于让盘写 64K 个扇区，
           VMware 直接 ABRT。要刷盘就发 FLUSH CACHE EXT。 */
        cf[2] = 0xEA;
        cf[12] = 0;
        cf[13] = 0;
    } else {
        cf[2] = write ? 0x35 : 0x25; /* WRITE/READ DMA EXT */
        cf[4] = (unsigned char)(lba & 0xFF);
        cf[5] = (unsigned char)((lba >> 8) & 0xFF);
        cf[6] = (unsigned char)((lba >> 16) & 0xFF);
        cf[8] = (unsigned char)((lba >> 24) & 0xFF);
        cf[9] = (unsigned char)((lba >> 32) & 0xFF);
        cf[10] = (unsigned char)((lba >> 40) & 0xFF);
        cf[12] = (unsigned char)(nsec & 0xFF);
        cf[13] = (unsigned char)((nsec >> 8) & 0xFF);
    }
    cf[7] = 0xE0; /* FLUSH 用 0xE0 唯一成功，统一之 */

    /* 命令表布局：CFIS 在 0x00，ACMD 在 0x40，PRDT 在 0x80。cf 即 FIS 区本身，无需复制 */
    unsigned int bytes = is_identify ? 512u : (is_flush ? 0u : nsec * 512u);
    unsigned int off = 0;
    int idx = 0;
    while (off < bytes && idx < 4) {
        unsigned int chunk = bytes - off;
        if (chunk > 4096u) {
            chunk = 4096u;
        }
        volatile unsigned int *pr = (volatile unsigned int *)((unsigned long)0x7101100 + 0x80 + idx * 16);
        pr[0] = g_data_pa[idx];
        pr[1] = 0;
        pr[2] = 0;
        pr[3] = chunk - 1;
        off += chunk;
        idx++;
    }

    /* 命令头 */
    /* 命令头：CFL/W 和 PRDTL 都在第一个 DWORD 里，PRDTL 占高 16 位 */
    AHCI_VA_CLB[0] = 5u | (write && !is_identify ? (1u << 6) : 0u) | ((unsigned int)idx << 16);
    AHCI_VA_CLB[1] = 0;                       /* PRDBC，由控制器回填 */
    AHCI_VA_CLB[2] = g_cmdtbl_pa;             /* CTBA */
    AHCI_VA_CLB[3] = 0;                       /* CTBAU */
    __asm__ volatile("mfence" ::: "memory");
    for (int i = 0; i < 2000000; i++) {
        if ((ahci_r(base + 0x20) & 0x80u) == 0) {
            break;
        }
    }
    ahci_w(base + 0x38, 1u); /* CI slot 0 */

    /* 完成条件必须是 CI 清空「而且」BSY 落下。只看 CI 会在 VMware 上
       提前放行：那时命令还没真正写下去，PRDBC 是 0，表根本没落盘。 */
    for (int i = 0; i < 3000000; i++) {
        unsigned int tfd = ahci_r(base + 0x20);
        if (tfd & 0x01u) {
            printf("[fsd] ahci err tfd=%x ci=%x serr=%x is=%x cmd=%x mode=%d wr=%d\n",
                   tfd, ahci_r(base + 0x38), ahci_r(base + 0x30),
                   ahci_r(base + 0x10), ahci_r(base + 0x28), mode, write);
            return -3;
        }
        if ((ahci_r(base + 0x38) & 1u) == 0 && (tfd & 0x80u) == 0) {
            break;
        }
        if (i > 2990000) {
            printf("[fsd] ahci timeout tfd=%x ci=%x\n", ahci_r(base + 0x20), ahci_r(base + 0x38));
            return -4;
        }
    }
    {
        printf("[fsd] done tfd=%x ci=%x prdbc=%x hdr=%x/%x prdt=%x:%x:%x\n",
               ahci_r(base + 0x20), ahci_r(base + 0x38), AHCI_VA_CLB[1],
               AHCI_VA_CLB[0], AHCI_VA_CLB[2],
               *(volatile unsigned int *)((unsigned long)0x7101100 + 0x80),
               *(volatile unsigned int *)((unsigned long)0x7101100 + 0x8C),
               *(volatile unsigned int *)((unsigned long)0x7101100 + 0x90));
    }
    if (ahci_r(base + 0x20) & 0x01u) {
        return -5; /* ERR */
    }
    if (bytes && AHCI_VA_CLB[1] < bytes) {
        printf("[fsd] short transfer prdbc=%x want=%x\n", AHCI_VA_CLB[1], bytes);
        return -7;
    }
    return 0;
}

static int ahci_init(void) {
    struct ahci_share sh;
    long r = sys_ahci(&sh);
    if (r < 0 || sh.abar_va == 0) {
        return 0;
    }
    g_ab = (volatile unsigned int *)(unsigned long)sh.abar_va;
    g_cmdtbl_pa = sh.cmdtbl_phys;
    for (int i = 0; i < 4; i++) {
        g_data_pa[i] = sh.data_phys[i];
    }
    printf("[fsd] ahci share r=%d abar=%x clb=%x tbl=%x data0=%x\n",
           (int)r, sh.abar_va, sh.clb_phys, sh.cmdtbl_phys, sh.data_phys[0]);
    /* 先做一次完整 HBA 复位，清掉固件残留命令状态，再开 AE */
    ahci_w(AHCI_GHC, ahci_r(AHCI_GHC) | 1u);
    for (int i = 0; i < 50000000 && (ahci_r(AHCI_GHC) & 1u); i++) {
    }
    ahci_w(AHCI_GHC, 0x80000000u);
    for (int i = 0; i < 1000000 && !(ahci_r(AHCI_GHC) & 0x80000000u); i++) {
    }
    printf("[fsd] ghc=%x ae=%d pi_after=%x\n", ahci_r(AHCI_GHC),
           (int)((ahci_r(AHCI_GHC) >> 31) & 1), ahci_r(AHCI_PI));
    unsigned int pi = ahci_r(AHCI_PI);
    printf("[fsd] ahci cap=%x pi=%x vs=%x\n", ahci_r(0), pi, ahci_r(AHCI_VS));
    int port = -1;
    for (int p = 0; p < 32; p++) {
        if (!(pi & (1u << p))) {
            continue;
        }
        unsigned int ssts = ahci_r(AHCI_P * (p + 1) + 0x28);
        printf("[fsd] p%d ssts=%x sig=%x\n", p, ssts, ahci_r(AHCI_P * (p + 1) + 0x24));
        if ((ssts & 0x0F) == 3) {
            port = p;
            break;
        }
    }
    if (port < 0) {
        return 0;
    }
    unsigned int base = AHCI_P * (unsigned int)(port + 1);
    ahci_w(base + 0x18, ahci_r(base + 0x18) & ~0x11u);
    for (int i = 0; i < 1000000 && (ahci_r(base + 0x18) & 0xC000u); i++) {
    }
    ahci_w(base + 0x00, sh.clb_phys);
    ahci_w(base + 0x04, 0);
    ahci_w(base + 0x08, sh.fis_phys);
    ahci_w(base + 0x0C, 0);
    ahci_w(base + 0x10, 0xFFFFFFFFu);
    ahci_w(base + 0x30, 0xFFFFFFFFu); /* PxSERR 写 1 清 */
    ahci_w(base + 0x14, 0);
    /* 先做一次 COMRESET，让端口从干净状态起步 */
    ahci_w(base + 0x2C, 0x301u);           /* DET=1，IPM=3 */
    for (volatile int d = 0; d < 200000; d++) {
    }
    ahci_w(base + 0x2C, 0x300u);           /* DET=0，开始协商 */
    for (int i = 0; i < 2000000; i++) {
        if ((ahci_r(base + 0x28) & 0x0F) == 3) {
            break;
        }
    }
    printf("[fsd] comreset ssts=%x serr=%x tfd=%x\n", ahci_r(base + 0x28),
           ahci_r(base + 0x30), ahci_r(base + 0x20));
    /* 关键：把 ICC(bit16-19) 清 0 强制 Active，否则端口停在 Slumber，命令永不执行 */
    ahci_w(base + 0x18, ahci_r(base + 0x18) & ~0xF001Fu);
    for (volatile int d = 0; d < 50000; d++) {
    }
    printf("[fsd] icc_clear cmd=%x\n", ahci_r(base + 0x18));
    /* 规范顺序：先 FRE=1 并等 FR 置起，再 ST=1 并等 CR 置起 */
    /* 清命令列表（CLO=1）等它自清，避免 HBA 卡在残留 slot */
    ahci_w(base + 0x18, ahci_r(base + 0x18) | 0x08u);
    for (int i = 0; i < 1000000 && (ahci_r(base + 0x18) & 0x08u); i++) {
    }
    printf("[fsd] ccs=%d cmd=%x\n", (int)((ahci_r(base + 0x18) >> 8) & 0x1F),
           ahci_r(base + 0x18));
    ahci_w(base + 0x18, (ahci_r(base + 0x18) & ~(0x07u | 0xF0000u)) | 0x10u);
    for (int i = 0; i < 1000000 && !(ahci_r(base + 0x18) & 0x8000u); i++) {
    }
    ahci_w(base + 0x18, (ahci_r(base + 0x18) & ~(0x06u | 0xF0000u)) | 0x01u);
    for (int i = 0; i < 1000000 && !(ahci_r(base + 0x18) & 0x8000u); i++) {
    }
    printf("[fsd] cmd=%x ssts=%x sig=%x tfd=%x\n", ahci_r(base + 0x18),
           ahci_r(base + 0x28), ahci_r(base + 0x24), ahci_r(base + 0x20));
    g_ahci_port = port;

    {
        int rrc = ahci_issue(0, 1, 0, 0);
        printf("[fsd] probe read rc=%d tfd=%x data0=%02x%02x%02x%02x\n", rrc,
               ahci_r(base + 0x20), AHCI_VA_DATA[0], AHCI_VA_DATA[1],
               AHCI_VA_DATA[2], AHCI_VA_DATA[3]);
        int irc = ahci_issue(0, 1, 0, 1);
        printf("[fsd] identify rc=%d tfd=%x ci=%x is=%x cmd=%x\n", irc,
               ahci_r(base + 0x20), ahci_r(base + 0x38), ahci_r(base + 0x10),
               ahci_r(base + 0x18));
        if (irc != 0) {
            ahci_w(base + 0x18, ahci_r(base + 0x18) & ~0x03u);
            for (int i = 0; i < 1000000 && (ahci_r(base + 0x18) & 0xC000u); i++) {
            }
            g_ahci_port = -1;
            return 0;
        }
    }
    unsigned char *id = AHCI_VA_DATA;
    for (int i = 0; i < 20; i++) {
        g_model[i * 2] = (char)id[54 + i * 2 + 1];
        g_model[i * 2 + 1] = (char)id[54 + i * 2];
    }
    g_model[40] = 0;
    for (int i = 39; i >= 0 && g_model[i] == ' '; i--) {
        g_model[i] = 0;
    }
    unsigned int lo = (unsigned int)id[120] | ((unsigned int)id[121] << 8) |
                      ((unsigned int)id[122] << 16) | ((unsigned int)id[123] << 24);
    unsigned int hi = (unsigned int)id[124] | ((unsigned int)id[125] << 8) |
                      ((unsigned int)id[126] << 16) | ((unsigned int)id[127] << 24);
    /* words 124-127 不是容量，只有 120-123 才是 LBA28 扇区数；
       之前 hi 优先，读出来是 224MB 这种假容量，盘尾地址直接越界 */
    g_sectors = lo ? lo : hi;
    g_ata_sec = g_sectors;
    g_present = 1;
    return 1;
}

/* 一次最多 32 扇区（16 KiB），分片走 */
static int ahci_read(unsigned int lba, unsigned int count, void *out) {
    unsigned char *dst = (unsigned char *)out;
    unsigned int done = 0;
    while (done < count) {
        unsigned int n = count - done;
        if (n > 32) {
            n = 32;
        }
        if (ahci_issue(lba + done, n, 0, 0) != 0) {
            return -3;
        }
        for (unsigned int i = 0; i < n * 512u; i++) {
            dst[done * 512u + i] = AHCI_VA_DATA[i];
        }
        done += n;
    }
    return 0;
}

/* VMware 的 SATA 对一次写几十个扇区很挑：一发大块就 ABRT 报 ERR。
   拆成每次 8 个扇区（正好一项 4 KiB PRDT），失败重试三次。 */
static int ahci_write(unsigned int lba, unsigned int count, const void *src) {
    const unsigned char *s = (const unsigned char *)src;
    unsigned int done = 0;
    while (done < count) {
        unsigned int n = count - done;
        if (n > 8) {
            n = 8;
        }
        for (unsigned int i = 0; i < n * 512u; i++) {
            AHCI_VA_DATA[i] = s[done * 512u + i];
        }
        __asm__ volatile("mfence" ::: "memory");
        int rc = -1;
        for (int tryn = 0; tryn < 3; tryn++) {
            rc = ahci_issue(lba + done, n, 1, 0);
            if (rc == 0) {
                break;
            }
        }
        if (rc != 0) {
            return -3;
        }
        done += n;
    }
    return 0;
}

static int ata_read(unsigned int lba, unsigned int count, void *out) {
    if (g_ahci_port >= 0) {
        return ahci_read(lba, count, out);
    }
    unsigned char *dst = (unsigned char *)out;
    for (unsigned int i = 0; i < count; i++) {
        int rc = ata_read512(lba + i);
        if (rc < 0) {
            return rc;
        }
        for (int k = 0; k < 512; k++) {
            dst[i * 512 + k] = g_sec[k];
        }
    }
    return 0;
}

static int ata_write(unsigned int lba, unsigned int count, const void *src) {
    if (g_ahci_port >= 0) {
        return ahci_write(lba, count, src);
    }
    const unsigned char *s = (const unsigned char *)src;
    for (unsigned int i = 0; i < count; i++) {
        for (int k = 0; k < 512; k++) {
            g_sec[k] = s[i * 512 + k];
        }
        int rc = ata_write512(lba + i);
        if (rc < 0) {
            return rc;
        }
    }
    return 0;
}

static int ata_flush(void) {
    if (g_ahci_port >= 0) {
        return ahci_issue(0, 0, 0, 2) == 0 ? 0 : -3;
    }
    if (!g_present) {
        return -1;
    }
    if (wait_status(0, 0, 200000) < 0) {
        return -2;
    }
    outb(ATA_DRIVE, 0xE0);
    outb(ATA_CMD, 0xE7);
    if (wait_status(0, 0, 2000000) < 0) {
        return -3;
    }
    return 0;
}

/* ---------------- QFS ---------------- */

static unsigned int sec_of(const struct qfs_entry *e) { return (e->size + 511) / 512; }

static int name_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (*a != *b) {
            return 0;
        }
        a++;
        b++;
    }
    return *a == 0 && *b == 0;
}

static struct qfs_entry *tbl_find(const char *name) {
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        if (g_table[i].name[0] && name_eq(g_table[i].name, name)) {
            return &g_table[i];
        }
    }
    return 0;
}

static void entry_set_name(struct qfs_entry *e, const char *name) {
    int i = 0;
    for (; name[i] && i < 39; i++) {
        e->name[i] = name[i];
    }
    e->name[i] = 0;
    for (i = i + 1; i < 40; i++) {
        e->name[i] = 0;
    }
}

/* ramdisk 后端（backend 2）的表与超级块写回：ISO 上那份 qfs.img 在开机时
 * 被 limine 读进内存（MOD_VA），那块内存是可写的，只是掉电就没。 */
static int tbl_write_mem(void) {
    unsigned char *base = (unsigned char *)MOD_VA;
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        const unsigned char *src = (const unsigned char *)&g_table[i];
        for (int k = 0; k < 64; k++) {
            base[QFS_TABLE_SEC * 512 + i * 64 + k] = src[k];
        }
    }
    for (int k = 0; k < 512; k++) {
        base[k] = 0;
    }
    const unsigned char *sp = (const unsigned char *)&g_sb;
    for (int k = 0; k < (int)sizeof(g_sb); k++) {
        base[k] = sp[k];
    }
    return 0;
}

static int tbl_write(void) {
    static unsigned char buf[QFS_TABLE_LEN * 512] __attribute__((aligned(16)));
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        const unsigned char *src = (const unsigned char *)&g_table[i];
        for (int k = 0; k < 64; k++) {
            buf[i * 64 + k] = src[k];
        }
    }
    {
        int r1 = ata_write(QFS_TABLE_SEC, QFS_TABLE_LEN, buf);
        if (r1 != 0) {
            printf("[fsd] tbl sec write rc=%d\n", r1);
            return -1;
        }
    }
    {
        static unsigned char sbuf[512] __attribute__((aligned(16)));
        for (int k = 0; k < 512; k++) sbuf[k] = 0;
        const unsigned char *sp = (const unsigned char *)&g_sb;
        for (int k = 0; k < (int)sizeof(g_sb); k++) sbuf[k] = sp[k];
        int r2 = ata_write(0, 1, sbuf);
        if (r2 != 0) {
            printf("[fsd] sb write rc=%d\n", r2);
            return -2;
        }
    }
    ata_flush();
    return 0;
}

static int qfs_sync(void) {
    if (g_backend != 1 && g_backend != 2) {
        return -1;
    }
    g_sb.file_count = 0;
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        if (g_table[i].name[0]) {
            g_sb.file_count++;
        }
    }
    if (g_backend == 2) {
        return tbl_write_mem(); /* 写回 ramdisk，掉电即失 */
    }
    return tbl_write();
}

static int find_free_run(unsigned int need, struct qfs_entry *skip, unsigned int *out) {
    unsigned int total = g_sb.total_sectors;
    unsigned int cursor = QFS_DATA_SEC;
    if (need == 0) {
        need = 1;
    }
    for (;;) {
        unsigned int best = 0, best_end = 0xFFFFFFFFu;
        for (int i = 0; i < QFS_MAX_FILES; i++) {
            struct qfs_entry *e = &g_table[i];
            if (!e->name[0] || e == skip || e->size == 0) {
                continue;
            }
            if (e->start >= cursor && e->start < best_end) {
                best = e->start;
                best_end = e->start;
            }
        }
        if (best_end == 0xFFFFFFFFu) {
            if (cursor + need <= total) {
                *out = cursor;
                return 0;
            }
            return -1;
        }
        if (best > cursor && best - cursor >= need) {
            *out = cursor;
            return 0;
        }
        for (int i = 0; i < QFS_MAX_FILES; i++) {
            struct qfs_entry *e = &g_table[i];
            if (!e->name[0] || e == skip || e->size == 0) {
                continue;
            }
            if (e->start == best) {
                unsigned int end = e->start + sec_of(e);
                if (end > cursor) {
                    cursor = end;
                }
            }
        }
    }
}

static int super_ok(const struct qfs_super *s) {
    /* total_sectors 也必须像个话：旧版本踩内存那个 bug 写出来的超块
       magic 全对、total 却是 0，挂上去以后任何写都报"没空间"。 */
    return s->magic == QFS_MAGIC && s->version == 1 && s->block_size == 512 &&
           s->table_sector == QFS_TABLE_SEC && s->data_sector == QFS_DATA_SEC &&
           s->file_count <= QFS_MAX_FILES &&
           s->total_sectors > s->data_sector + 8;
}

static int g_mount_bad; /* 1 = 盘上有 QFS 痕迹但超块不能用，需要重建 */

static int mount_ata(void) {
    if (!g_present) {
        return -1;
    }
    /* 读一整个扇区必须进 512 字节缓冲：直接写 &g_sb 会把结构体后面
       那些全局（g_sectors 之类）一起踩掉，之前就是这么把扇区数踩成 0 的。 */
    {
        static unsigned char sb[512] __attribute__((aligned(16)));
        if (ata_read(0, 1, sb) != 0) {
            return -2;
        }
        for (unsigned i = 0; i < sizeof(g_sb); i++) {
            ((unsigned char *)&g_sb)[i] = sb[i];
        }
    }
    if (!super_ok(&g_sb)) {
        g_mount_bad = (g_sb.magic == QFS_MAGIC);
        if (!g_mount_bad) {
            return -3;
        }
        printf("[fsd] broken super: magic ok, total=%d count=%d\n",
               (int)g_sb.total_sectors, (int)g_sb.file_count);
        return -6;
    }
    if (g_sb.total_sectors > g_ata_sec && g_ata_sec) {
        printf("[fsd] super total %d > disk %d\n",
               (int)g_sb.total_sectors, (int)g_ata_sec);
        g_mount_bad = 1;
        return -6;
    }
    if (ata_read(QFS_TABLE_SEC, QFS_TABLE_LEN, g_table) != 0) {
        return -4;
    }
    int nz = 0;
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        if (g_table[i].name[0]) {
            nz++;
        }
    }
    if (nz == 0) {
        /* 超块在但表全空，多半是旧版写坏的盘：当空盘重来，别让桌面永远空着 */
        printf("[fsd] empty table: super ok but no entries (total=%d), rebuild\n",
               (int)g_sb.total_sectors);
        g_mount_bad = 1;
        return -7;
    }
    g_sb.file_count = nz;
    g_backend = 1;
    printf("[fsd] ata mounted: %d files, total=%d data=%d\n",
           (int)g_sb.file_count, (int)g_sb.total_sectors, (int)g_sb.data_sector);
    return 0;
}

static int mount_mod(void) {
    if (g_mod_len < 512) {
        return -1;
    }
    for (unsigned i = 0; i < sizeof(g_sb); i++) {
        ((unsigned char *)&g_sb)[i] = MOD_VA[i];
    }
    if (!super_ok(&g_sb)) {
        return -2;
    }
    unsigned long base = (unsigned long)QFS_TABLE_SEC * 512;
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        for (int k = 0; k < 64; k++) {
            ((unsigned char *)&g_table[i])[k] = MOD_VA[base + i * 64 + k];
        }
    }
    g_backend = 2;
    g_sectors = g_sb.total_sectors;
    {
        const char *m = "QFS RAMDISK (ISO)";
        int i = 0;
        for (; m[i] && i < 40; i++) {
            g_model[i] = m[i];
        }
        g_model[i] = 0;
    }
    return 0;
}

static int qfs_read(struct qfs_entry *e, unsigned int off, unsigned char *dst,
                    unsigned int len) {
    if (!e) {
        return -1;
    }
    if (off >= e->size) {
        return 0;
    }
    if (off + len > e->size) {
        len = e->size - off;
    }
    if (g_backend == 2) {
        unsigned long base = (unsigned long)e->start * 512 + off;
        for (unsigned int i = 0; i < len; i++) {
            dst[i] = MOD_VA[base + i];
        }
        return (int)len;
    }
    unsigned int done = 0;
    while (done < len) {
        unsigned int pos = off + done;
        unsigned int sec = e->start + pos / 512;
        unsigned int in_sec = pos % 512;
        unsigned int chunk = 512 - in_sec;
        if (chunk > len - done) {
            chunk = len - done;
        }
        if (ata_read(sec, 1, g_sec) != 0) {
            return -3;
        }
        for (unsigned int i = 0; i < chunk; i++) {
            dst[done + i] = g_sec[in_sec + i];
        }
        done += chunk;
    }
    return (int)done;
}

static int qfs_write_file(const char *name, const unsigned char *data, unsigned int len) {
    if (g_backend != 1 && g_backend != 2) {
        return -1;
    }
    struct qfs_entry *e = tbl_find(name);
    if (!e) {
        for (int i = 0; i < QFS_MAX_FILES; i++) {
            if (!g_table[i].name[0]) {
                e = &g_table[i];
                break;
            }
        }
    }
    if (!e) {
        return -3;
    }
    unsigned int need = (len + 511) / 512;
    unsigned int start = 0;
    if (e->name[0] && need <= sec_of(e)) {
        start = e->start;
    } else if (find_free_run(need, e->name[0] ? e : 0, &start) != 0) {
        printf("[fsd] no room: name=%s need=%d total=%d data=%d cnt=%d\n",
               name, (int)need, (int)g_sb.total_sectors, (int)g_sb.data_sector,
               (int)g_sb.file_count);
        return -4;
    }
    if (g_backend == 2) {
        unsigned char *mem = (unsigned char *)MOD_VA + (unsigned long)start * 512;
        for (unsigned int k = 0; k < len; k++) {
            mem[k] = data[k];
        }
        /* 尾巴补零，免得上一个文件的残字露出来 */
        unsigned int tail = len % 512;
        if (tail) {
            for (unsigned int k = tail; k < 512; k++) {
                mem[len - tail + k] = 0;
            }
        }
    } else {
        unsigned int done = 0;
        while (done < len) {
            unsigned int chunk = (len - done > 512) ? 512 : (len - done);
            for (unsigned int k = 0; k < 512; k++) {
                g_sec[k] = (k < chunk) ? data[done + k] : 0;
            }
            /* 别直接走 PIO：VMware 的 SATA 没有兼容模式，PIO 写会失败。
               ata_write 会按有没有 AHCI 端口自己挑路。 */
            int wrc = ata_write(start + done / 512, 1, g_sec);
            if (wrc != 0) {
                return -5;
            }
            done += chunk;
        }
        ata_flush();
    }
    entry_set_name(e, name);
    e->start = start;
    e->size = len;
    e->flags = 0;
    e->reserved[0] = e->reserved[1] = e->reserved[2] = 0;
    return qfs_sync();
}

static int qfs_delete(const char *name) {
    if (g_backend != 1 && g_backend != 2) {
        return -1;
    }
    struct qfs_entry *e = tbl_find(name);
    if (!e) {
        return -2;
    }
    for (int i = 0; i < 64; i++) {
        ((unsigned char *)e)[i] = 0;
    }
    return qfs_sync();
}

static int qfs_mkfs(void) {
    if (!g_present) {
        return -1;
    }
    g_backend = 1;
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        for (int k = 0; k < 64; k++) {
            ((unsigned char *)&g_table[i])[k] = 0;
        }
    }
    g_sb.magic = QFS_MAGIC;
    g_sb.version = 1;
    g_sb.block_size = 512;
    g_sb.file_count = 0;
    g_sb.table_sector = QFS_TABLE_SEC;
    g_sb.data_sector = QFS_DATA_SEC;
    /* 最后 512 字节留给设置区（主题/网格/深浅色），文件数据不许用它 */
    {
        unsigned int phys = g_ata_sec ? g_ata_sec : g_sectors;
        g_sb.total_sectors = phys > 8 ? phys - 1 : phys;
    }
    g_sb.reserved[0] = g_sb.reserved[1] = g_sb.reserved[2] = 0;
    unsigned char *sb = (unsigned char *)&g_sb;
    for (unsigned i = sizeof(g_sb); i < 512; i++) {
        sb[i] = 0;
    }
    return tbl_write();
}

static unsigned int used_sectors(void) {
    unsigned int n = QFS_DATA_SEC;
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        if (g_table[i].name[0]) {
            n += sec_of(&g_table[i]);
        }
    }
    return n;
}

/* ---------------- 请求循环 ---------------- */

static void reply(struct qk_fsrep *r) {
    sys_write(4, r, sizeof(*r));
}

/* ---------- 对 ring3 客户端的服务端 ---------- */

static int g_urep = -1; /* fsd 自己留着的写端，客户端连 QK_FS_SVC_REP 拿到读端 */
static int g_req = -1;  /* 客户端请求管道读端，写操作要从这里把正文收下来 */

static int read_exact(int fd, unsigned char *dst, unsigned int len) {
    unsigned int got = 0;
    for (int t = 0; t < 2000 && got < len; t++) {
        long n = sys_read(fd, dst + got, len - got);
        if (n > 0) {
            got += (unsigned int)n;
            t = 0;
        } else {
            sys_sleep(1);
        }
    }
    return got == len ? (int)got : -1;
}

/* b153：这次答复往哪儿写。客户端可以在发请求前用 sendfd 送一个自己的答复端
 * 过来，有就写它那儿（各答各的，互不抢），没有就写老的那条共享管道。 */
static int g_rfd = -1;

static void u_send(struct qk_fsrep *r, const unsigned char *payload, unsigned int len) {
    int fd = g_rfd >= 0 ? g_rfd : g_urep;
    if (fd < 0) {
        return;
    }
    sys_write(fd, r, sizeof(*r));
    if (payload && len) {
        unsigned int off = 0;
        while (off < len) {
            unsigned int chunk = len - off;
            if (chunk > 3000) {
                chunk = 3000;
            }
            long w = sys_write(fd, payload + off, chunk);
            if (w <= 0) {
                break;
            }
            off += (unsigned int)w;
        }
    }
}

static int append_num(char *b, int n, unsigned int v) {
    char t[16];
    int m = 0;
    if (!v) {
        t[m++] = '0';
    }
    while (v) {
        t[m++] = (char)('0' + (v % 10));
        v /= 10;
    }
    while (m > 0) {
        b[n++] = t[--m];
    }
    return n;
}

static void serve_user(struct qk_fsreq *q) {
    static char lb[3200];
    struct qk_fsrep r;
    unsigned char *rp = (unsigned char *)&r;
    for (unsigned i = 0; i < sizeof(r); i++) {
        rp[i] = 0;
    }
    r.status = 0;

    if (q->op == QK_FS_INFO) {
        r.files = g_sb.file_count;
        r.total = g_sectors;
        r.used = used_sectors();
        for (int i = 0; i < 41; i++) {
            r.model[i] = g_model[i];
        }
        u_send(&r, 0, 0);
    } else if (q->op == QK_FS_LIST) {
        int n = 0;
        for (int i = 0; i < QFS_MAX_FILES && n < 3100; i++) {
            if (!g_table[i].name[0]) {
                continue;
            }
            int len = 0;
            while (g_table[i].name[len] && len < 39) {
                len++;
            }
            if (n + len + 16 > 3100) {
                break;
            }
            for (int k = 0; k < len; k++) {
                lb[n++] = g_table[i].name[k];
            }
            lb[n++] = ' ';
            n = append_num(lb, n, g_table[i].size);
            lb[n++] = '\n';
        }
        r.len = (unsigned int)n;
        r.files = g_sb.file_count;
        u_send(&r, (const unsigned char *)lb, (unsigned int)n);
    } else if (q->op == QK_FS_READ) {
        struct qfs_entry *e = tbl_find(q->name);
        if (!e) {
            r.status = -4;
            u_send(&r, 0, 0);
            return;
        }
        unsigned int off = q->off;
        unsigned int len = q->len;
        if (off >= e->size) {
            r.status = 0;
            r.len = 0;
            u_send(&r, 0, 0);
            return;
        }
        if (off + len > e->size) {
            len = e->size - off;
        }
        if (len > 3000) {
            len = 3000;
        }
        int got = qfs_read(e, off, (unsigned char *)WIN_VA, len);
        r.status = got < 0 ? got : 0;
        r.len = got < 0 ? 0 : (unsigned int)got;
        u_send(&r, (const unsigned char *)WIN_VA, got < 0 ? 0 : (unsigned int)got);
    } else if (q->op == QK_FS_WRITE) {
        if (g_admin == 0 || (q->flags & 0xFFFF) != (g_admin & 0xFFFFu)) {
            r.status = -13; /* EACCES */
            u_send(&r, 0, 0);
            return;
        }
        unsigned int len = q->len;
        if (len > 60000) {
            len = 60000;
        }
        int got = read_exact(g_req, (unsigned char *)WIN_VA, len);
        if (got < 0) {
            r.status = -12;
            u_send(&r, 0, 0);
            return;
        }
        int w = qfs_write_file(q->name, (const unsigned char *)WIN_VA, len);
        r.status = w;
        r.len = w == 0 ? len : 0;
        u_send(&r, 0, 0);
    } else if (q->op == QK_FS_DEL) {
        if (g_admin == 0 || (q->flags & 0xFFFF) != (g_admin & 0xFFFFu)) {
            r.status = -13;
            u_send(&r, 0, 0);
            return;
        }
        r.status = qfs_delete(q->name);
        u_send(&r, 0, 0);
    } else if (q->op == QK_FS_MKFS) {
        if (g_admin == 0 || (q->flags & 0xFFFF) != (g_admin & 0xFFFFu)) {
            r.status = -13;
            u_send(&r, 0, 0);
            return;
        }
        r.status = qfs_mkfs();
        u_send(&r, 0, 0);
    } else if (q->op == QK_FS_RENAME) {
        /* 只改目录项名字，数据区一个字节都不搬 —— 重命名大文件也安全 */
        if (g_admin == 0 || (q->flags & 0xFFFF) != (g_admin & 0xFFFFu)) {
            r.status = -13;
            u_send(&r, 0, 0);
            return;
        }
        struct qfs_entry *e = tbl_find(q->name);
        if (!e) {
            r.status = -4;
            u_send(&r, 0, 0);
            return;
        }
        unsigned int nl = q->len;
        if (nl == 0 || nl > 39) {
            r.status = -22;
            u_send(&r, 0, 0);
            return;
        }
        if (read_exact(g_req, (unsigned char *)lb, (int)nl) != (int)nl) {
            r.status = -12;
            u_send(&r, 0, 0);
            return;
        }
        lb[nl] = 0;
        if (tbl_find(lb) && tbl_find(lb) != e) {
            r.status = -6; /* 重名 */
            u_send(&r, 0, 0);
            return;
        }
        entry_set_name(e, lb);
        r.status = qfs_sync();
        u_send(&r, 0, 0);
    } else if (q->op == QK_FS_CFG) {
        /* 盘最末尾一个扇区当设置区，和 QFS 不打架，没格式化也能用 */
        /* QFS 数据区上限一律看超级块：ata 与 ramdisk 两条路都会填 g_sb */
        unsigned int lim = g_sb.total_sectors;
        if (!g_present || g_ata_sec < 4 || g_ata_sec < lim) {
            r.status = -31; /* ENOSPC：盘上没有留给设置的尾巴 */
            u_send(&r, 0, 0);
            return;
        }
        unsigned int cs = g_ata_sec - 1;
        if (q->off == 0) {
            int rr = ata_read(cs, 1, g_sec);
            printf("[fsd] cfg rd lba=%u rc=%d ahci=%d\n", cs, rr, g_ahci_port);
            if (rr != 0) {
                r.status = -2;
                u_send(&r, 0, 0);
                return;
            }
            r.len = 16;
            u_send(&r, g_sec, 16);
        } else {
            if (g_admin == 0 || (q->flags & 0xFFFF) != (g_admin & 0xFFFFu)) {
                r.status = -13;
                u_send(&r, 0, 0);
                return;
            }
            for (int k = 0; k < 512; k++) {
                g_sec[k] = 0;
            }
            for (int k = 0; k < 16; k++) {
                g_sec[k] = (unsigned char)q->name[k];
            }
            int wr = ata_write(cs, 1, g_sec);
            printf("[fsd] cfg wr lba=%u rc=%d\n", cs, wr);
            if (wr != 0) {
                r.status = -3;
                u_send(&r, 0, 0);
                return;
            }
            ata_flush();
            printf("[fsd] cfg saved lba=%u\n", cs);
            u_send(&r, 0, 0);
        }
    } else {
        r.status = -5; /* 未知操作 */
        u_send(&r, 0, 0);
    }
}

/* 盘上还得是空白：只有前 512 字节全 0 才敢动手格式化，
   盘里已经有别人的东西就绝不碰，退回只读的内存盘。 */
static int disk_is_blank(void) {
    if (!g_present) {
        return 0;
    }
    if (ata_read(0, 1, g_sec) != 0) {
        return 0;
    }
    for (int i = 0; i < 512; i++) {
        if (g_sec[i] != 0) {
            return 0;
        }
    }
    return 1;
}

/* 第一次上机：空盘要格式化成 QFS，再把 ISO 里那 22 个示例程序搬上去。
   搬的时候一个个来——真机 AHCI 比 QEMU 慢得多，一口气搬完会把 INFO 卡到
   init 那边超时，整个文件服务就被判死了。 */
static struct qfs_entry g_seed[QFS_MAX_FILES];
static int g_seed_left;
static int g_fmt;   /* 2 = 待检查/待格式化，0 = 没事 */

static int seed_begin(void) {
    if (g_mod_len < 512) {
        return -1;
    }
    unsigned long base = (unsigned long)QFS_TABLE_SEC * 512;
    int n = 0;
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        for (int k = 0; k < 64; k++) {
            ((unsigned char *)&g_seed[i])[k] = MOD_VA[base + i * 64 + k];
        }
        if (g_seed[i].name[0] && g_seed[i].size) {
            n++;
        }
    }
    int mrc = qfs_mkfs();
    if (mrc != 0) {
        printf("[fsd] format failed rc=%d\n", mrc);
        g_seed_left = 0;
        return -2;
    }
    g_backend = 1;
    g_seed_left = n;
    printf("[fsd] blank disk formatted, %d files queued\n", n);
    return 0;
}

/* 每次主循环搬一个，搬完清 g_seed_left */
static void seed_step(void) {
    if (g_seed_left <= 0) {
        return;
    }
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        if (!g_seed[i].name[0] || g_seed[i].size == 0) {
            continue;
        }
        const unsigned char *src = MOD_VA + (unsigned long)g_seed[i].start * 512;
        int rc = qfs_write_file(g_seed[i].name, src, g_seed[i].size);
        g_seed[i].name[0] = 0;
        g_seed_left--;
        if (g_seed_left <= 0) {
            printf("[fsd] seed done rc=%d\n", rc);
        }
        return;
    }
    g_seed_left = 0;
}

static void serve_kernel(struct qk_fsreq *q) {
    struct qk_fsrep r;
    unsigned char *rp = (unsigned char *)&r;
    for (unsigned i = 0; i < sizeof(r); i++) {
        rp[i] = 0;
    }
    r.status = 0;

    if (q->op == QK_FS_INFO) {
        /* b26 修：内核发 INFO 时根本不填 flags（fs_call2 没这个参数），
           以前靠 q->flags 判断，于是内存盘这条路从来没被走到过——
           QEMU 有 ATA 盘遮着看不出来，VMware 里就变成"文件 0 个"。
           现在只认长度：>=512 字节就当作内核把整块 qfs.img 递过来了。 */
        if (q->len >= 512) {
            g_mod_len = q->len;
            if (!g_backend) {
                int mrc = mount_mod();
                if (mrc != 0) {
                    printf("[fsd] ramdisk image rejected (rc=%d)\n", mrc);
                } else {
                    printf("[fsd] ramdisk mounted: %d files, %d sectors\n",
                           (int)g_sb.file_count, (int)g_sectors);
                    /* 先把 INFO 答了，格式化留给主循环。VMware 的 AHCI 一慢，
                       在这里写目录表能让 init 直接判文件服务超时。 */
                    if (g_present) {
                        g_fmt = 2;
                    }
                }
            }
        }
        if (!g_backend) {
            r.status = -2;
        }
        r.files = g_sb.file_count;
        r.total = g_sectors;
        r.used = used_sectors();
        for (int i = 0; i < 41; i++) {
            r.model[i] = g_model[i];
        }
        reply(&r);
    } else if (q->op == QK_FS_LIST) {
        for (int i = 0; i < QFS_MAX_FILES; i++) {
            for (int k = 0; k < 64; k++) {
                WIN_VA[i * 64 + k] = ((unsigned char *)&g_table[i])[k];
            }
        }
        r.len = QFS_MAX_FILES * 64;
        r.files = g_sb.file_count;
        reply(&r);
    } else if (q->op == QK_FS_READ) {
        struct qfs_entry *e = tbl_find(q->name);
        int got = e ? qfs_read(e, q->off, (unsigned char *)WIN_VA, q->len) : -4;
        r.status = got < 0 ? got : 0;
        r.len = got < 0 ? 0 : (unsigned int)got;
        reply(&r);
    } else if (q->op == QK_FS_WRITE) {
        int w = qfs_write_file(q->name, (const unsigned char *)WIN_VA, q->len);
        printf("[fsd] write '%s' len=%d rc=%d\n", q->name, (int)q->len, w);
        r.status = w;
        r.len = w == 0 ? q->len : 0;
        reply(&r);
    } else if (q->op == QK_FS_DEL) {
        r.status = qfs_delete(q->name);
        reply(&r);
    } else if (q->op == QK_FS_MKFS) {
        r.status = qfs_mkfs();
        reply(&r);
    } else {
        r.status = -5;
        reply(&r);
    }
}

/* 摸盘放在服务上线之后。VMware 的 AHCI 一 reset 就要好几秒，
   摆在这里会把 init 等 INFO 的那点超时耗光，文件服务直接被判死。 */
static int g_probed;
static int g_wait_ticks;

static void probe_disk(void) {
    g_probed = 1;
    int have_ata = ahci_init();
    if (have_ata) {
        printf("[fsd] ahci port %d online\n", g_ahci_port);
    } else {
        have_ata = ata_init();
        printf("[fsd] ata primary master: %s\n", have_ata ? "present" : "empty");
    }
    printf("[fsd] model '%s', %d sectors\n", g_model, (int)g_sectors);
    int rc = mount_ata();
    if (rc != 0) {
        printf("[fsd] qfs on disk: rc=%d\n", rc);
    }
    /* 自检：开机自己写一个小文件再删掉，把 AHCI 写这条路走通或走死，
       不用等人点"新建"才知道盘到底能不能写。 */
    if (g_backend == 1) {
        int prc = qfs_write_file("qkprobe", (const unsigned char *)"QKPROBE", 7);
        printf("[fsd] selftest write rc=%d\n", prc);
        if (prc == 0) {
            printf("[fsd] selftest del rc=%d\n", qfs_delete("qkprobe"));
        }
    }
    /* 探完别在这儿判空盘：这里还占着 init 等 INFO 的那点时间预算。
       只挂个待办（g_fmt=2），主循环下一轮再读 LBA0、再格式化。 */
    if (g_backend != 1 && g_present && g_mod_len >= 512) {
        g_fmt = 2;
    }
}

int main(void) {
    int fd3 = 3;
    long k = sys_fs_key();
    g_admin = k > 0 ? (unsigned int)k : 0;
    if (g_admin == 0) {
        puts("[fsd] no write key from kernel, disk will stay read-only");
    }
    puts("[fsd] fsd.qe up: ata ports and qfs layout are mine now");
    /* 内核要把两条管道塞到固定的 fd 3（读请求）和 fd 4（写答复）。
       要是我们抢在它前面 sys_pipe，fd 4 会被自己的管道占掉，内核只好把
       答复端挪到 fd 5，而下面 reply() 是写 fd 4 的——真机上就是这么丢答复、
       让 init 判"文件服务超时"的。先让内核把 fd 3/4 安置好再建自己的管道。 */
    sys_sleep(50);


    /* 开两条自己的管道，把"能被别的用户态程序连"的那两端登记成名字 */
    int rq[2];
    int rp[2];
    if (sys_pipe(rq) == 0 && sys_pipe(rp) == 0) {
        long a = sys_register(QK_FS_SVC_REQ, rq[1]); /* 客户端连这个写请求 */
        long b = sys_register(QK_FS_SVC_REP, rp[0]); /* 客户端连这个读答复 */
        g_urep = rp[1];
        g_req = rq[0];
        printf("[fsd] ring3 fs service: fs.req=%d fs.rep=%d self=%d\n", (int)a, (int)b, rp[1]);
    } else {
        puts("[fsd] cannot create service pipes, staying kernel-only");
    }
    sys_set_nonblock(fd3, 1);
    if (g_urep >= 0) {
        sys_set_nonblock(rq[0], 1);
    }

    struct qk_fsreq q;
    for (;;) {
        /* 先看有没有客户端把"答复端"送过来了。rq[0] 是非阻塞的，没有就是 -11。 */
        if (g_urep >= 0) {
            long h = sys_recvfd(rq[0]);
            if (h >= 0) {
                if (g_rfd >= 0) {
                    sys_close(g_rfd);
                }
                g_rfd = (int)h;
            }
        }
        long n = sys_read(rq[0], &q, sizeof(q));
        if (n == (long)sizeof(q)) {
            serve_user(&q);
            if (g_rfd >= 0) {
                sys_close(g_rfd);
                g_rfd = -1;
            }
            continue;
        }
        n = sys_read(fd3, &q, sizeof(q));
        if (n == (long)sizeof(q)) {
            serve_kernel(&q);
            continue;
        }
        if (!g_probed) {
            /* 服务刚注册好，先让 init 把 INFO 问过来再摸盘。
               真机 AHCI 一 reset 就是好几秒，抢在前面摸盘会把 init 的等待耗光，
               它一判超时，整个文件服务就没人用了。 */
            if (g_wait_ticks < 3000) {
                g_wait_ticks++;
                sys_sleep(1);
                continue;
            }
            probe_disk();
            continue;
        }
        if (g_fmt == 2) {
            g_fmt = 0;
            printf("[fsd] fmt check blank=%d bad=%d\n", disk_is_blank(), g_mount_bad);
            if (disk_is_blank() || g_mount_bad) {
                g_mount_bad = 0;
                printf("[fsd] blank disk, formatting in background\n");
                seed_begin();
            }
            continue;
        }
        if (g_seed_left > 0) {
            seed_step();
            continue;
        }
        sys_sleep(2);
    }
}
