/* QK 0.2 第十批：用户态文件服务 fsd.qe
 *
 * 从内核搬出来的东西全在这里：ATA PIO 的端口编程、QFS 的超级块/文件表/
 * 写路径/格式化。内核现在只会发 44 字节的请求，再用 64 KiB 窗口搬数据。
 *
 * 端口能直接 in/out，是因为内核在 TSS 里给 ring3 开了 0x1F0..0x1F7 和
 * 0x3F6..0x3F7 的 IO 位图——这是"驱动搬出去"的物理前提。
 */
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
struct fsreq {
    unsigned int op, off, len, flags;
    char name[40];
    unsigned int pad;
};
struct fsrep {
    int status;
    unsigned int len, files, total, used;
    char model[41];
    unsigned char pad[3];
};
struct qfs_entry {
    char name[40];
    unsigned int start, size, flags, reserved[3];
};
struct qfs_super {
    unsigned int magic, version, block_size, file_count;
    unsigned int table_sector, data_sector, total_sectors, reserved[3];
};

enum { FS_OP_INFO = 1, FS_OP_LIST, FS_OP_READ, FS_OP_WRITE, FS_OP_DEL, FS_OP_MKFS };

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
    g_sectors = hi ? hi : lo;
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

static int ata_read(unsigned int lba, unsigned int count, void *out) {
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

static int tbl_write(void) {
    static unsigned char buf[QFS_TABLE_LEN * 512] __attribute__((aligned(16)));
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        const unsigned char *src = (const unsigned char *)&g_table[i];
        for (int k = 0; k < 64; k++) {
            buf[i * 64 + k] = src[k];
        }
    }
    if (ata_write(QFS_TABLE_SEC, QFS_TABLE_LEN, buf) != 0) {
        return -1;
    }
    if (ata_write(0, 1, &g_sb) != 0) {
        return -2;
    }
    ata_flush();
    return 0;
}

