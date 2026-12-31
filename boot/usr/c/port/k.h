/* 用户态的 k.h 替身（QK 0.3 第二刀：把 TLS 搬出内核）
 *
 * kernel/crypto.c、pk.c、x509.c、tls.c 这四份源码不复制、不改写，内核和
 * 用户态各编一份。它们在文件里写的是 #include "k.h"，引号包含会先在源文件
 * 自己那个目录里找，所以拿到的是 kernel/k.h。这里把同一个头文件守卫
 * QK_K_H 先占住，kernel/k.h 的内容就整段被跳过，真正生效的是下面这份
 * "用户态口径"的声明：同样的类型、同样的原型，但外部依赖换成用户态的。
 *
 * 于是"第二刀"不是重写一遍 TLS，而是把同一份实现换到另一个宿主里跑。
 */
#ifndef QK_K_H
#define QK_K_H

#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>

/* ---------- 密码学（crypto.c） ---------- */
struct sha256 {
    uint32_t h[8];
    uint64_t len;
    uint8_t buf[64];
    int fill;
};

void crypto_random(uint8_t *out, int n);
void sha256_init(struct sha256 *s);
void sha256_update(struct sha256 *s, const void *data, int n);
void sha256_final(struct sha256 *s, uint8_t out[32]);
void sha256(const void *data, int n, uint8_t out[32]);
void hmac_sha256(const uint8_t *key, int klen, const uint8_t *data, int dlen, uint8_t out[32]);
void hkdf_extract(const uint8_t *salt, int slen, const uint8_t *ikm, int ilen, uint8_t out[32]);
void hkdf_expand_label(const uint8_t secret[32], const char *label, const uint8_t *ctx, int clen,
                       uint8_t *out, int olen);
void aes128_expand(const uint8_t key[16], uint8_t rk[176]);
void aes128_encrypt_block(const uint8_t rk[176], const uint8_t in[16], uint8_t out[16]);
void gcm_encrypt(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *aad, int alen,
                 const uint8_t *in, int n, uint8_t *out);
int gcm_decrypt(const uint8_t key[16], const uint8_t nonce[12], const uint8_t *aad, int alen,
                const uint8_t *in, int n, uint8_t *out);
void x25519(uint8_t out[32], const uint8_t scalar[32], const uint8_t point[32]);
int crypto_selftest(void);
void sha384(const void *data, int n, uint8_t out[48]);
void sha512(const void *data, int n, uint8_t out[64]);

/* ---------- 公钥验签（pk.c） ---------- */
enum { CURVE_P256 = 1, CURVE_P384 = 2 };
int ecdsa_verify(int curve_id, const uint8_t *pub, int publen, const uint8_t *hash, int hlen,
                 const uint8_t *sig, int siglen);
int rsa_pkcs1_verify(const uint8_t *n, int nlen, const uint8_t *e, int elen, const uint8_t *sig,
                     int siglen, const uint8_t *hash, int hlen, int hash_id);

/* ---------- X.509（x509.c） ---------- */
struct x509_key {
    int kind; /* 1 EC, 2 RSA */
    int curve;
    const uint8_t *pub;
    int publen;
    const uint8_t *n;
    int nlen;
    const uint8_t *e;
    int elen;
};

struct x509_root {
    const uint8_t *der;
    int len;
};

extern const struct x509_root g_roots[];
extern const int g_root_count;
extern const uint8_t g_root_testenv[];
extern const int g_root_testenv_len;

int x509_leaf_key(const uint8_t *der, int len, struct x509_key *k);
int x509_sig_check(const struct x509_key *k, int alg, const uint8_t *msg, int mlen, const uint8_t *sig,
                   int siglen);
void x509_time_selftest(void);
int x509_verify(const uint8_t **ders, const int *lens, int count, const char *host, char *why,
                int whycap, char *cn_out, int cncap);

/* ---------- TLS（tls.c） ---------- */
int tls_https_get(const char *host, const char *path, char *out, int cap);
void tls_selftest(void);

/* ---------- 宿主差异：用户态这几个换成自己的实现 ----------
 * kprintf 走控制台（串口/终端都由内核的 fd 1 兜着）；
 * tcp_* 与 net_resolve 走 74 号系统调用转给 netd。 */
void kprintf(const char *fmt, ...);
void kputc(char c);
uint64_t timer_ticks(void);
void net_wait(int ms);
int net_ready(void);
struct rtc_time {
    int year, mon, day, hour, min, sec, wday;
};
int rtc_read(struct rtc_time *t);
int net_resolve(const char *name, uint8_t ip[4], uint32_t timeout_ms);
int net_gateway(unsigned char gw[4]);
int net_tcp_probe(const unsigned char ip[4], unsigned short port, int *rc_out);
int tcp_connect(const uint8_t ip[4], uint16_t port, uint32_t timeout_ms);
int tcp_send(int idx, const void *buf, int len);
int tcp_recv(int idx, void *buf, int cap, uint32_t timeout_ms);
int tcp_close(int idx);
int tcp_state(int idx);
int tcp_peer_closed(int idx);

#endif /* QK_K_H */
