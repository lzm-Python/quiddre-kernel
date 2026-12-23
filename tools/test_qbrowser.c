/* qbrowser.qe 的解析层单测：在主机上跑，喂一份真实响应，
 * 检查 HTTP 头、分块、HTML 剥离、折行到底对不对。
 * 用法：cc -Iboot/usr/c -DQB_HOST_TEST -o /tmp/tq tools/test_qbrowser.c && /tmp/tq resp.raw
 *
 * 这里给 syscall 打桩，浏览器源码一行都不改（除 QB_HOST_TEST 钩子）。 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "libc.h"

#define QB_HOST_TEST 1
#include "../boot/usr/c/qbrowser.c"

long sys_write(int fd, const void *buf, size_t len) {
    if (fd == 1) {
        fwrite(buf, 1, len, stdout);
    }
    return (long)len;
}
void sys_sleep(int ms) { (void)ms; }
long sys_connect(const char *name) { (void)name; return 1; }
long sys_args(char *buf, int max) { (void)max; buf[0] = 0; return 0; }
long sys_https(const char *url, void *buf, int cap) { (void)url; (void)buf; (void)cap; return -1; }

static int fails;

static void check_url(const char *base, const char *loc, const char *want) {
    char out[256];
    int rc = qb_url_join(base, loc, out, (int)sizeof(out));
    int ok = rc == 0 && strcmp(out, want) == 0;
    printf("[url ] %-38s + %-22s -> %s%s\n", base, loc, out, ok ? "" : "   <== WRONG");
    if (!ok) {
        printf("       期望: %s\n", want);
        fails++;
    }
}

static void check_gz(const char *path, const char *want_prefix) {
    FILE *f = fopen(path, "rb");
    if (!f) {
        printf("[gz  ] 跳过 %s（没有这个文件）\n", path);
        return;
    }
    static unsigned char raw[70000];
    static char out[70000];
    int n = (int)fread(raw, 1, sizeof(raw), f);
    fclose(f);
    int got = qb_gunzip(raw, n, (unsigned char *)out, (int)sizeof(out) - 1);
    if (got < 0) {
        printf("[gz  ] %s 解压失败 rc=%d\n", path, got);
        fails++;
        return;
    }
    out[got] = 0;
    /* 缓冲不够时必须"截断但可用"，不能整页丢掉 */
    static char small[1024];
    int sc = qb_gunzip(raw, n, (unsigned char *)small, (int)sizeof(small) - 1);
    if (sc != (int)sizeof(small) - 1) {
        printf("[gz  ] 截断用例失败：cap=1023 却返回 %d\n", sc);
        fails++;
    } else {
        printf("[gz  ] 截断用例 ok：cap=1023 时返回 1023 字节\n");
    }

    int ok = strncmp(out, want_prefix, strlen(want_prefix)) == 0;
    printf("[gz  ] %s %d 字节 -> %d 字节 %s\n", path, n, got, ok ? "内容对" : "<== 内容不对");
    if (!ok) {
        printf("       期望前缀: %s\n       实得: %.60s\n", want_prefix, out);
        fails++;
    }
}

int main(int argc, char **argv) {
    printf("[url ] ---- URL 拼接 ----\n");
    check_url("https://example.com/a/b.html", "/x/y", "https://example.com/x/y");
    check_url("https://example.com/a/b.html", "c.html", "https://example.com/a/c.html");
    check_url("https://example.com/a/b.html", "//cdn.example.com/z", "https://cdn.example.com/z");
    check_url("http://a.com/", "https://b.com/q?x=1", "https://b.com/q?x=1");
    check_url("http://a.com", "d.html", "http://a.com/d.html");
    check_url("https://a.com/dir/x.html", "../up.html", "https://a.com/dir/../up.html");

    printf("[gz  ] ---- 解压 ----\n");
    if (argc > 2) {
        check_gz(argv[2], argc > 3 ? argv[3] : "");
    }

    if (argc < 2) {
        fprintf(stderr, "usage: %s response.raw [file.gz] [期望前缀]\n", argv[0]);
        return 2;
    }
    FILE *f = fopen(argv[1], "rb");
    if (!f) {
        fprintf(stderr, "no %s\n", argv[1]);
        return 2;
    }
    static char raw[PAGE_MAX];
    int n = (int)fread(raw, 1, sizeof(raw), f);
    fclose(f);

    qb_load(raw, n);
    qb_set_out(1);
    int st = qb_split(n);
    printf("[test] received %d bytes, split rc=%d status=%d chunked=%d body_off=%d\n", n, st,
           qb_status(), g_resp.chunked, g_resp.body_off);
    int bn = qb_body_len(n);
    printf("[test] body %d bytes, first 60: %.60s\n", bn, qb_body());
    grab_title(body, bn);
    printf("[test] title: %.70s\n", g_title);
    printf("[test] ---- rendered ----\n");
    ll = 0;
    lw = 0;
    html_render(body, bn);
    printf("[test] ---- end ----\n");
    printf("[test] 失败项 %d\n", fails);
    return (st == 0 && bn > 0 && fails == 0) ? 0 : 1;
}
