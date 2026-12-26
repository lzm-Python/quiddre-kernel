/* ktls.c —— 把内核那四份密码学/证书/TLS 源码，按用户端口径再编一份
 *
 * 关键在顺序：crypto.c 提供 sha256/aes-gcm/x25519，pk.c 在其上做大数与验签，
 * x509.c 再往上解析证书链，tls.c 最后把它们串成一次 https 取页。
 * 同一个 TU 里按这个顺序展开，跨文件的调用都能就地看见定义。
 *
 * 这让内核可以只保留"转发"这一层：TLS 的握手、记录层加解密、证书链校验
 * 全在 ring3 里跑，进程崩了只崩这一支，内核不带任何网络协议状态机。
 */

#include "port/k.h" /* 先把 QK_K_H 占住，kernel/k.h 就会被整段跳过 */

#include "../../../kernel/tls/crypto.c"
#include "../../../kernel/tls/pk.c"
#include "../../../kernel/tls/roots.c" /* 根证书库：证书链校验要它 */
#include "../../../kernel/tls/x509.c"
#include "../../../kernel/tls/tls.c"
