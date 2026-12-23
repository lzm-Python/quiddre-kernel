/* QK 0.2 b43 —— qbrowser.qe 的解压与地址处理，单独成文件便于主机端单测
 *
 * 两件事：
 *   1. RFC 1951 解压（deflate），外挂 RFC 1952 的 gzip 壳与 zlib 头。
 *      现在的站点九成会发 gzip，不解压等于只能读老站点。
 *   2. URL 拼接：重定向给的 Location 可能是绝对地址、协议相对地址（//host/x）、
 *      站内绝对路径（/a/b）、相对路径（../x）。
 *
 * 只依赖 libc 的 malloc/字符串，不碰 syscall，主机上能直接跑。
 */
#include "libc.h"

/* ---------------- 位读取（deflate 是 LSB 先出） ---------------- */

struct bits {
    const unsigned char *in;
    int n;
    int pos;
    unsigned buf;
    int cnt;
    int err;
};

static unsigned bits_get(struct bits *b, int need) {
    while (b->cnt < need) {
        if (b->pos >= b->n) {
            b->err = 1;
            return 0;
        }
        b->buf |= (unsigned)b->in[b->pos++] << b->cnt;
        b->cnt += 8;
    }
    unsigned v = b->buf & ((1u << need) - 1u);
    b->buf >>= need;
    b->cnt -= need;
    return v;
}

static void bits_align(struct bits *b) {
    b->buf = 0;
    b->cnt = 0;
}

/* ---------------- 规范哈夫曼 ---------------- */

struct huff {
    short count[16];
    short sym[288];
};

static int huff_build(struct huff *h, const short *len, int n) {
    int c[16];
    for (int i = 0; i < 16; i++) {
        c[i] = 0;
    }
    for (int i = 0; i < n; i++) {
        c[len[i]]++;
    }
    if (c[0] == n) {
        return 0; /* 全是零长度：合法，但解不出任何符号 */
    }
    int left = 1;
    for (int l = 1; l < 16; l++) {
        left <<= 1;
        left -= c[l];
        if (left < 0) {
            return -1; /* 码长超订（over-subscribed） */
        }
    }
    int off[16];
    off[1] = 0;
    for (int l = 1; l < 15; l++) {
        off[l + 1] = off[l] + c[l];
    }
    for (int i = 0; i < n; i++) {
        if (len[i]) {
            h->sym[off[len[i]]++] = (short)i;
        }
    }
    for (int l = 0; l < 16; l++) {
        h->count[l] = (short)c[l];
    }
    return left; /* 0 = 刚好用满 */
}

static int huff_decode(struct bits *b, const struct huff *h) {
    int code = 0, first = 0, index = 0;
    for (int len = 1; len <= 15; len++) {
        code |= (int)bits_get(b, 1);
        int n = h->count[len];
        if (code - first < n) {
            return h->sym[index + (code - first)];
        }
        index += n;
        first = (first + n) << 1;
        code <<= 1;
    }
    return -1;
}

/* ---------------- 长度 / 距离表 ---------------- */

