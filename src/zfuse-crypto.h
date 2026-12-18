/* zfuse-crypto.h —— 归档加密原语（纯 C，仅依赖 Windows CNG 的随机源）
 *
 * 提供：
 *   AES-256-CTR          —— 流加密，长度不变，按块独立、可并行
 *   HMAC-SHA256          —— 认证标签（先加密后认证，覆盖帧头与密文）
 *   PBKDF2-HMAC-SHA256   —— 口令派生（64 字节：前 32 加密密钥，后 32 认证密钥）
 *
 * 容器头（52 字节，明文存放，不含任何秘密）：
 *   偏移  长度  内容
 *   0     4     魔数（"ZPK3" 或 "PAK2"）
 *   4     1     版本 = 1
 *   5     1     KDF = 1（PBKDF2-HMAC-SHA256）
 *   6     1     密码套件 = 1（AES-256-CTR + HMAC-SHA256）
 *   7     1     保留 = 0
 *   8     4     PBKDF2 迭代次数（小端）
 *   12    16    盐（随机）
 *   28    8     随机前缀 nonce（CTR 计数器块的前 8 字节）
 *   36    16    口令校验值 = HMAC-SHA256(mac_key, 标签 || 魔数 || 盐 || nonce) 的前 16 字节
 *
 * 帧标签 = HMAC-SHA256(mac_key, "zfuse-frame-v1" || 帧号(u32 小端) || 帧头(8 字节) || 密文)
 * CTR 计数器块(16 字节) = nonce(8) || 帧号(u32 小端) || 块计数(u32 小端，从 0 起)
 */
#ifndef ZFUSE_CRYPTO_H
#define ZFUSE_CRYPTO_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ZFUSE_CRYPTO_HDR        52u
#define ZFUSE_CRYPTO_TAG        32u
#define ZFUSE_CRYPTO_VERIFIER   16u
#define ZFUSE_CRYPTO_MAXPW      1024u

#define ZFUSE_KDF_DEFAULT_ITERS 600000u
#define ZFUSE_KDF_MIN_ITERS     1000u
#define ZFUSE_KDF_MAX_ITERS     4000000u   /* 解码端上限：防止恶意归档用超大迭代数拖死 CPU */

typedef struct {
    uint8_t  enc_key[32];
    uint8_t  mac_key[32];
    uint8_t  nonce[8];
    uint32_t iters;
} ZfCrypto;

/* 用系统随机源填满 buf。0 = 成功，-1 = 失败。 */
int zfuse_random(uint8_t *buf, size_t n);

/* 生成新容器头并派生密钥。返回 0 成功；-1 = 参数非法 / 随机源失败。 */
int zfuse_crypto_seal_header(const uint8_t magic[4], const uint8_t *pw, size_t pwlen,
                             uint32_t iters, uint8_t hdr[ZFUSE_CRYPTO_HDR], ZfCrypto *out);

/* 只检查容器头结构（不派生密钥、不校验口令）：0 = 合法，-1 = 非法。 */
int zfuse_crypto_check_header(const uint8_t hdr[ZFUSE_CRYPTO_HDR], const uint8_t magic[4]);

/* 校验容器头并派生密钥。返回 0 成功；-1 = 头部格式非法；-2 = 口令错误。 */
int zfuse_crypto_open_header(const uint8_t hdr[ZFUSE_CRYPTO_HDR], const uint8_t magic[4],
                             const uint8_t *pw, size_t pwlen, ZfCrypto *out);

/* AES-256-CTR：就地异或 data[0..len)。idx = 帧号（同一密钥下不得重复使用同一 idx）。 */
void zfuse_crypto_ctr(const ZfCrypto *c, uint32_t idx, uint8_t *data, size_t len);

/* 计算 / 校验一帧的 HMAC-SHA256 标签（覆盖帧号、8 字节帧头与密文）。 */
void zfuse_crypto_tag(const ZfCrypto *c, uint32_t idx, const uint8_t hdr8[8],
                      const uint8_t *ct, size_t len, uint8_t tag[ZFUSE_CRYPTO_TAG]);
int  zfuse_crypto_verify(const ZfCrypto *c, uint32_t idx, const uint8_t hdr8[8],
                         const uint8_t *ct, size_t len, const uint8_t tag[ZFUSE_CRYPTO_TAG]);

/* 擦除密钥材料。 */
void zfuse_crypto_wipe(ZfCrypto *c);
void zfuse_secure_wipe(void *p, size_t n);

/* 取口令：优先环境变量 ZFUSE_PASS（UTF-8 编码后的字节）；
 * 没有设置且 prompt != NULL 且标准输入是控制台时，打印 prompt 并无回显读取。
 * prompt == NULL 表示只读环境变量，不交互。
 * 返回字节数（0 = 没拿到口令），-1 = 编码/读取失败。 */
int zfuse_get_password(uint8_t *buf, size_t cap, const char *prompt);

/* 读环境变量 ZFUSE_KDF_ITERS（供测试/调优）；不在 [MIN,MAX] 内则用默认值。 */
uint32_t zfuse_kdf_default_iters(void);

#ifdef __cplusplus
}
#endif

#endif /* ZFUSE_CRYPTO_H */
