import sys

p = 'boot/usr/c/netd.c'
s = open(p).read()

old = "static unsigned short g_dns_id;\nstatic unsigned char g_dns_a[4];"
new = ("static unsigned short g_dns_id;\nstatic unsigned char g_dns_a[4];\n"
       "/* b150：问题段的线上字节，用来认「这封是不是回给我的」，不再只靠事务号 */\n"
       "static unsigned char g_dns_wire[64];\nstatic int g_dns_wire_len;\n"
       "static int g_dns_rcode;   /* 服务器给的 rcode，0 = 没有差错 */\n"
       "static int g_dns_empty;   /* 服务器答了但一条 A 记录都没给 */")
if old not in s:
    sys.exit('anchor1 missing')
s = s.replace(old, new, 1)

old2 = """    if (n < 12 || rd16(p) != g_dns_id || !(p[2] & 0x80)) {
        return;
    }
    int qd = rd16(p + 4);
    int an = rd16(p + 6);"""
new2 = """    if (n < 12 || !(p[2] & 0x80)) {
        return;
    }
    /* 认包的规矩：事务号对上，或者问题段跟刚发出去的一模一样。
     * 有些 NAT 的 DNS 代理会改事务号、回得还晚，只认号会把真答复丢掉。 */
    int mine = rd16(p) == g_dns_id;
    if (!mine && g_dns_wire_len > 0 && n >= 12 + g_dns_wire_len) {
        int same = 1;
        for (int k = 0; k < g_dns_wire_len; k++) {
            if (p[12 + k] != g_dns_wire[k]) {
                same = 0;
                break;
            }
        }
        mine = same;
    }
    if (!mine) {
        return;
    }
    g_dns_rcode = p[3] & 0x0F;
    int qd = rd16(p + 4);
    int an = rd16(p + 6);
    if (an == 0) {
        g_dns_empty = 1;   /* 服务器答了，但没有 A 记录，别在这儿干等 */
        return;
    }"""
if old2 not in s:
    sys.exit('anchor2 missing')
s = s.replace(old2, new2, 1)

old3 = """    int l = dns_build(pkt, sizeof(pkt), name);
    if (l < 0) {
        return 0;
    }
    unsigned short id = g_dns_id;"""
new3 = """    int l = dns_build(pkt, sizeof(pkt), name);
    if (l < 0) {
        return 0;
    }
    /* 记下问题段（名字 + 末尾 0），后面 4 字节是类型与类，不用进比对 */
    g_dns_wire_len = l - 12 - 4;
    if (g_dns_wire_len > 0 && g_dns_wire_len <= (int)sizeof(g_dns_wire)) {
        mcopy(g_dns_wire, pkt + 12, g_dns_wire_len);
    } else {
        g_dns_wire_len = 0;
    }
    g_dns_empty = 0;
    g_dns_rcode = 0;
    unsigned short id = g_dns_id;"""
if old3 not in s:
    sys.exit('anchor3 missing')
s = s.replace(old3, new3, 1)

old4 = """                mcopy(ip, g_dns_a, 4);
                return 1;
            }
            sys_net_ring_wait(2);"""
new4 = """                mcopy(ip, g_dns_a, 4);
                return 1;
            }
            if (g_dns_empty) {
                return 2;   /* 服务器答了，但没给 A 记录 */
            }
            sys_net_ring_wait(2);"""
if old4 not in s:
    sys.exit('anchor4 missing')
s = s.replace(old4, new4, 1)

old5 = """        if (dns_ask(srv[i], name, ip, 1200)) {
            if (i > 0) {
                put("[netd] dns: 换成备用服务器 ");
                put_ip4(srv[i]);
                put(" 才答\\n");
            }
            return 1;
        }"""
new5 = """        int rc = dns_ask(srv[i], name, ip, 1200);
        if (rc == 1) {
            if (i > 0) {
                put("[netd] dns: 换成备用服务器 ");
                put_ip4(srv[i]);
                put(" 才答\\n");
            }
            return 1;
        }
        if (rc == 2) {
            put("[netd] dns: ");
            put_ip4(srv[i]);
            put(" 回了 rcode=");
            put_dec(g_dns_rcode);
            put("，没有答案\\n");
        }"""
if old5 not in s:
    sys.exit('anchor5 missing')
s = s.replace(old5, new5, 1)

open(p, 'w').write(s)
print('patched')
