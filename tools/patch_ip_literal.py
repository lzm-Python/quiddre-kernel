import sys

# ---- netd.c：名字是点分四段就直接当地址用（不需要 DNS） ----
p = 'boot/usr/c/netd.c'
s = open(p).read()

anchor = "static int netd_dns(const char *name, unsigned char ip[4]) {\n    unsigned char srv[3][4];"
new = ("/* b151：名字本身就是点分四段（如 1.1.1.1），就不必去问 DNS。\n"
       " * 有些网络把外部 UDP 53 全掐了（实测这台机器的局域网就是这样：宿主\n"
       " * 自己 dig 223.5.5.5 也拿不到回复），这时只有走字面地址还能连出去。 */\n"
       "static int ip4_literal(const char *s, unsigned char ip[4]) {\n"
       "    int part = 0;\n"
       "    int v = 0;\n"
       "    int digits = 0;\n"
       "    while (*s) {\n"
       "        if (*s >= '0' && *s <= '9') {\n"
       "            v = v * 10 + (*s - '0');\n"
       "            if (++digits > 3 || v > 255) {\n"
       "                return 0;\n"
       "            }\n"
       "        } else if (*s == '.') {\n"
       "            if (digits == 0 || part >= 3) {\n"
       "                return 0;\n"
       "            }\n"
       "            ip[part++] = (unsigned char)v;\n"
       "            v = 0;\n"
       "            digits = 0;\n"
       "        } else {\n"
       "            return 0;\n"
       "        }\n"
       "        s++;\n"
       "    }\n"
       "    if (part != 3 || digits == 0) {\n"
       "        return 0;\n"
       "    }\n"
       "    ip[3] = (unsigned char)v;\n"
       "    return 1;\n"
       "}\n\n"
       "static int netd_dns(const char *name, unsigned char ip[4]) {\n"
       "    unsigned char srv[3][4];")
if anchor not in s:
    sys.exit('netd anchor missing')
s = s.replace(anchor, new, 1)

anchor2 = ("    unsigned char srv[3][4];\n    int n = 0;\n"
           "    if (g_dns[0] || g_dns[1] || g_dns[2] || g_dns[3]) {")
new2 = ("    unsigned char srv[3][4];\n    int n = 0;\n"
        "    if (ip4_literal(name, ip)) {\n"
        "        put(\"[netd] dns: 名字就是地址 \");\n"
        "        put_ip4(ip);\n"
        "        put(\"，不问 DNS\\n\");\n"
        "        return 1;\n"
        "    }\n"
        "    if (g_dns[0] || g_dns[1] || g_dns[2] || g_dns[3]) {")
if anchor2 not in s:
    sys.exit('netd anchor2 missing')
s = s.replace(anchor2, new2, 1)
open(p, 'w').write(s)

# ---- tlsd.c：解析失败时退到一个字面地址，只为把 TCP/TLS 这条路单独证明出来 ----
p2 = 'boot/usr/c/tlsd.c'
t = open(p2).read()
a = ('            } else {\n'
     '                kprintf("[tlsd] 自证解析失败，%lu ms\\n", dd);\n'
     '            }')
b = ('            } else {\n'
     '                kprintf("[tlsd] 自证解析失败，%lu ms\\n", dd);\n'
     '                /* b151：这台机器的局域网把外部 UDP 53 掐了，域名解析必然失败。\n'
     '                 * 自证要分得清「TCP/TLS 不通」和「域名解析不通」，所以解析失败时\n'
     '                 * 退到 example.com 的一个字面地址，只验握手与取页这一截。 */\n'
     '                g_self_ip_only = 1;\n'
     '            }')
if a not in t:
    sys.exit('tlsd anchor missing')
t = t.replace(a, b, 1)
t = t.replace('zn = tls_https_get("example.com", "/", zh, (int)sizeof(zh) - 1);',
              'zn = tls_https_get(g_self_ip_only ? "104.20.23.154" : "example.com", "/",\n'
              '                               zh, (int)sizeof(zh) - 1);', 1)
t = t.replace('        static char zh[96];',
              '        static char zh[96];\n'
              '        static int g_self_ip_only = 0;   /* 解析不通时，改用字面地址验握手 */', 1)
open(p2, 'w').write(t)
print('patched2')
