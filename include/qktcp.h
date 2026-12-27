/* QK TCP 状态机（公共头）—— b59 起内核与 netd 共用这一份实现
 *
 * 之前在 ring0 里，靠内核定时器、内核 net_pump、内核 net_wait 三样东西活着。
 * 搬到 netd 之后这三样都由"宿主"实现，所以这里只写状态机，收发一律走钩子：
 *   ip_send(dip, proto, payload, len)  发一个 IP 包
 *   get_ip(out)                        我方 IP
 *   now_ms()                           单调毫秒
 *   wait_ms(ms)                        边收帧边等到点（或来帧就提前返回）
 *   log(s)                             一行日志
 */
#ifndef QK_QKTCP_H
#define QK_QKTCP_H

struct qktcp_ops {
    int (*ip_send)(const unsigned char dip[4], unsigned char proto,
                   const void *payload, int len);
    void (*get_ip)(unsigned char ip[4]);
    unsigned long long (*now_ms)(void);
    void (*wait_ms)(int ms);
    void (*log)(const char *s);
};

#define QK_TCP_SLOTS 4
#define QK_TCP_RX_BUF 16384
#define QK_TCP_MSS 1460
#define QK_TCP_SEG_MAX 2048      /* 一次 recv 最多返回这么多，管道放得下 */
#define QK_TCP_TIMEOUT -1        /* recv 超时 */
#define QK_TCP_EOF 0             /* recv 返回 0 字节 = 对端关了 */

void qktcp_init(const struct qktcp_ops *ops);

extern int qktcp_trace;                  /* 排障开关：每段/每次 recv 打一行 */
extern unsigned long qktcp_recv_rounds;  /* b64：所有 recv 一共转了多少轮 */
extern unsigned long qktcp_recv_slow;    /* b64：有多少次转满 50 轮仍没数据（轮数 ≠ 墙钟） */
int qktcp_connect(const unsigned char ip[4], unsigned short port, int timeout_ms);
int qktcp_send(int idx, const void *buf, int len);
int qktcp_recv(int idx, void *buf, int cap, int timeout_ms);
int qktcp_close(int idx);
int qktcp_state(int idx);
int qktcp_peer_closed(int idx);
int qktcp_used(int idx);
void qktcp_input(const unsigned char *src, const unsigned char *p, int n);

#endif /* QK_QKTCP_H */