static int qfs_sync(void) {
    if (g_backend != 1) {
        return -1;
    }
    g_sb.file_count = 0;
    for (int i = 0; i < QFS_MAX_FILES; i++) {
        if (g_table[i].name[0]) {
            g_sb.file_count++;
        }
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
    return s->magic == QFS_MAGIC && s->version == 1 && s->block_size == 512 &&
           s->table_sector == QFS_TABLE_SEC && s->data_sector == QFS_DATA_SEC &&
           s->file_count <= QFS_MAX_FILES;
}

static int mount_ata(void) {
    if (!g_present) {
        return -1;
    }
    if (ata_read(0, 1, &g_sb) != 0) {
        return -2;
    }
    if (!super_ok(&g_sb)) {
        return -3;
    }
    if (ata_read(QFS_TABLE_SEC, QFS_TABLE_LEN, g_table) != 0) {
        return -4;
    }
    g_backend = 1;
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
    if (g_backend == 2) {
        return -30; /* EROFS：ISO 内存盘只读，写不了就明确说清楚 */
    }
    if (g_backend != 1) {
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
        return -4;
    }
    unsigned int done = 0;
    while (done < len) {
        unsigned int chunk = (len - done > 512) ? 512 : (len - done);
        for (unsigned int k = 0; k < 512; k++) {
            g_sec[k] = (k < chunk) ? data[done + k] : 0;
        }
        int wrc = ata_write512(start + done / 512);
        if (wrc != 0) {
            return -5;
        }
        done += chunk;
    }
    ata_flush();
    entry_set_name(e, name);
    e->start = start;
    e->size = len;
    e->flags = 0;
    e->reserved[0] = e->reserved[1] = e->reserved[2] = 0;
    return qfs_sync();
}

static int qfs_delete(const char *name) {
    if (g_backend == 2) {
        return -30; /* EROFS */
    }
    if (g_backend != 1) {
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
    g_sb.total_sectors = g_sectors;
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

static void reply(struct fsrep *r) {
    sys_write(4, r, sizeof(*r));
}

/* ---------- 对 ring3 客户端的服务端 ---------- */

static int g_urep = -1; /* fsd 自己留着的写端，客户端连 "fs.rep" 拿到读端 */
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

static void u_send(struct fsrep *r, const unsigned char *payload, unsigned int len) {
    if (g_urep < 0) {
        return;
    }
    sys_write(g_urep, r, sizeof(*r));
    if (payload && len) {
        unsigned int off = 0;
        while (off < len) {
            unsigned int chunk = len - off;
            if (chunk > 3000) {
                chunk = 3000;
            }
            long w = sys_write(g_urep, payload + off, chunk);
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

static void serve_user(struct fsreq *q) {
    static char lb[3200];
    struct fsrep r;
    unsigned char *rp = (unsigned char *)&r;
    for (unsigned i = 0; i < sizeof(r); i++) {
        rp[i] = 0;
    }
    r.status = 0;

    if (q->op == FS_OP_INFO) {
        r.files = g_sb.file_count;
        r.total = g_sectors;
        r.used = used_sectors();
        for (int i = 0; i < 41; i++) {
            r.model[i] = g_model[i];
        }
        u_send(&r, 0, 0);
    } else if (q->op == FS_OP_LIST) {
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
    } else if (q->op == FS_OP_READ) {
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
    } else if (q->op == FS_OP_WRITE) {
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
    } else if (q->op == FS_OP_DEL) {
        if (g_admin == 0 || (q->flags & 0xFFFF) != (g_admin & 0xFFFFu)) {
            r.status = -13;
            u_send(&r, 0, 0);
            return;
        }
        r.status = qfs_delete(q->name);
        u_send(&r, 0, 0);
    } else if (q->op == FS_OP_MKFS) {
        if (g_admin == 0 || (q->flags & 0xFFFF) != (g_admin & 0xFFFFu)) {
            r.status = -13;
            u_send(&r, 0, 0);
            return;
        }
        r.status = qfs_mkfs();
        u_send(&r, 0, 0);
    } else {
        r.status = -5; /* 未知操作 */
        u_send(&r, 0, 0);
    }
}

static void serve_kernel(struct fsreq *q) {
    struct fsrep r;
    unsigned char *rp = (unsigned char *)&r;
    for (unsigned i = 0; i < sizeof(r); i++) {
        rp[i] = 0;
    }
    r.status = 0;

    if (q->op == FS_OP_INFO) {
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
    } else if (q->op == FS_OP_LIST) {
        for (int i = 0; i < QFS_MAX_FILES; i++) {
            for (int k = 0; k < 64; k++) {
                WIN_VA[i * 64 + k] = ((unsigned char *)&g_table[i])[k];
            }
        }
        r.len = QFS_MAX_FILES * 64;
        r.files = g_sb.file_count;
        reply(&r);
    } else if (q->op == FS_OP_READ) {
        struct qfs_entry *e = tbl_find(q->name);
        int got = e ? qfs_read(e, q->off, (unsigned char *)WIN_VA, q->len) : -4;
        r.status = got < 0 ? got : 0;
        r.len = got < 0 ? 0 : (unsigned int)got;
        reply(&r);
    } else if (q->op == FS_OP_WRITE) {
        int w = qfs_write_file(q->name, (const unsigned char *)WIN_VA, q->len);
        r.status = w;
        r.len = w == 0 ? q->len : 0;
        reply(&r);
    } else if (q->op == FS_OP_DEL) {
        r.status = qfs_delete(q->name);
        reply(&r);
    } else if (q->op == FS_OP_MKFS) {
        r.status = qfs_mkfs();
        reply(&r);
    } else {
        r.status = -5;
        reply(&r);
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

    int have_ata = ata_init();
    printf("[fsd] ata primary master: %s\n", have_ata ? "present" : "empty");
    printf("[fsd] model '%s', %d sectors\n", g_model, (int)g_sectors);
    int rc = mount_ata();
    if (rc != 0) {
        printf("[fsd] qfs on disk: rc=%d\n", rc);
    }

    /* 开两条自己的管道，把"能被别的用户态程序连"的那两端登记成名字 */
    int rq[2];
    int rp[2];
    if (sys_pipe(rq) == 0 && sys_pipe(rp) == 0) {
        long a = sys_register("fs.req", rq[1]); /* 客户端连这个写请求 */
        long b = sys_register("fs.rep", rp[0]); /* 客户端连这个读答复 */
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

    struct fsreq q;
    for (;;) {
        long n = sys_read(rq[0], &q, sizeof(q));
        if (n == (long)sizeof(q)) {
            serve_user(&q);
            continue;
        }
        n = sys_read(fd3, &q, sizeof(q));
        if (n == (long)sizeof(q)) {
            serve_kernel(&q);
            continue;
        }
        sys_sleep(2);
    }
}
