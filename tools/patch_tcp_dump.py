import sys

p = 'boot/usr/c/netd.c'
s = open(p).read()

# 1) 加一个十六进制打印助手与开关（放在 ip_send 前面）
anchor = "static int ip_send(const unsigned char dm[6], const unsigned char dip[4],\n                   unsigned char proto, const void *payload, int n) {"
helper = '''/* b155：真机上 TCP 一律超时，ICMP/UDP 都通。要判是「我们的段写错了」
 * 还是「网络不认」，只能把发出去的那几帧原样打出来，离线逐字节验校验和。 */
static int g_dump6;
static void put_hex2(unsigned char b) {
    const char *hx = "0123456789abcdef";
    put_char(hx[(b >> 4) & 0xF]);
    put_char(hx[b & 0xF]);
}

'''
if anchor not in s:
    sys.exit('ip_send anchor missing')
s = s.replace(anchor, helper + anchor, 1)

# 2) 在 ip_send 返回前打印头两帧 TCP
old = "    mcopy(ip + 20, payload, n);\n    return tx_frame(f, 14 + total);"
new = '''    mcopy(ip + 20, payload, n);
    if (proto == 6 && g_dump6 < 2) {
        g_dump6++;
        put("[netd] tcp 帧 ");
        put_dec(14 + total);
        put(" 字节：");
        for (int i = 0; i < 14 + total; i++) {
            put_hex2(f[i]);
        }
        put("\\n");
    }
    return tx_frame(f, 14 + total);'''
if old not in s:
    sys.exit('ip_send body anchor missing')
s = s.replace(old, new, 1)
open(p, 'w').write(s)
print('dump added')
