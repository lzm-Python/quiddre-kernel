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

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s response.raw\n", argv[0]);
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
    return st == 0 && bn > 0 ? 0 : 1;
}