static const int len_base[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                 31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
static const int len_ext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2,
                                2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
static const int dist_base[30] = {1,    2,    3,    4,    5,    7,     9,     13,    17,   25,
                                  33,   49,   65,   97,   129,  193,   257,   385,   513,  769,
                                  1025, 1537, 2049, 3073, 4097, 6145,  8193,  12289, 16385, 24577};
static const int dist_ext[30] = {0, 0, 0, 0, 1, 1, 2, 2, 3, 3, 4, 4, 5, 5, 6,
                                 6, 7, 7, 8, 8, 9, 9, 10, 10, 11, 11, 12, 12, 13, 13};

static struct huff g_fixed_lit, g_fixed_dist;
static int g_fixed_ready;
int g_inflate_full; /* 输出缓冲被写满，数据没坏，只是没地方放了 */

static void fixed_tables(void) {
    if (g_fixed_ready) {
        return;
    }
    short lit[288], dist[30];
    int i = 0;
    for (; i < 144; i++) {
        lit[i] = 8;
    }
    for (; i < 256; i++) {
        lit[i] = 9;
    }
    for (; i < 280; i++) {
        lit[i] = 7;
    }
    for (; i < 288; i++) {
        lit[i] = 8;
    }
    for (i = 0; i < 30; i++) {
        dist[i] = 5;
    }
    huff_build(&g_fixed_lit, lit, 288);
    huff_build(&g_fixed_dist, dist, 30);
    g_fixed_ready = 1;
}

/* ---------------- 解压主体 ---------------- */

static int inflate_block(struct bits *b, unsigned char *out, int cap, int *o, int btype) {
    struct huff lit, dist;
    if (btype == 1) {
        fixed_tables();
        lit = g_fixed_lit;
        dist = g_fixed_dist;
    } else if (btype == 2) {
        int hlit = (int)bits_get(b, 5) + 257;
        int hdist = (int)bits_get(b, 5) + 1;
        int hclen = (int)bits_get(b, 4) + 4;
        if (b->err || hlit > 286 || hdist > 30) {
            return -1;
        }
        static const int ord[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        short cl[19];
        for (int i = 0; i < 19; i++) {
            cl[i] = 0;
        }
        for (int i = 0; i < hclen; i++) {
            cl[ord[i]] = (short)bits_get(b, 3);
        }
        struct huff clh;
        if (huff_build(&clh, cl, 19) != 0) {
            return -1;
        }
        short lens[288 + 30];
        int i = 0;
        while (i < hlit + hdist) {
            int s = huff_decode(b, &clh);
            if (s < 0 || b->err) {
                return -1;
            }
            if (s < 16) {
                lens[i++] = (short)s;
            } else if (s == 16) {
                if (i == 0) {
                    return -1;
                }
                int r = 3 + (int)bits_get(b, 2);
                short v = lens[i - 1];
                while (r-- > 0 && i < hlit + hdist) {
                    lens[i++] = v;
                }
            } else if (s == 17) {
                int r = 3 + (int)bits_get(b, 3);
                while (r-- > 0 && i < hlit + hdist) {
                    lens[i++] = 0;
                }
            } else {
                int r = 11 + (int)bits_get(b, 7);
                while (r-- > 0 && i < hlit + hdist) {
                    lens[i++] = 0;
                }
            }
        }
        if (b->err || huff_build(&lit, lens, hlit) != 0) {
            return -1;
        }
        if (huff_build(&dist, lens + hlit, hdist) != 0) {
            return -1;
        }
    } else {
        return -1;
    }

    for (;;) {
        int s = huff_decode(b, &lit);
        if (s < 0 || b->err) {
            return -1;
        }
        if (s < 256) {
            if (*o >= cap) {
                g_inflate_full = 1;
                return 1;
            }
            out[(*o)++] = (unsigned char)s;
            continue;
        }
        if (s == 256) {
            return 0;
        }
        s -= 257;
        if (s >= 29) {
            return -1;
        }
        int l = len_base[s] + (int)bits_get(b, len_ext[s]);
        int ds = huff_decode(b, &dist);
        if (ds < 0 || ds >= 30 || b->err) {
            return -1;
        }
        int d = dist_base[ds] + (int)bits_get(b, dist_ext[ds]);
        if (d <= 0 || d > *o) {
            return -1;
        }
        for (int k = 0; k < l; k++) {
            if (*o >= cap) {
                g_inflate_full = 1;
                return 1;
            }
            out[*o] = out[*o - d];
            (*o)++;
        }
    }
}

static int inflate_raw(const unsigned char *in, int n, unsigned char *out, int cap, int *outlen) {
    struct bits b;
    b.in = in;
    b.n = n;
    b.pos = 0;
    b.buf = 0;
    b.cnt = 0;
    b.err = 0;
    int o = 0;
    int final = 0;
    while (!final) {
        final = (int)bits_get(&b, 1);
        int btype = (int)bits_get(&b, 2);
        if (b.err) {
            return -1;
        }
        if (btype == 0) {
            bits_align(&b);
            if (b.pos + 4 > b.n) {
                return -1;
            }
            int len = b.in[b.pos] | (b.in[b.pos + 1] << 8);
            int nlen = b.in[b.pos + 2] | (b.in[b.pos + 3] << 8);
            b.pos += 4;
            if ((len ^ 0xFFFF) != nlen || b.pos + len > b.n) {
                return -1;
            }
            for (int i = 0; i < len; i++) {
                if (o >= cap) {
                    g_inflate_full = 1;
                    *outlen = o;
                    return 1;
                }
                out[o++] = b.in[b.pos++];
            }
            continue;
        }
        {
            int rc = inflate_block(&b, out, cap, &o, btype);
            if (rc < 0) {
                return -1;
            }
            if (rc > 0) { /* 缓冲满了 */
                *outlen = o;
                return 1;
            }
        }
    }
    *outlen = o;
    return 0;
}

static unsigned crc32_of(const unsigned char *p, int n) {
    unsigned c = 0xFFFFFFFFu;
    for (int i = 0; i < n; i++) {
        c ^= p[i];
        for (int k = 0; k < 8; k++) {
            c = (c >> 1) ^ (0xEDB88320u & (unsigned)(-(int)(c & 1u)));
        }
    }
    return c ^ 0xFFFFFFFFu;
}

/* 返回明文字节数；<0 表示不是合法压缩流 */
int qb_gunzip(const unsigned char *in, int n, unsigned char *out, int cap) {
    int olen = 0;
    g_inflate_full = 0;
    if (n > 2 && in[0] == 0x1F && in[1] == 0x8B) {
        if (n < 10 || in[2] != 8) {
            return -1;
        }
        int flg = in[3];
        int p = 10;
        if (flg & 4) { /* FEXTRA */
            if (p + 2 > n) {
                return -1;
            }
            int xl = in[p] | (in[p + 1] << 8);
            p += 2 + xl;
        }
        if (flg & 8) { /* FNAME */
            while (p < n && in[p]) {
                p++;
            }
            p++;
        }
        if (flg & 16) { /* FCOMMENT */
            while (p < n && in[p]) {
                p++;
            }
            p++;
        }
        if (flg & 2) {
            p += 2; /* FHCRC */
        }
        if (p >= n) {
            return -1;
        }
        /* 尾部是 CRC32 与 ISIZE，先按"有没有尾巴"试一次，没有尾巴就不校验 */
        int rc = inflate_raw(in + p, n - p, out, cap, &olen);
        if (rc < 0) {
            /* 尾巴算进流里会让最后几个字节多解，退 8 字节再试一次 */
            rc = n - p > 8 ? inflate_raw(in + p, n - p - 8, out, cap, &olen) : -1;
            if (rc < 0) {
                return -1;
            }
        }
        if (rc == 1) {
            return olen; /* 缓冲满了，校验跳过，能显示的先显示 */
        }
        if (n - p >= 8) {
            const unsigned char *t = in + n - 8;
            unsigned want = (unsigned)t[0] | ((unsigned)t[1] << 8) | ((unsigned)t[2] << 16) |
                            ((unsigned)t[3] << 24);
            if (crc32_of(out, olen) != want) {
                return -2; /* 解出来了但 CRC 不对：数据真的坏了 */
            }
            unsigned isize = (unsigned)t[4] | ((unsigned)t[5] << 8) | ((unsigned)t[6] << 16) |
                             ((unsigned)t[7] << 24);
            if ((unsigned)olen != isize) {
                return -2;
            }
        }
        return olen;
    }
    /* zlib 头：0x78 0x9C 之类，满足 (b0*256+b1) % 31 == 0 且 b0 低 4 位是 8 */
    if (n > 2 && (in[0] & 0x0F) == 8 && (((in[0] << 8) | in[1]) % 31) == 0 && (in[1] & 0x20) == 0) {
        int rc = inflate_raw(in + 2, n - 2, out, cap, &olen);
        return rc < 0 ? -1 : olen;
    }
    {
        int rc = inflate_raw(in, n, out, cap, &olen);
        return rc < 0 ? -1 : olen;
    }
}

/* ---------------- URL 拼接 ---------------- */

/* 从 url 取 scheme（0=http 1=https）、host、path */
static int url_split(const char *url, int *is_tls, char *host, int hmax, char *path, int pmax) {
    const char *p = url;
    if (p[0] == 'h' && p[1] == 't' && p[2] == 't' && p[3] == 'p' && p[4] == 's' && p[5] == ':' &&
        p[6] == '/' && p[7] == '/') {
        *is_tls = 1;
        p += 8;
    } else if (p[0] == 'h' && p[1] == 't' && p[2] == 't' && p[3] == 'p' && p[4] == ':' && p[5] == '/' &&
               p[6] == '/') {
        *is_tls = 0;
        p += 7;
    } else {
        return -1;
    }
    int k = 0;
    while (p[k] && p[k] != '/' && k < hmax - 1) {
        host[k] = p[k];
        k++;
    }
    host[k] = 0;
    if (!k) {
        return -1;
    }
    int q = 0;
    if (p[k] == '/') {
        while (p[k + q] && q < pmax - 1) {
            path[q] = p[k + q];
            q++;
        }
    }
    if (q == 0) {
        path[q++] = '/';
    }
    path[q] = 0;
    return 0;
}

static void str_copy(char *dst, int cap, const char *src) {
    int i = 0;
    while (src[i] && i < cap - 1) {
        dst[i] = src[i];
        i++;
    }
    dst[i] = 0;
}

/* base + Location → 绝对地址；return 0 成功 */
int qb_url_join(const char *base, const char *loc, char *out, int cap) {
    int is_tls = 0;
    char host[160], path[512];
    if (url_split(base, &is_tls, host, sizeof(host), path, sizeof(path)) < 0) {
        return -1;
    }
    /* proto 是 "https:"（不带斜杠），head 是 "https://host"。
     * 协议相对地址要的是 proto + "//host"，所以两个都得留。 */
    const char *proto = is_tls ? "https:" : "http:";
    char head[200];
    int n = 0;
    for (int i = 0; proto[i] && n < (int)sizeof(head) - 1; i++) {
        head[n++] = proto[i];
    }
    head[n++] = '/';
    head[n++] = '/';
    for (int i = 0; host[i] && n < (int)sizeof(head) - 1; i++) {
        head[n++] = host[i];
    }
    head[n] = 0;

    if (loc[0] == 'h' && loc[1] == 't' && loc[2] == 't' && loc[3] == 'p') {
        str_copy(out, cap, loc);
        return 0;
    }
    if (loc[0] == '/' && loc[1] == '/') { /* 协议相对：https: + //host/x */
        int k = 0;
        for (int i = 0; proto[i] && k < cap - 1; i++) {
            out[k++] = proto[i];
        }
        for (int i = 0; loc[i] && k < cap - 1; i++) {
            out[k++] = loc[i];
        }
        out[k] = 0;
        return 0;
    }
    if (loc[0] == '/') { /* 站内绝对路径 */
        int k = 0;
        while (head[k] && k < cap - 1) {
            out[k] = head[k];
            k++;
        }
        int i = 0;
        while (loc[i] && k < cap - 1) {
            out[k++] = loc[i++];
        }
        out[k] = 0;
        return 0;
    }
    /* 相对路径：拿当前 path 的目录部分 */
    int dirlen = 0;
    for (int i = 0; path[i]; i++) {
        if (path[i] == '/') {
            dirlen = i + 1;
        }
    }
    if (dirlen == 0) {
        dirlen = 1;
        path[0] = '/';
    }
    int k = 0;
    while (head[k] && k < cap - 1) {
        out[k] = head[k];
        k++;
    }
    for (int i = 0; i < dirlen && k < cap - 1; i++) {
        out[k++] = path[i];
    }
    for (int i = 0; loc[i] && k < cap - 1; i++) {
        out[k++] = loc[i];
    }
    out[k] = 0;
    return 0;
}
