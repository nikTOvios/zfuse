/* zfuse-crypto.c —— 归档加密原语（AES-256-CTR + HMAC-SHA256 + PBKDF2-HMAC-SHA256）
 *
 * 全部从零实现，只额外链接 Windows CNG 的 BCryptGenRandom 作随机源（-lbcrypt）。
 * 正确性由文件末尾的 ZFUSE_CRYPTO_TEST 自检覆盖（FIPS-197 / RFC 4231 / PBKDF2 已知向量）。
 */
#define _CRT_SECURE_NO_WARNINGS
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <windows.h>
#include <bcrypt.h>
#include "zfuse-crypto.h"

/* ================= 小工具 ================= */
void zfuse_secure_wipe(void *p, size_t n)
{
    volatile uint8_t *q = (volatile uint8_t *)p;
    while (n--) *q++ = 0;
}

static void put32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static uint32_t get32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}
static void put32be(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v >> 24); p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8); p[3] = (uint8_t)v;
}
static int ct_memcmp(const uint8_t *a, const uint8_t *b, size_t n)
{
    uint8_t d = 0;
    size_t i;
    for (i = 0; i < n; i++) d |= (uint8_t)(a[i] ^ b[i]);
    return d != 0;
}

/* ================= 随机源 ================= */
int zfuse_random(uint8_t *buf, size_t n)
{
    while (n > 0) {
        ULONG ask = (n > 0x40000000u) ? 0x40000000u : (ULONG)n;
        if (BCryptGenRandom(NULL, buf, ask, BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) return -1;
        buf += ask; n -= ask;
    }
    return 0;
}

/* ================= SHA-256 ================= */
typedef struct {
    uint32_t h[8];
    uint64_t bits;
    uint8_t  buf[64];
    size_t   n;
} Sha256;

static const uint32_t K256[64] = {
    0x428a2f98u,0x71374491u,0xb5c0fbcfu,0xe9b5dba5u,0x3956c25bu,0x59f111f1u,0x923f82a4u,0xab1c5ed5u,
    0xd807aa98u,0x12835b01u,0x243185beu,0x550c7dc3u,0x72be5d74u,0x80deb1feu,0x9bdc06a7u,0xc19bf174u,
    0xe49b69c1u,0xefbe4786u,0x0fc19dc6u,0x240ca1ccu,0x2de92c6fu,0x4a7484aau,0x5cb0a9dcu,0x76f988dau,
    0x983e5152u,0xa831c66du,0xb00327c8u,0xbf597fc7u,0xc6e00bf3u,0xd5a79147u,0x06ca6351u,0x14292967u,
    0x27b70a85u,0x2e1b2138u,0x4d2c6dfcu,0x53380d13u,0x650a7354u,0x766a0abbu,0x81c2c92eu,0x92722c85u,
    0xa2bfe8a1u,0xa81a664bu,0xc24b8b70u,0xc76c51a3u,0xd192e819u,0xd6990624u,0xf40e3585u,0x106aa070u,
    0x19a4c116u,0x1e376c08u,0x2748774cu,0x34b0bcb5u,0x391c0cb3u,0x4ed8aa4au,0x5b9cca4fu,0x682e6ff3u,
    0x748f82eeu,0x78a5636fu,0x84c87814u,0x8cc70208u,0x90befffau,0xa4506cebu,0xbef9a3f7u,0xc67178f2u
};

#define ROR32(x,n) (((x)>>(n))|((x)<<(32-(n))))

static void sha256_block(uint32_t h[8], const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, hh;
    int i;
    for (i = 0; i < 16; i++) w[i] = get32be(p + 4 * i);
    for (i = 16; i < 64; i++) {
        uint32_t s0 = ROR32(w[i-15], 7) ^ ROR32(w[i-15], 18) ^ (w[i-15] >> 3);
        uint32_t s1 = ROR32(w[i-2], 17) ^ ROR32(w[i-2], 19) ^ (w[i-2] >> 10);
        w[i] = w[i-16] + s0 + w[i-7] + s1;
    }
    a = h[0]; b = h[1]; c = h[2]; d = h[3];
    e = h[4]; f = h[5]; g = h[6]; hh = h[7];
    for (i = 0; i < 64; i++) {
        uint32_t S1 = ROR32(e, 6) ^ ROR32(e, 11) ^ ROR32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t t1 = hh + S1 + ch + K256[i] + w[i];
        uint32_t S0 = ROR32(a, 2) ^ ROR32(a, 13) ^ ROR32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        hh = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    h[0] += a; h[1] += b; h[2] += c; h[3] += d;
    h[4] += e; h[5] += f; h[6] += g; h[7] += hh;
}

static void sha256_init(Sha256 *s)
{
    s->h[0] = 0x6a09e667u; s->h[1] = 0xbb67ae85u; s->h[2] = 0x3c6ef372u; s->h[3] = 0xa54ff53au;
    s->h[4] = 0x510e527fu; s->h[5] = 0x9b05688cu; s->h[6] = 0x1f83d9abu; s->h[7] = 0x5be0cd19u;
    s->bits = 0; s->n = 0;
}

static void sha256_update(Sha256 *s, const uint8_t *p, size_t n)
{
    s->bits += (uint64_t)n * 8u;
    if (s->n) {
        size_t take = 64 - s->n;
        if (take > n) take = n;
        memcpy(s->buf + s->n, p, take);
        s->n += take; p += take; n -= take;
        if (s->n == 64) { sha256_block(s->h, s->buf); s->n = 0; }
    }
    while (n >= 64) { sha256_block(s->h, p); p += 64; n -= 64; }
    if (n) { memcpy(s->buf, p, n); s->n = n; }
}

static void sha256_final(Sha256 *s, uint8_t out[32])
{
    uint64_t bits = s->bits;
    size_t i = s->n;
    int k;
    s->buf[i++] = 0x80;
    if (i > 56) {
        memset(s->buf + i, 0, 64 - i);
        sha256_block(s->h, s->buf);
        i = 0;
    }
    memset(s->buf + i, 0, 56 - i);
    for (k = 0; k < 8; k++) s->buf[56 + k] = (uint8_t)(bits >> (56 - 8 * k));
    sha256_block(s->h, s->buf);
    for (k = 0; k < 8; k++) put32be(out + 4 * k, s->h[k]);
    zfuse_secure_wipe(s, sizeof(*s));
}

static void sha256_oneshot(const uint8_t *p, size_t n, uint8_t out[32])
{
    Sha256 s; sha256_init(&s); sha256_update(&s, p, n); sha256_final(&s, out);
}

/* ================= HMAC-SHA256 ================= */
typedef struct { Sha256 ipad, opad; } HMacKey;

static void hmac_key_init(HMacKey *hk, const uint8_t *key, size_t keylen)
{
    uint8_t k[64], p[64];
    int i;
    memset(k, 0, sizeof(k));
    if (keylen > 64) sha256_oneshot(key, keylen, k);
    else memcpy(k, key, keylen);
    for (i = 0; i < 64; i++) p[i] = (uint8_t)(k[i] ^ 0x36);
    sha256_init(&hk->ipad); sha256_update(&hk->ipad, p, 64);
    for (i = 0; i < 64; i++) p[i] = (uint8_t)(k[i] ^ 0x5c);
    sha256_init(&hk->opad); sha256_update(&hk->opad, p, 64);
    zfuse_secure_wipe(k, sizeof(k));
    zfuse_secure_wipe(p, sizeof(p));
}

static void hmac_finish(const HMacKey *hk, Sha256 *inner, uint8_t out[32])
{
    uint8_t ih[32];
    Sha256 o = hk->opad;
    sha256_final(inner, ih);
    sha256_update(&o, ih, 32);
    sha256_final(&o, out);
    zfuse_secure_wipe(ih, sizeof(ih));
}

#ifdef ZFUSE_CRYPTO_TEST
/* 一次性 HMAC：拼接 label || a || b 三段（任一段可为空）；仅自检使用 */
static void hmac3(HMacKey *hk, const uint8_t *a, size_t al, const uint8_t *b, size_t bl,
                  const uint8_t *c, size_t cl, uint8_t out[32])
{
    Sha256 s = hk->ipad;
    if (al) sha256_update(&s, a, al);
    if (bl) sha256_update(&s, b, bl);
    if (cl) sha256_update(&s, c, cl);
    hmac_finish(hk, &s, out);
    zfuse_secure_wipe(&s, sizeof(s));
}
#endif

/* ================= PBKDF2-HMAC-SHA256 ================= */
static void pbkdf2_sha256(const uint8_t *pw, size_t pwlen, const uint8_t *salt, size_t saltlen,
                          uint32_t iters, uint8_t out[64])
{
    HMacKey hk;
    uint32_t blk;
    hmac_key_init(&hk, pw, pwlen);
    for (blk = 1; blk <= 2; blk++) {
        uint8_t cnt[4], u[32], t[32], ih[32];
        uint32_t it;
        int k;
        cnt[0] = (uint8_t)(blk >> 24); cnt[1] = (uint8_t)(blk >> 16);
        cnt[2] = (uint8_t)(blk >> 8);  cnt[3] = (uint8_t)blk;
        {   Sha256 s = hk.ipad;
            sha256_update(&s, salt, saltlen);
            sha256_update(&s, cnt, 4);
            hmac_finish(&hk, &s, u);
            zfuse_secure_wipe(&s, sizeof(s));
        }
        memcpy(t, u, 32);
        for (it = 1; it < iters; it++) {
            Sha256 s = hk.ipad;
            sha256_update(&s, u, 32);
            /* 手工算内层：避免把 u 复制成 ih 再走 hmac_finish 的两次拷贝 */
            sha256_final(&s, ih);
            {   Sha256 o = hk.opad;
                sha256_update(&o, ih, 32);
                sha256_final(&o, u);
            }
            for (k = 0; k < 32; k++) t[k] ^= u[k];
        }
        memcpy(out + (blk - 1) * 32, t, 32);
        zfuse_secure_wipe(u, sizeof(u));
        zfuse_secure_wipe(t, sizeof(t));
        zfuse_secure_wipe(ih, sizeof(ih));
    }
    zfuse_secure_wipe(&hk, sizeof(hk));
}

/* ================= AES-256 ================= */
static const uint8_t SBOX[256] = {
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16
};

typedef struct { uint32_t rk[60]; } Aes256;

static uint32_t g_te0[256];
static int g_aes_ready = 0;

static uint8_t xtime8(uint8_t x)
{
    return (uint8_t)((uint8_t)(x << 1) ^ ((x & 0x80u) ? 0x1bu : 0u));
}

static void aes_init(void)
{
    int i;
    if (g_aes_ready) return;
    for (i = 0; i < 256; i++) {
        uint8_t s = SBOX[i], s2 = xtime8(s), s3 = (uint8_t)(s2 ^ s);
        g_te0[i] = ((uint32_t)s2 << 24) | ((uint32_t)s << 16) | ((uint32_t)s << 8) | (uint32_t)s3;
    }
    g_aes_ready = 1;
}

static uint32_t sub_word(uint32_t w)
{
    return ((uint32_t)SBOX[(w >> 24) & 0xFFu] << 24) | ((uint32_t)SBOX[(w >> 16) & 0xFFu] << 16) |
           ((uint32_t)SBOX[(w >> 8) & 0xFFu] << 8) | (uint32_t)SBOX[w & 0xFFu];
}

static void aes256_expand(const uint8_t key[32], Aes256 *a)
{
    uint32_t *w = a->rk;
    uint32_t rcon = 1;
    int i;
    for (i = 0; i < 8; i++) w[i] = get32be(key + 4 * i);
    for (i = 8; i < 60; i++) {
        uint32_t t = w[i - 1];
        if (i % 8 == 0) {
            t = sub_word((t << 8) | (t >> 24)) ^ (rcon << 24);
            rcon = xtime8((uint8_t)rcon);
        } else if (i % 8 == 4) {
            t = sub_word(t);
        }
        w[i] = w[i - 8] ^ t;
    }
}

#define ROTR32(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void aes256_encrypt_block(const Aes256 *ks, const uint8_t in[16], uint8_t out[16])
{
    const uint32_t *rk = ks->rk;
    uint32_t s0 = get32be(in), s1 = get32be(in + 4), s2 = get32be(in + 8), s3 = get32be(in + 12);
    uint32_t y0, y1, y2, y3;
    int r;
    s0 ^= rk[0]; s1 ^= rk[1]; s2 ^= rk[2]; s3 ^= rk[3];
    for (r = 1; r < 14; r++) {
        uint32_t t0 = g_te0[s0 >> 24] ^ ROTR32(g_te0[(s1 >> 16) & 0xFFu], 8) ^
                      ROTR32(g_te0[(s2 >> 8) & 0xFFu], 16) ^ ROTR32(g_te0[s3 & 0xFFu], 24) ^ rk[4 * r];
        uint32_t t1 = g_te0[s1 >> 24] ^ ROTR32(g_te0[(s2 >> 16) & 0xFFu], 8) ^
                      ROTR32(g_te0[(s3 >> 8) & 0xFFu], 16) ^ ROTR32(g_te0[s0 & 0xFFu], 24) ^ rk[4 * r + 1];
        uint32_t t2 = g_te0[s2 >> 24] ^ ROTR32(g_te0[(s3 >> 16) & 0xFFu], 8) ^
                      ROTR32(g_te0[(s0 >> 8) & 0xFFu], 16) ^ ROTR32(g_te0[s1 & 0xFFu], 24) ^ rk[4 * r + 2];
        uint32_t t3 = g_te0[s3 >> 24] ^ ROTR32(g_te0[(s0 >> 16) & 0xFFu], 8) ^
                      ROTR32(g_te0[(s1 >> 8) & 0xFFu], 16) ^ ROTR32(g_te0[s2 & 0xFFu], 24) ^ rk[4 * r + 3];
        s0 = t0; s1 = t1; s2 = t2; s3 = t3;
    }
    y0 = ((uint32_t)SBOX[s0 >> 24] << 24) | ((uint32_t)SBOX[(s1 >> 16) & 0xFFu] << 16) |
         ((uint32_t)SBOX[(s2 >> 8) & 0xFFu] << 8) | (uint32_t)SBOX[s3 & 0xFFu];
    y1 = ((uint32_t)SBOX[s1 >> 24] << 24) | ((uint32_t)SBOX[(s2 >> 16) & 0xFFu] << 16) |
         ((uint32_t)SBOX[(s3 >> 8) & 0xFFu] << 8) | (uint32_t)SBOX[s0 & 0xFFu];
    y2 = ((uint32_t)SBOX[s2 >> 24] << 24) | ((uint32_t)SBOX[(s3 >> 16) & 0xFFu] << 16) |
         ((uint32_t)SBOX[(s0 >> 8) & 0xFFu] << 8) | (uint32_t)SBOX[s1 & 0xFFu];
    y3 = ((uint32_t)SBOX[s3 >> 24] << 24) | ((uint32_t)SBOX[(s0 >> 16) & 0xFFu] << 16) |
         ((uint32_t)SBOX[(s1 >> 8) & 0xFFu] << 8) | (uint32_t)SBOX[s2 & 0xFFu];
    put32be(out,      y0 ^ rk[56]);
    put32be(out + 4,  y1 ^ rk[57]);
    put32be(out + 8,  y2 ^ rk[58]);
    put32be(out + 12, y3 ^ rk[59]);
}

/* ================= AES-256-CTR ================= */
void zfuse_crypto_ctr(const ZfCrypto *c, uint32_t idx, uint8_t *data, size_t len)
{
    Aes256 ks;
    uint8_t cb[16], kb[16];
    uint32_t n = 0;
    size_t off = 0;
    if (!g_aes_ready) aes_init();
    aes256_expand(c->enc_key, &ks);
    memcpy(cb, c->nonce, 8);
    cb[8] = (uint8_t)idx; cb[9] = (uint8_t)(idx >> 8);
    cb[10] = (uint8_t)(idx >> 16); cb[11] = (uint8_t)(idx >> 24);
    while (off < len) {
        size_t take = len - off;
        size_t i;
        cb[12] = (uint8_t)n; cb[13] = (uint8_t)(n >> 8);
        cb[14] = (uint8_t)(n >> 16); cb[15] = (uint8_t)(n >> 24);
        aes256_encrypt_block(&ks, cb, kb);
        if (take > 16) take = 16;
        for (i = 0; i < take; i++) data[off + i] ^= kb[i];
        off += take;
        n++;
        if (n == 0 && off < len) { /* 单帧超过 64 GiB：调用方不该走到这里，拒绝继续复用计数器 */
            memset(data + off, 0, len - off);
            break;
        }
    }
    zfuse_secure_wipe(&ks, sizeof(ks));
    zfuse_secure_wipe(cb, sizeof(cb));
    zfuse_secure_wipe(kb, sizeof(kb));
}

/* ================= 头部、校验与标签 ================= */
static const char VERIFY_LABEL[] = "zfuse-verify-v1";
static const char FRAME_LABEL[]  = "zfuse-frame-v1";

static void compute_verifier(const ZfCrypto *c, const uint8_t magic[4], const uint8_t salt[16],
                             const uint8_t nonce[8], uint8_t out[ZFUSE_CRYPTO_VERIFIER])
{
    HMacKey hk;
    Sha256 s;
    uint8_t full[32];
    hmac_key_init(&hk, c->mac_key, 32);
    s = hk.ipad;
    sha256_update(&s, (const uint8_t *)VERIFY_LABEL, sizeof(VERIFY_LABEL) - 1);
    sha256_update(&s, magic, 4);
    sha256_update(&s, salt, 16);
    sha256_update(&s, nonce, 8);
    hmac_finish(&hk, &s, full);
    memcpy(out, full, ZFUSE_CRYPTO_VERIFIER);
    zfuse_secure_wipe(full, sizeof(full));
    zfuse_secure_wipe(&hk, sizeof(hk));
    zfuse_secure_wipe(&s, sizeof(s));
}

int zfuse_crypto_seal_header(const uint8_t magic[4], const uint8_t *pw, size_t pwlen,
                             uint32_t iters, uint8_t hdr[ZFUSE_CRYPTO_HDR], ZfCrypto *out)
{
    uint8_t salt[16], nonce[8], dk[64], vf[ZFUSE_CRYPTO_VERIFIER];
    ZfCrypto c;
    if (!magic || !pw || pwlen == 0 || pwlen > ZFUSE_CRYPTO_MAXPW || !hdr || !out) return -1;
    if (iters < ZFUSE_KDF_MIN_ITERS || iters > ZFUSE_KDF_MAX_ITERS) return -1;
    aes_init();
    if (zfuse_random(salt, sizeof(salt)) != 0) return -1;
    if (zfuse_random(nonce, sizeof(nonce)) != 0) return -1;
    pbkdf2_sha256(pw, pwlen, salt, 16, iters, dk);
    memcpy(c.enc_key, dk, 32);
    memcpy(c.mac_key, dk + 32, 32);
    memcpy(c.nonce, nonce, 8);
    c.iters = iters;
    zfuse_secure_wipe(dk, sizeof(dk));

    memcpy(hdr, magic, 4);
    hdr[4] = 1; hdr[5] = 1; hdr[6] = 1; hdr[7] = 0;
    put32le(hdr + 8, iters);
    memcpy(hdr + 12, salt, 16);
    memcpy(hdr + 28, nonce, 8);
    compute_verifier(&c, magic, salt, nonce, vf);
    memcpy(hdr + 36, vf, ZFUSE_CRYPTO_VERIFIER);
    zfuse_secure_wipe(vf, sizeof(vf));
    *out = c;
    zfuse_secure_wipe(&c, sizeof(c));
    return 0;
}

int zfuse_crypto_check_header(const uint8_t hdr[ZFUSE_CRYPTO_HDR], const uint8_t magic[4])
{
    uint32_t iters;
    if (!hdr || !magic) return -1;
    if (memcmp(hdr, magic, 4) != 0) return -1;
    if (hdr[4] != 1 || hdr[5] != 1 || hdr[6] != 1 || hdr[7] != 0) return -1;
    iters = get32le(hdr + 8);
    if (iters < ZFUSE_KDF_MIN_ITERS || iters > ZFUSE_KDF_MAX_ITERS) return -1;
    return 0;
}

int zfuse_crypto_open_header(const uint8_t hdr[ZFUSE_CRYPTO_HDR], const uint8_t magic[4],
                             const uint8_t *pw, size_t pwlen, ZfCrypto *out)
{
    uint32_t iters;
    uint8_t dk[64], vf[ZFUSE_CRYPTO_VERIFIER];
    ZfCrypto c;
    if (!hdr || !magic || !pw || pwlen == 0 || pwlen > ZFUSE_CRYPTO_MAXPW || !out) return -1;
    if (zfuse_crypto_check_header(hdr, magic) != 0) return -1;
    iters = get32le(hdr + 8);
    aes_init();
    pbkdf2_sha256(pw, pwlen, hdr + 12, 16, iters, dk);
    memcpy(c.enc_key, dk, 32);
    memcpy(c.mac_key, dk + 32, 32);
    memcpy(c.nonce, hdr + 28, 8);
    c.iters = iters;
    zfuse_secure_wipe(dk, sizeof(dk));
    compute_verifier(&c, magic, hdr + 12, hdr + 28, vf);
    if (ct_memcmp(vf, hdr + 36, ZFUSE_CRYPTO_VERIFIER) != 0) {
        zfuse_secure_wipe(vf, sizeof(vf));
        zfuse_secure_wipe(&c, sizeof(c));
        return -2;
    }
    zfuse_secure_wipe(vf, sizeof(vf));
    *out = c;
    zfuse_secure_wipe(&c, sizeof(c));
    return 0;
}

void zfuse_crypto_tag(const ZfCrypto *c, uint32_t idx, const uint8_t hdr8[8],
                      const uint8_t *ct, size_t len, uint8_t tag[ZFUSE_CRYPTO_TAG])
{
    HMacKey hk;
    Sha256 s;
    uint8_t ib[4];
    ib[0] = (uint8_t)idx; ib[1] = (uint8_t)(idx >> 8);
    ib[2] = (uint8_t)(idx >> 16); ib[3] = (uint8_t)(idx >> 24);
    hmac_key_init(&hk, c->mac_key, 32);
    s = hk.ipad;
    sha256_update(&s, (const uint8_t *)FRAME_LABEL, sizeof(FRAME_LABEL) - 1);
    sha256_update(&s, ib, 4);
    if (hdr8) sha256_update(&s, hdr8, 8);
    if (len && ct) sha256_update(&s, ct, len);
    hmac_finish(&hk, &s, tag);
    zfuse_secure_wipe(&hk, sizeof(hk));
    zfuse_secure_wipe(&s, sizeof(s));
}

int zfuse_crypto_verify(const ZfCrypto *c, uint32_t idx, const uint8_t hdr8[8],
                        const uint8_t *ct, size_t len, const uint8_t tag[ZFUSE_CRYPTO_TAG])
{
    uint8_t want[ZFUSE_CRYPTO_TAG];
    int bad;
    zfuse_crypto_tag(c, idx, hdr8, ct, len, want);
    bad = ct_memcmp(want, tag, ZFUSE_CRYPTO_TAG);
    zfuse_secure_wipe(want, sizeof(want));
    return bad ? -1 : 0;
}

void zfuse_crypto_wipe(ZfCrypto *c)
{
    if (c) zfuse_secure_wipe(c, sizeof(*c));
}

/* ================= 口令输入 ================= */
int zfuse_get_password(uint8_t *buf, size_t cap, const char *prompt)
{
    wchar_t w[512];
    DWORD n;
    if (!buf || cap == 0) return -1;
    n = GetEnvironmentVariableW(L"ZFUSE_PASS", w, 512);
    if (n > 0 && n < 512) {
        int m = WideCharToMultiByte(CP_UTF8, 0, w, (int)n, (char *)buf, (int)cap, NULL, NULL);
        zfuse_secure_wipe(w, sizeof(w));
        return (m > 0) ? m : -1;
    }
    zfuse_secure_wipe(w, sizeof(w));
    if (!prompt) return 0;
    {
        HANDLE hi = GetStdHandle(STD_INPUT_HANDLE);
        HANDLE he = GetStdHandle(STD_ERROR_HANDLE);
        DWORD mode = 0, got = 0;
        BOOL ok;
        int m;
        if (hi == INVALID_HANDLE_VALUE || hi == NULL) return 0;
        if (!GetConsoleMode(hi, &mode)) return 0;      /* 不是控制台：无法安全地无回显读取 */
        if (he != INVALID_HANDLE_VALUE && he != NULL) {
            DWORD wr = 0;
            WriteFile(he, prompt, (DWORD)strlen(prompt), &wr, NULL);
        }
        SetConsoleMode(hi, mode & ~(DWORD)ENABLE_ECHO_INPUT);
        ok = ReadConsoleW(hi, w, 500, &got, NULL);
        SetConsoleMode(hi, mode);
        if (he != INVALID_HANDLE_VALUE && he != NULL) {
            DWORD wr = 0;
            WriteFile(he, "\r\n", 2, &wr, NULL);
        }
        if (!ok) { zfuse_secure_wipe(w, sizeof(w)); return -1; }
        while (got > 0 && (w[got - 1] == L'\r' || w[got - 1] == L'\n' || w[got - 1] == L'\x1a')) got--;
        if (got == 0) { zfuse_secure_wipe(w, sizeof(w)); return 0; }
        m = WideCharToMultiByte(CP_UTF8, 0, w, (int)got, (char *)buf, (int)cap, NULL, NULL);
        zfuse_secure_wipe(w, sizeof(w));
        return (m > 0) ? m : -1;
    }
}

uint32_t zfuse_kdf_default_iters(void)
{
    wchar_t w[32];
    DWORD n = GetEnvironmentVariableW(L"ZFUSE_KDF_ITERS", w, 32);
    if (n > 0 && n < 32) {
        wchar_t *end = NULL;
        long v = wcstol(w, &end, 10);
        if (end && *end == 0 && v >= (long)ZFUSE_KDF_MIN_ITERS && v <= (long)ZFUSE_KDF_MAX_ITERS)
            return (uint32_t)v;
    }
    return ZFUSE_KDF_DEFAULT_ITERS;
}

/* ================= 自检（-DZFUSE_CRYPTO_TEST 时编译进独立测试程序） ================= */
#ifdef ZFUSE_CRYPTO_TEST
static int hex_check(const uint8_t *got, const char *hex, size_t n, const char *name)
{
    static const char *H = "0123456789abcdef";
    size_t i;
    int bad = 0;
    for (i = 0; i < n; i++) {
        uint8_t want = (uint8_t)((strchr(H, hex[2 * i]) - H) * 16 + (strchr(H, hex[2 * i + 1]) - H));
        if (got[i] != want) bad = 1;
    }
    printf("  %-28s %s\n", name, bad ? "FAIL" : "PASS");
    return bad;
}

static int hex2bin(const char *hex, uint8_t *out, size_t n)
{
    static const char *H = "0123456789abcdef";
    size_t i;
    for (i = 0; i < n; i++) {
        const char *a = strchr(H, hex[2 * i]);
        const char *b = strchr(H, hex[2 * i + 1]);
        if (!a || !b) return -1;
        out[i] = (uint8_t)((a - H) * 16 + (b - H));
    }
    return 0;
}

int main(void)
{
    int fail = 0;
    uint8_t out[64], buf[64];

    printf("[SHA-256]\n");
    sha256_oneshot((const uint8_t *)"abc", 3, out);
    fail |= hex_check(out, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad", 32, "\"abc\"");
    sha256_oneshot((const uint8_t *)"", 0, out);
    fail |= hex_check(out, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855", 32, "empty");
    {   /* 跨 64 字节边界 */
        uint8_t msg[200];
        memset(msg, 'a', sizeof(msg));
        sha256_oneshot(msg, 200, out);
        fail |= hex_check(out, "c2a908d98f5df987ade41b5fce213067efbcc21ef2240212a41e54b5e7c28ae5", 32, "200x'a'");
    }

    printf("[HMAC-SHA256 RFC 4231 case 2]\n");
    {   HMacKey hk;
        hmac_key_init(&hk, (const uint8_t *)"Jefe", 4);
        hmac3(&hk, (const uint8_t *)"what do ya want for nothing?", 28, NULL, 0, NULL, 0, out);
        fail |= hex_check(out, "5bdcc146bf60754e6a042426089575c75a003f089d2739839dec58b964ec3843", 32, "Jefe");
    }

    printf("[PBKDF2-HMAC-SHA256]\n");
    pbkdf2_sha256((const uint8_t *)"password", 8, (const uint8_t *)"salt", 4, 1, out);
    fail |= hex_check(out, "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b", 32, "c=1 blk1");
    pbkdf2_sha256((const uint8_t *)"password", 8, (const uint8_t *)"salt", 4, 4096, out);
    fail |= hex_check(out, "c5e478d59288c841aa530db6845c4c8d962893a001ce4e11a4963873aa98134a", 32, "c=4096 blk1");
    {   /* 64 字节输出：第二块（blk=2）也要与独立实现一致 */
        uint8_t h[64]; pbkdf2_sha256((const uint8_t *)"password", 8, (const uint8_t *)"salt", 4, 4096, h);
        fail |= hex_check(h + 32, "f7ad98c1b458ce3fd74ca35beba3cda7b8d1038d6a87071b918f837405f3fe77", 32, "c=4096 blk2");
    }

    printf("[AES-256 FIPS-197 C.3]\n");
    {   uint8_t key[32], pt[16], ct[16];
        Aes256 ks;
        int i;
        for (i = 0; i < 32; i++) key[i] = (uint8_t)i;
        hex2bin("00112233445566778899aabbccddeeff", pt, 16);
        aes_init();
        aes256_expand(key, &ks);
        aes256_encrypt_block(&ks, pt, ct);
        fail |= hex_check(ct, "8ea2b7ca516745bfeafc49904b496089", 16, "K=0001..1f");
    }

    printf("[AES-256-CTR roundtrip + in-place]\n");
    {   uint8_t key[32], data[100], orig[100];
        ZfCrypto c;
        int i;
        memset(&c, 0, sizeof(c));
        for (i = 0; i < 32; i++) key[i] = (uint8_t)(i * 7 + 3);
        memcpy(c.enc_key, key, 32);
        for (i = 0; i < 8; i++) c.nonce[i] = (uint8_t)(0xA0 + i);
        for (i = 0; i < 100; i++) data[i] = (uint8_t)(i * 13);
        memcpy(orig, data, 100);
        zfuse_crypto_ctr(&c, 5, data, 100);
        printf("  %-28s %s\n", "密文 != 明文", memcmp(data, orig, 100) ? "PASS" : "FAIL");
        if (memcmp(data, orig, 100) == 0) fail = 1;
        zfuse_crypto_ctr(&c, 5, data, 100);
        printf("  %-28s %s\n", "再次异或还原", memcmp(data, orig, 100) == 0 ? "PASS" : "FAIL");
        if (memcmp(data, orig, 100) != 0) fail = 1;
        zfuse_crypto_ctr(&c, 6, data, 100);
        printf("  %-28s %s\n", "换帧号密文不同", memcmp(data, orig, 100) ? "PASS" : "FAIL");
        if (memcmp(data, orig, 100) == 0) fail = 1;
    }

    printf("[容器头 + 标签]\n");
    {   ZfCrypto c, c2;
        uint8_t hdr[ZFUSE_CRYPTO_HDR], tag[ZFUSE_CRYPTO_TAG], tag2[ZFUSE_CRYPTO_TAG];
        uint8_t msg[64], hd8[8] = {1,2,3,4,5,6,7,8};
        int r;
        for (int i = 0; i < 64; i++) msg[i] = (uint8_t)i;
        r = zfuse_crypto_seal_header((const uint8_t *)"ZPK3", (const uint8_t *)"pw", 2, 1000, hdr, &c);
        printf("  %-28s %s\n", "seal", r == 0 ? "PASS" : "FAIL");
        if (r != 0) fail = 1;
        r = zfuse_crypto_open_header(hdr, (const uint8_t *)"ZPK3", (const uint8_t *)"pw", 2, &c2);
        printf("  %-28s %s\n", "open 正确口令", r == 0 ? "PASS" : "FAIL");
        if (r != 0) fail = 1;
        {   int same = memcmp(c.enc_key, c2.enc_key, 32) == 0 && memcmp(c.mac_key, c2.mac_key, 32) == 0 &&
                       memcmp(c.nonce, c2.nonce, 8) == 0 && c.iters == 1000;
            printf("  %-28s %s\n", "派生密钥一致", same ? "PASS" : "FAIL");
            if (!same) fail = 1;
        }
        r = zfuse_crypto_open_header(hdr, (const uint8_t *)"ZPK3", (const uint8_t *)"pX", 2, &c2);
        printf("  %-28s %s\n", "open 错口令 = -2", r == -2 ? "PASS" : "FAIL");
        if (r != -2) fail = 1;
        r = zfuse_crypto_open_header(hdr, (const uint8_t *)"PAK2", (const uint8_t *)"pw", 2, &c2);
        printf("  %-28s %s\n", "open 错魔数 = -1", r == -1 ? "PASS" : "FAIL");
        if (r != -1) fail = 1;
        hdr[5] = 2;
        r = zfuse_crypto_open_header(hdr, (const uint8_t *)"ZPK3", (const uint8_t *)"pw", 2, &c2);
        printf("  %-28s %s\n", "open 未知 KDF = -1", r == -1 ? "PASS" : "FAIL");
        if (r != -1) fail = 1;
        hdr[5] = 1;

        zfuse_crypto_tag(&c, 7, hd8, msg, 64, tag);
        r = zfuse_crypto_verify(&c, 7, hd8, msg, 64, tag);
        printf("  %-28s %s\n", "标签验证通过", r == 0 ? "PASS" : "FAIL");
        if (r != 0) fail = 1;
        msg[10] ^= 1;
        r = zfuse_crypto_verify(&c, 7, hd8, msg, 64, tag);
        printf("  %-28s %s\n", "密文被改 = -1", r == -1 ? "PASS" : "FAIL");
        if (r != -1) fail = 1;
        msg[10] ^= 1;
        r = zfuse_crypto_verify(&c, 8, hd8, msg, 64, tag);
        printf("  %-28s %s\n", "帧号被改 = -1", r == -1 ? "PASS" : "FAIL");
        if (r != -1) fail = 1;
        zfuse_crypto_tag(&c, 7, hd8, msg, 64, tag2);
        hd8[0] ^= 1;
        r = zfuse_crypto_verify(&c, 7, hd8, msg, 64, tag2);
        printf("  %-28s %s\n", "帧头被改 = -1", r == -1 ? "PASS" : "FAIL");
        if (r != -1) fail = 1;
    }

    printf("[随机源]\n");
    {   uint8_t r1[32], r2[32];
        int same;
        int r = zfuse_random(r1, 32) | zfuse_random(r2, 32);
        same = memcmp(r1, r2, 32) == 0;
        printf("  %-28s %s\n", "两次随机不同", (r == 0 && !same) ? "PASS" : "FAIL");
        if (r != 0 || same) fail = 1;
    }

    printf(fail ? "SELFTEST FAILED\n" : "SELFTEST OK\n");
    (void)buf;
    return fail ? 1 : 0;
}
#endif
