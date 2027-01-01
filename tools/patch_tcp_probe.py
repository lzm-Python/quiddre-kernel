import sys

# ---------- ktlshim.c：加两个探针 ----------
p = 'boot/usr/c/ktlshim.c'
s = open(p).read()
anchor = "int tcp_connect(const uint8_t ip[4], uint16_t port, uint32_t timeout_ms) {"
add = '''/* b154：把网关问出来（DHCP 结果里带着），本地 TCP 对照实验要用。 */
int net_gateway(unsigned char gw[4]) {
    struct qk_netipinfo ii;
    int rc = nc_do(QK_NET_DHCP, 0, 0, &ii, (int)sizeof(ii), 2000);
    if (rc != (int)sizeof(ii)) {
        return 0;
    }
    for (int i = 0; i < 4; i++) {
        gw[i] = ii.gw[i];
    }
    return 1;
}

/* b154：只做一件事——能不能把 TCP 连到某个地址的某个端口。
 * 这不是为了连上之后收发，是为了把「网络策略不让连」和「我们的 SYN 有问题」
 * 分开：连网关是纯二层、不经过任何出口策略；连外网地址才要过那道门。 */
int net_tcp_probe(const unsigned char ip[4], unsigned short port, int *rc_out) {
    unsigned char in[8];
    unsigned char out[4];
    for (int i = 0; i < 4; i++) {
        in[i] = ip[i];
    }
    in[4] = (unsigned char)(port >> 8);
    in[5] = (unsigned char)(port & 0xFF);
    in[6] = 0;
    in[7] = 0;
    int rc = nc_do(QK_NET_TCP_OPEN, in, 8, out, 4, 4000);
    if (rc_out) {
        *rc_out = rc;
    }
    if (rc < 0) {
        kprintf("[probe] %u.%u.%u.%u:%u 连不上 (rc %d)\\n", ip[0], ip[1], ip[2], ip[3],
                (unsigned)port, rc);
        return 0;
    }
    int conn = (int)out[0];
    unsigned char c[4];
    c[0] = (unsigned char)conn;
    c[1] = 0;
    c[2] = 0;
    c[3] = 0;
    nc_do(QK_NET_TCP_CLOSE, c, 4, 0, 0, 2000);
    kprintf("[probe] %u.%u.%u.%u:%u 连得上\\n", ip[0], ip[1], ip[2], ip[3], (unsigned)port);
    return 1;
}

'''
if anchor not in s:
    sys.exit('ktlshim anchor missing')
s = s.replace(anchor, add + anchor, 1)
open(p, 'w').write(s)

# ---------- tlsd.c：解析不通时跑对照实验 ----------
p2 = 'boot/usr/c/tlsd.c'
t = open(p2).read()
old = '''                kprintf("[tlsd] 自证解析失败，%lu ms\\n", dd);'''
new = '''                kprintf("[tlsd] 自证解析失败，%lu ms\\n", dd);
                /* b154：解析不通不等于路不通。这里跑一次对照实验：
                 *   连网关（纯二层，不过出口策略） vs 连外网地址（要过那道门）。
                 * 两个结果一对照，就知道该修我们的栈还是该去找网络。 */
                unsigned char gw[4] = {0, 0, 0, 0};
                if (net_gateway(gw)) {
                    kprintf("[tlsd] 网关 %u.%u.%u.%u，做个 TCP 对照\\n", gw[0], gw[1], gw[2], gw[3]);
                    net_tcp_probe(gw, 80, 0);
                    net_tcp_probe(gw, 443, 0);
                } else {
                    kprintf("[tlsd] 网关地址也没拿到，对照实验跳过\\n");
                }
                unsigned char ext[4] = {104, 20, 23, 154};
                net_tcp_probe(ext, 443, 0);'''
if old not in t:
    sys.exit('tlsd anchor missing')
t = t.replace(old, new, 1)
open(p2, 'w').write(t)
print('probe added')
