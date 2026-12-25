/* QK 网络环（b54）
 *
 * 内核与 netd.qe 之间的一块共享内存：netd 收到该给内核的帧（TCP 等）就丢进来，
 * 内核不必再每帧发一次"有没有帧"的请求。单生产者（netd）/ 单消费者（内核），
 * 不加锁，只靠 head/tail 两个下标；满了一律丢尾巴并记 dropped。
 *
 * 布局：第 0 页是头，后面每页放 2 个槽（2052 字节 × 2 = 4104 > 4096，
 * 所以不按页切槽，槽是连续排的，从 4096 开始，每个 2052 字节）。
 */
#ifndef QK_QKNETRING_H
#define QK_QKNETRING_H

#define QK_RING_SLOTS   32
#define QK_RING_FRAME   2048
#define QK_RING_SLOT    2052u   /* 4 字节长度 + 2048 字节数据 */
#define QK_RING_HDR_PG  4096u
#define QK_RING_BYTES   (QK_RING_HDR_PG + QK_RING_SLOTS * QK_RING_SLOT)
#define QK_RING_PAGES   18u     /* 4096 + 32*2052 = 69760 → 18 页（73728） */
#define QK_RING_USER_VA 0x26000000ull

struct qk_ring_hdr {
    volatile unsigned int head;    /* 内核读到哪里 */
    volatile unsigned int tail;    /* netd 写到哪里 */
    unsigned int cap;
    unsigned int dropped;
    unsigned int to_kernel;        /* netd 一共推了多少帧 */
    unsigned int from_service;     /* 内核从服务里取的帧（老路） */
};

_Static_assert(sizeof(struct qk_ring_hdr) == 24, "环头必须是 24 字节");

#endif /* QK_QKNETRING_H */
