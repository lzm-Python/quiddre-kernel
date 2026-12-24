/* QK 文件服务协议（公共头）
 *
 * 一份结构，四处共用：内核的 fsrpc.c（内核侧客户端）、fsd.qe（服务端）、
 * dsk.qe（外壳侧客户端，也拿它当"文件写代理"的转发目标）、
 * qbrowser.qe（经外壳代理读写 browser.hist / browser.bmk）。
 *
 * 以前每处自己抄一份 struct，改字段要改四个文件，还得祈祷别再漏一处。
 * 从这里起只认这个头：字段、顺序、宽度一处定死，编译期用 _Static_assert
 * 把大小卡住，谁改坏了直接编不过。
 *
 * 注意：内核与用户态用的是同一份（都是 x86_64-elf、同样的对齐规则），
 * 所以这条管道上没有"编组"问题。
 */
#ifndef QK_QKFS_H
#define QK_QKFS_H

/* 请求：48 字节头 + 可选的 len 字节内容（内容走数据段，不塞进这条记录） */
struct qk_fsreq {
    unsigned int op;
    unsigned int off;
    unsigned int len;
    unsigned int flags;      /* 低 16 位放管理员键，与 fsd 的 g_admin 比对 */
    char name[40];
    unsigned int pad;
};

/* 答复：状态 + 元信息 + 型号字符串（INFO 用） */
struct qk_fsrep {
    int status;              /* 0 成功；负数见下面的错误码 */
    unsigned int len;
    unsigned int files;
    unsigned int total;
    unsigned int used;
    char model[41];
    unsigned char pad[3];
};

/* 操作码。CFG / RENAME 目前只有外壳在用，fsd 侧认但没实现完整 */
enum {
    QK_FS_INFO = 1,
    QK_FS_LIST = 2,
    QK_FS_READ = 3,
    QK_FS_WRITE = 4,
    QK_FS_DEL = 5,
    QK_FS_MKFS = 6,
    QK_FS_CFG = 7,
    QK_FS_RENAME = 8
};

/* 常见返回码，和 fsd 里保持一致 */
enum {
    QK_FS_EOK = 0,
    QK_FS_ENOENT = -4,
    QK_FS_EACCES = -13,
    QK_FS_EROFS = -30
};

/* 服务名 */
#define QK_FS_SVC_REQ "fs.req"
#define QK_FS_SVC_REP "fs.rep"

/* ---------------- 外壳的文件代理（dsk.qe 提供服务） ----------------
 * 应用没有管理员键，写不了盘，只能把请求交给外壳转发。
 * 两条管道：dsk.rq 送请求，dsk.rp 收答复。
 * 客户端拿到的端点和挂出去的那端同向、不翻面，所以 dsk.rp 挂的是读端。 */
struct qk_proxreq {
    unsigned int op;         /* 1 读 2 写 */
    unsigned int len;
    char name[40];
};

struct qk_proxrep {
    int status;
    unsigned int len;        /* status == 0 时才有内容跟在后头 */
};

#define QK_PROX_MAX 16384
enum { QK_PROX_READ = 1, QK_PROX_WRITE = 2 };

#define QK_PROX_SVC_REQ "dsk.rq"
#define QK_PROX_SVC_REP "dsk.rp"

/* ---------------- 编译期卡住布局 ----------------
 * 60 / 64 / 48 / 8 是四处代码一直在用的数字，改结构就会在这里炸。 */
_Static_assert(sizeof(struct qk_fsreq) == 60, "qk_fsreq 必须是 60 字节");
_Static_assert(sizeof(struct qk_fsrep) == 64, "qk_fsrep 必须是 64 字节");
_Static_assert(sizeof(struct qk_proxreq) == 48, "qk_proxreq 必须是 48 字节");
_Static_assert(sizeof(struct qk_proxrep) == 8, "qk_proxrep 必须是 8 字节");

#endif /* QK_QKFS_H */
