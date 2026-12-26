/* tlscli.c —— 客户端这一侧：按名字找 tlsd，把 URL 递过去，把正文收回来
 *
 * 协议就三段，够用就行：
 *   请求  {len:u32}{url 字节，不带 NUL}
 *   答复  {status:i32}{len:u32}{正文 len 字节}
 * status 0 成功，负数失败（-1 DNS/连接失败，-2 握手失败，-3 读正文失败）。
 *
 * 这里连的是一条普通管道对：tls.req 写请求、tls.rep 读答复。
 * 服务不在（比如还没起来、或者进程崩了）就连不上，调用方退回老路子即可。
 */

#include <stdint.h>
#include "libc.h"

#define TLS_SVC_REQ "tls.req"
#define TLS_SVC_REP "tls.rep"

static int g_rq = -1;
static int g_rp = -1;

static void put32(unsigned char *b, unsigned v) {
    b[0] = (unsigned char)(v & 0xFF);
    b[1] = (unsigned char)((v >> 8) & 0xFF);
    b[2] = (unsigned char)((v >> 16) & 0xFF);
    b[3] = (unsigned char)((v >> 24) & 0xFF);
}

static unsigned get32(const unsigned char *b) {
    return (unsigned)b[0] | ((unsigned)b[1] << 8) | ((unsigned)b[2] << 16) | ((unsigned)b[3] << 24);
}

static int svc_connect(void) {
    if (g_rq >= 0 && g_rp >= 0) {
        return 0;
    }
    int a = (int)sys_connect(TLS_SVC_REQ);
    int b = (int)sys_connect(TLS_SVC_REP);
    if (a < 0 || b < 0) {
        return -1;
    }
    g_rq = a;
    g_rp = b;
    return 0;
}

/* 读满 n 字节；管道一次给的通常比 n 少，所以要一直凑。
 * 500 轮 × 2 ms 还没凑齐就当失败（一次取页的正常上限也就几百毫秒）。 */
static int read_full(unsigned char *p, int n) {
    int got = 0;
    for (int t = 0; t < 2000 && got < n; t++) {
        long r = sys_read(g_rp, p + got, (size_t)(n - got));
        if (r > 0) {
            got += (int)r;
            t = 0;
            continue;
        }
        sys_sleep(2);
    }
    return got == n ? 0 : -1;
}

int tls_fetch(const char *url, char *out, int cap) {
    if (svc_connect() != 0) {
        return -2; /* 没服务：调用方自己走系统调用那条老路 */
    }
    int n = 0;
    while (url[n]) {
        n++;
    }
    if (n <= 0 || n > 200 || cap <= 0) {
        return -1;
    }
    unsigned char hdr[4];
    put32(hdr, (unsigned)n);
    if (sys_write(g_rq, hdr, 4) != 4) {
        return -1;
    }
    if (sys_write(g_rq, url, (size_t)n) != n) {
        return -1;
    }
    unsigned char rh[8];
    if (read_full(rh, 8) != 0) {
        return -3;
    }
    int status = (int)get32(rh);
    unsigned len = get32(rh + 4);
    if (status != 0) {
        return status;
    }
    if ((int)len > cap) {
        len = (unsigned)cap;
    }
    if (len) {
        if (read_full((unsigned char *)out, (int)len) != 0) {
            return -3;
        }
    }
    return (int)len;
}
