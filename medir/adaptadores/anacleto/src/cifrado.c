// cifrado.c: primitivas criptográficas y descifrado estándar de PDF en C11 puro.
//
// Implementa MD5 (RFC 1321), SHA-256 / SHA-384 / SHA-512 (FIPS 180-4), RC4,
// AES-128 / AES-256 (FIPS 197, modo CBC), el hash endurecido de /R 6
// (ISO 32000-2 Algoritmo 2.B) y la derivación de claves de documento y de objeto
// (ISO 32000-1 §7.6.3 / ISO 32000-2 §7.6.4).

#include "cifrado.h"

#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------------ utilidades

static inline uint32_t le32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static inline void pone_le32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v);
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

static inline uint32_t be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static inline void pone_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v >> 24);
    p[1] = (uint8_t)(v >> 16);
    p[2] = (uint8_t)(v >> 8);
    p[3] = (uint8_t)(v);
}

static inline uint64_t be64(const uint8_t *p) {
    return ((uint64_t)p[0] << 56) | ((uint64_t)p[1] << 48) | ((uint64_t)p[2] << 40) |
           ((uint64_t)p[3] << 32) | ((uint64_t)p[4] << 24) | ((uint64_t)p[5] << 16) |
           ((uint64_t)p[6] << 8) | (uint64_t)p[7];
}

static inline void pone_be64(uint8_t *p, uint64_t v) {
    p[0] = (uint8_t)(v >> 56);
    p[1] = (uint8_t)(v >> 48);
    p[2] = (uint8_t)(v >> 40);
    p[3] = (uint8_t)(v >> 32);
    p[4] = (uint8_t)(v >> 24);
    p[5] = (uint8_t)(v >> 16);
    p[6] = (uint8_t)(v >> 8);
    p[7] = (uint8_t)(v);
}

static inline uint32_t rotl32(uint32_t x, unsigned n) {
    return (x << n) | (x >> (32 - n));
}

static inline uint32_t rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32 - n));
}

static inline uint64_t rotr64(uint64_t x, unsigned n) {
    return (x >> n) | (x << (64 - n));
}

static void *buf_copiar(const uint8_t *p, size_t n) {
    uint8_t *q = malloc(n ? n : 1);
    if (!q) return NULL;
    if (n && p) memcpy(q, p, n);
    return q;
}

// ------------------------------------------------------------------ MD5 (RFC 1321)

typedef struct {
    uint32_t h[4];
    uint64_t total;
    uint8_t buf[64];
    size_t usado;
} Md5Ctx;

static const uint32_t MD5_K[64] = {
    0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu, 0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
    0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu, 0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
    0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau, 0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
    0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu, 0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
    0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu, 0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
    0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u, 0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
    0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u, 0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
    0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u, 0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
};

static const uint8_t MD5_S[64] = {
    7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22, 7, 12, 17, 22,
    5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20, 5,  9, 14, 20,
    4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23, 4, 11, 16, 23,
    6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21, 6, 10, 15, 21,
};

static void md5_bloque(Md5Ctx *c, const uint8_t b[64]) {
    uint32_t m[16];
    for (int i = 0; i < 16; i++) m[i] = le32(b + i * 4);
    uint32_t a = c->h[0], bb = c->h[1], cc = c->h[2], d = c->h[3];
    for (unsigned i = 0; i < 64; i++) {
        uint32_t f, g;
        if (i < 16) {
            f = (bb & cc) | ((~bb) & d);
            g = i;
        } else if (i < 32) {
            f = (d & bb) | ((~d) & cc);
            g = (5u * i + 1u) & 15u;
        } else if (i < 48) {
            f = bb ^ cc ^ d;
            g = (3u * i + 5u) & 15u;
        } else {
            f = cc ^ (bb | (~d));
            g = (7u * i) & 15u;
        }
        uint32_t tmp = d;
        d = cc;
        cc = bb;
        bb = bb + rotl32(a + f + MD5_K[i] + m[g], MD5_S[i]);
        a = tmp;
    }
    c->h[0] += a;
    c->h[1] += bb;
    c->h[2] += cc;
    c->h[3] += d;
}

static void md5_init(Md5Ctx *c) {
    c->h[0] = 0x67452301u;
    c->h[1] = 0xefcdab89u;
    c->h[2] = 0x98badcfeu;
    c->h[3] = 0x10325476u;
    c->total = 0;
    c->usado = 0;
}

static void md5_update(Md5Ctx *c, const uint8_t *datos, size_t n) {
    if (!n) return;
    c->total += n;
    while (n > 0) {
        size_t copia = 64 - c->usado;
        if (copia > n) copia = n;
        memcpy(c->buf + c->usado, datos, copia);
        c->usado += copia;
        datos += copia;
        n -= copia;
        if (c->usado == 64) {
            md5_bloque(c, c->buf);
            c->usado = 0;
        }
    }
}

static void md5_final(Md5Ctx *c, uint8_t out[16]) {
    uint64_t bits = c->total * 8u;
    uint8_t pad = 0x80;
    md5_update(c, &pad, 1);
    pad = 0;
    while (c->usado != 56) md5_update(c, &pad, 1);
    uint8_t len[8];
    pone_le32(len, (uint32_t)bits);
    pone_le32(len + 4, (uint32_t)(bits >> 32));
    md5_update(c, len, 8);
    for (int i = 0; i < 4; i++) pone_le32(out + i * 4, c->h[i]);
}

void cif_md5(const uint8_t *datos, size_t n, uint8_t out[16]) {
    Md5Ctx c;
    md5_init(&c);
    md5_update(&c, datos, n);
    md5_final(&c, out);
}

// ------------------------------------------------------------------ SHA-256 (FIPS 180-4)

typedef struct {
    uint32_t h[8];
    uint64_t total;
    uint8_t buf[64];
    size_t usado;
} Sha256Ctx;

static const uint32_t SHA256_K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u, 0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u, 0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u, 0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static void sha256_bloque(Sha256Ctx *c, const uint8_t b[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) w[i] = be32(b + i * 4);
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint32_t a = c->h[0], bb = c->h[1], cc = c->h[2], d = c->h[3];
    uint32_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & bb) ^ (a & cc) ^ (bb & cc);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = bb; bb = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += bb; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f;  c->h[6] += g;  c->h[7] += h;
}

static void sha256_init(Sha256Ctx *c) {
    c->h[0] = 0x6a09e667u; c->h[1] = 0xbb67ae85u; c->h[2] = 0x3c6ef372u; c->h[3] = 0xa54ff53au;
    c->h[4] = 0x510e527fu; c->h[5] = 0x9b05688cu; c->h[6] = 0x1f83d9abu; c->h[7] = 0x5be0cd19u;
    c->total = 0;
    c->usado = 0;
}

static void sha256_update(Sha256Ctx *c, const uint8_t *datos, size_t n) {
    if (!n) return;
    c->total += n;
    while (n > 0) {
        size_t copia = 64 - c->usado;
        if (copia > n) copia = n;
        memcpy(c->buf + c->usado, datos, copia);
        c->usado += copia;
        datos += copia;
        n -= copia;
        if (c->usado == 64) {
            sha256_bloque(c, c->buf);
            c->usado = 0;
        }
    }
}

static void sha256_final(Sha256Ctx *c, uint8_t out[32]) {
    uint64_t bits = c->total * 8u;
    uint8_t pad = 0x80;
    sha256_update(c, &pad, 1);
    pad = 0;
    while (c->usado != 56) sha256_update(c, &pad, 1);
    uint8_t len[8];
    pone_be64(len, bits);
    sha256_update(c, len, 8);
    for (int i = 0; i < 8; i++) pone_be32(out + i * 4, c->h[i]);
}

void cif_sha256(const uint8_t *datos, size_t n, uint8_t out[32]) {
    Sha256Ctx c;
    sha256_init(&c);
    sha256_update(&c, datos, n);
    sha256_final(&c, out);
}

// ------------------------------------------------------------------ SHA-384 / SHA-512 (FIPS 180-4)

typedef struct {
    uint64_t h[8];
    uint64_t total_lo, total_hi;
    uint8_t buf[128];
    size_t usado;
} Sha512Ctx;

static const uint64_t SHA512_K[80] = {
    0x428a2f98d728ae22ull, 0x7137449123ef65cdull, 0xb5c0fbcfec4d3b2full, 0xe9b5dba58189dbbcull,
    0x3956c25bf348b538ull, 0x59f111f1b605d019ull, 0x923f82a4af194f9bull, 0xab1c5ed5da6d8118ull,
    0xd807aa98a3030242ull, 0x12835b0145706fbeull, 0x243185be4ee4b28cull, 0x550c7dc3d5ffb4e2ull,
    0x72be5d74f27b896full, 0x80deb1fe3b1696b1ull, 0x9bdc06a725c71235ull, 0xc19bf174cf692694ull,
    0xe49b69c19ef14ad2ull, 0xefbe4786384f25e3ull, 0x0fc19dc68b8cd5b5ull, 0x240ca1cc77ac9c65ull,
    0x2de92c6f592b0275ull, 0x4a7484aa6ea6e483ull, 0x5cb0a9dcbd41fbd4ull, 0x76f988da831153b5ull,
    0x983e5152ee66dfabull, 0xa831c66d2db43210ull, 0xb00327c898fb213full, 0xbf597fc7beef0ee4ull,
    0xc6e00bf33da88fc2ull, 0xd5a79147930aa725ull, 0x06ca6351e003826full, 0x142929670a0e6e70ull,
    0x27b70a8546d22ffcull, 0x2e1b21385c26c926ull, 0x4d2c6dfc5ac42aedull, 0x53380d139d95b3dfull,
    0x650a73548baf63deull, 0x766a0abb3c77b2a8ull, 0x81c2c92e47edaee6ull, 0x92722c851482353bull,
    0xa2bfe8a14cf10364ull, 0xa81a664bbc423001ull, 0xc24b8b70d0f89791ull, 0xc76c51a30654be30ull,
    0xd192e819d6ef5218ull, 0xd69906245565a910ull, 0xf40e35855771202aull, 0x106aa07032bbd1b8ull,
    0x19a4c116b8d2d0c8ull, 0x1e376c085141ab53ull, 0x2748774cdf8eeb99ull, 0x34b0bcb5e19b48a8ull,
    0x391c0cb3c5c95a63ull, 0x4ed8aa4ae3418acbull, 0x5b9cca4f7763e373ull, 0x682e6ff3d6b2b8a3ull,
    0x748f82ee5defb2fcull, 0x78a5636f43172f60ull, 0x84c87814a1f0ab72ull, 0x8cc702081a6439ecull,
    0x90befffa23631e28ull, 0xa4506cebde82bde9ull, 0xbef9a3f7b2c67915ull, 0xc67178f2e372532bull,
    0xca273eceea26619cull, 0xd186b8c721c0c207ull, 0xeada7dd6cde0eb1eull, 0xf57d4f7fee6ed178ull,
    0x06f067aa72176fbaull, 0x0a637dc5a2c898a6ull, 0x113f9804bef90daeull, 0x1b710b35131c471bull,
    0x28db77f523047d84ull, 0x32caab7b40c72493ull, 0x3c9ebe0a15c9bebcull, 0x431d67c49c100d4cull,
    0x4cc5d4becb3e42b6ull, 0x597f299cfc657e2aull, 0x5fcb6fab3ad6faecull, 0x6c44198c4a475817ull,
};

static void sha512_bloque(Sha512Ctx *c, const uint8_t b[128]) {
    uint64_t w[80];
    for (int i = 0; i < 16; i++) w[i] = be64(b + i * 8);
    for (int i = 16; i < 80; i++) {
        uint64_t s0 = rotr64(w[i - 15], 1) ^ rotr64(w[i - 15], 8) ^ (w[i - 15] >> 7);
        uint64_t s1 = rotr64(w[i - 2], 19) ^ rotr64(w[i - 2], 61) ^ (w[i - 2] >> 6);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }
    uint64_t a = c->h[0], bb = c->h[1], cc = c->h[2], d = c->h[3];
    uint64_t e = c->h[4], f = c->h[5], g = c->h[6], h = c->h[7];
    for (int i = 0; i < 80; i++) {
        uint64_t S1 = rotr64(e, 14) ^ rotr64(e, 18) ^ rotr64(e, 41);
        uint64_t ch = (e & f) ^ ((~e) & g);
        uint64_t t1 = h + S1 + ch + SHA512_K[i] + w[i];
        uint64_t S0 = rotr64(a, 28) ^ rotr64(a, 34) ^ rotr64(a, 39);
        uint64_t maj = (a & bb) ^ (a & cc) ^ (bb & cc);
        uint64_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = cc; cc = bb; bb = a; a = t1 + t2;
    }
    c->h[0] += a; c->h[1] += bb; c->h[2] += cc; c->h[3] += d;
    c->h[4] += e; c->h[5] += f;  c->h[6] += g;  c->h[7] += h;
}

static void sha512_update(Sha512Ctx *c, const uint8_t *datos, size_t n) {
    if (!n) return;
    uint64_t viejo = c->total_lo;
    c->total_lo += (uint64_t)n;
    if (c->total_lo < viejo) c->total_hi++;
    while (n > 0) {
        size_t copia = 128 - c->usado;
        if (copia > n) copia = n;
        memcpy(c->buf + c->usado, datos, copia);
        c->usado += copia;
        datos += copia;
        n -= copia;
        if (c->usado == 128) {
            sha512_bloque(c, c->buf);
            c->usado = 0;
        }
    }
}

static void sha512_final(Sha512Ctx *c, uint8_t *out, int palabras) {
    uint64_t bits_lo = c->total_lo << 3;
    uint64_t bits_hi = (c->total_hi << 3) | (c->total_lo >> 61);
    uint8_t pad = 0x80;
    sha512_update(c, &pad, 1);
    pad = 0;
    while (c->usado != 112) sha512_update(c, &pad, 1);
    uint8_t len[16];
    pone_be64(len, bits_hi);
    pone_be64(len + 8, bits_lo);
    sha512_update(c, len, 16);
    for (int i = 0; i < palabras; i++) pone_be64(out + i * 8, c->h[i]);
}

void cif_sha384(const uint8_t *datos, size_t n, uint8_t out[48]) {
    Sha512Ctx c = {
        .h = {
            0xcbbb9d5dc1059ed8ull, 0x629a292a367cd507ull, 0x9159015a3070dd17ull, 0x152fecd8f70e5939ull,
            0x67332667ffc00b31ull, 0x8eb44a8768581511ull, 0xdb0c2e0d64f98fa7ull, 0x47b5481dbefa4fa4ull,
        },
    };
    sha512_update(&c, datos, n);
    sha512_final(&c, out, 6);
}

void cif_sha512(const uint8_t *datos, size_t n, uint8_t out[64]) {
    Sha512Ctx c = {
        .h = {
            0x6a09e667f3bcc908ull, 0xbb67ae8584caa73bull, 0x3c6ef372fe94f82bull, 0xa54ff53a5f1d36f1ull,
            0x510e527fade682d1ull, 0x9b05688c2b3e6c1full, 0x1f83d9abfb41bd6bull, 0x5be0cd19137e2179ull,
        },
    };
    sha512_update(&c, datos, n);
    sha512_final(&c, out, 8);
}

// ------------------------------------------------------------------ RC4

void cif_rc4(const uint8_t *clave, size_t clave_len, const uint8_t *in, uint8_t *out, size_t n) {
    if (!clave_len || !n) return;
    uint8_t s[256];
    for (int i = 0; i < 256; i++) s[i] = (uint8_t)i;
    uint8_t j = 0;
    for (int i = 0; i < 256; i++) {
        j = (uint8_t)(j + s[i] + clave[(size_t)i % clave_len]);
        uint8_t t = s[i];
        s[i] = s[j];
        s[j] = t;
    }
    uint8_t i = 0;
    j = 0;
    for (size_t k = 0; k < n; k++) {
        i = (uint8_t)(i + 1);
        j = (uint8_t)(j + s[i]);
        uint8_t t = s[i];
        s[i] = s[j];
        s[j] = t;
        out[k] = (uint8_t)(in[k] ^ s[(uint8_t)(s[i] + s[j])]);
    }
}

// ------------------------------------------------------------------ AES-128 / AES-256 (FIPS 197)

static const uint8_t AES_SBOX[256] = {
    0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
    0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
    0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
    0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
    0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
    0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
    0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
    0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
    0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
    0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
    0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
    0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
    0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
    0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
    0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
    0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static const uint8_t AES_INV_SBOX[256] = {
    0x52, 0x09, 0x6a, 0xd5, 0x30, 0x36, 0xa5, 0x38, 0xbf, 0x40, 0xa3, 0x9e, 0x81, 0xf3, 0xd7, 0xfb,
    0x7c, 0xe3, 0x39, 0x82, 0x9b, 0x2f, 0xff, 0x87, 0x34, 0x8e, 0x43, 0x44, 0xc4, 0xde, 0xe9, 0xcb,
    0x54, 0x7b, 0x94, 0x32, 0xa6, 0xc2, 0x23, 0x3d, 0xee, 0x4c, 0x95, 0x0b, 0x42, 0xfa, 0xc3, 0x4e,
    0x08, 0x2e, 0xa1, 0x66, 0x28, 0xd9, 0x24, 0xb2, 0x76, 0x5b, 0xa2, 0x49, 0x6d, 0x8b, 0xd1, 0x25,
    0x72, 0xf8, 0xf6, 0x64, 0x86, 0x68, 0x98, 0x16, 0xd4, 0xa4, 0x5c, 0xcc, 0x5d, 0x65, 0xb6, 0x92,
    0x6c, 0x70, 0x48, 0x50, 0xfd, 0xed, 0xb9, 0xda, 0x5e, 0x15, 0x46, 0x57, 0xa7, 0x8d, 0x9d, 0x84,
    0x90, 0xd8, 0xab, 0x00, 0x8c, 0xbc, 0xd3, 0x0a, 0xf7, 0xe4, 0x58, 0x05, 0xb8, 0xb3, 0x45, 0x06,
    0xd0, 0x2c, 0x1e, 0x8f, 0xca, 0x3f, 0x0f, 0x02, 0xc1, 0xaf, 0xbd, 0x03, 0x01, 0x13, 0x8a, 0x6b,
    0x3a, 0x91, 0x11, 0x41, 0x4f, 0x67, 0xdc, 0xea, 0x97, 0xf2, 0xcf, 0xce, 0xf0, 0xb4, 0xe6, 0x73,
    0x96, 0xac, 0x74, 0x22, 0xe7, 0xad, 0x35, 0x85, 0xe2, 0xf9, 0x37, 0xe8, 0x1c, 0x75, 0xdf, 0x6e,
    0x47, 0xf1, 0x1a, 0x71, 0x1d, 0x29, 0xc5, 0x89, 0x6f, 0xb7, 0x62, 0x0e, 0xaa, 0x18, 0xbe, 0x1b,
    0xfc, 0x56, 0x3e, 0x4b, 0xc6, 0xd2, 0x79, 0x20, 0x9a, 0xdb, 0xc0, 0xfe, 0x78, 0xcd, 0x5a, 0xf4,
    0x1f, 0xdd, 0xa8, 0x33, 0x88, 0x07, 0xc7, 0x31, 0xb1, 0x12, 0x10, 0x59, 0x27, 0x80, 0xec, 0x5f,
    0x60, 0x51, 0x7f, 0xa9, 0x19, 0xb5, 0x4a, 0x0d, 0x2d, 0xe5, 0x7a, 0x9f, 0x93, 0xc9, 0x9c, 0xef,
    0xa0, 0xe0, 0x3b, 0x4d, 0xae, 0x2a, 0xf5, 0xb0, 0xc8, 0xeb, 0xbb, 0x3c, 0x83, 0x53, 0x99, 0x61,
    0x17, 0x2b, 0x04, 0x7e, 0xba, 0x77, 0xd6, 0x26, 0xe1, 0x69, 0x14, 0x63, 0x55, 0x21, 0x0c, 0x7d,
};

static inline uint8_t gf_mul(uint8_t a, uint8_t b) {
    uint8_t p = 0;
    for (int i = 0; i < 8; i++) {
        if (b & 1) p ^= a;
        a = (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1bu : 0u));
        b >>= 1;
    }
    return p;
}

static void aes_expandir(const uint8_t *clave, size_t clave_len, uint8_t rk[240], int *nr) {
    int nk = (int)(clave_len / 4);
    *nr = nk + 6;
    int total = 4 * (*nr + 1);
    memcpy(rk, clave, clave_len);
    uint8_t rcon = 1;
    for (int i = nk; i < total; i++) {
        uint8_t t[4];
        memcpy(t, rk + (i - 1) * 4, 4);
        if (i % nk == 0) {
            uint8_t tmp = t[0];
            t[0] = (uint8_t)(AES_SBOX[t[1]] ^ rcon);
            t[1] = AES_SBOX[t[2]];
            t[2] = AES_SBOX[t[3]];
            t[3] = AES_SBOX[tmp];
            rcon = gf_mul(rcon, 2);
        } else if (nk > 6 && i % nk == 4) {
            for (int k = 0; k < 4; k++) t[k] = AES_SBOX[t[k]];
        }
        for (int k = 0; k < 4; k++)
            rk[i * 4 + k] = (uint8_t)(rk[(i - nk) * 4 + k] ^ t[k]);
    }
}

static void aes_cifrar_bloque(const uint8_t *rk, int nr, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    for (int i = 0; i < 16; i++) s[i] = (uint8_t)(in[i] ^ rk[i]);
    for (int r = 1; r <= nr; r++) {
        uint8_t t[16];
        for (int i = 0; i < 16; i++) s[i] = AES_SBOX[s[i]];
        // ShiftRows
        for (int c = 0; c < 4; c++)
            for (int row = 0; row < 4; row++)
                t[c * 4 + row] = s[((c + row) & 3) * 4 + row];
        if (r < nr) {
            for (int c = 0; c < 4; c++) {
                uint8_t *a = t + c * 4;
                uint8_t b0 = (uint8_t)(gf_mul(a[0], 2) ^ gf_mul(a[1], 3) ^ a[2] ^ a[3]);
                uint8_t b1 = (uint8_t)(a[0] ^ gf_mul(a[1], 2) ^ gf_mul(a[2], 3) ^ a[3]);
                uint8_t b2 = (uint8_t)(a[0] ^ a[1] ^ gf_mul(a[2], 2) ^ gf_mul(a[3], 3));
                uint8_t b3 = (uint8_t)(gf_mul(a[0], 3) ^ a[1] ^ a[2] ^ gf_mul(a[3], 2));
                a[0] = b0; a[1] = b1; a[2] = b2; a[3] = b3;
            }
        }
        const uint8_t *k = rk + r * 16;
        for (int i = 0; i < 16; i++) s[i] = (uint8_t)(t[i] ^ k[i]);
    }
    memcpy(out, s, 16);
}

static void aes_descifrar_bloque(const uint8_t *rk, int nr, const uint8_t in[16], uint8_t out[16]) {
    uint8_t s[16];
    const uint8_t *k = rk + nr * 16;
    for (int i = 0; i < 16; i++) s[i] = (uint8_t)(in[i] ^ k[i]);
    for (int r = nr - 1; r >= 0; r--) {
        uint8_t t[16];
        // InvShiftRows
        for (int c = 0; c < 4; c++)
            for (int row = 0; row < 4; row++)
                t[c * 4 + row] = s[((c - row + 4) & 3) * 4 + row];
        for (int i = 0; i < 16; i++) t[i] = AES_INV_SBOX[t[i]];
        k = rk + r * 16;
        for (int i = 0; i < 16; i++) s[i] = (uint8_t)(t[i] ^ k[i]);
        if (r > 0) {
            for (int c = 0; c < 4; c++) {
                uint8_t *a = s + c * 4;
                uint8_t b0 = (uint8_t)(gf_mul(a[0], 14) ^ gf_mul(a[1], 11) ^ gf_mul(a[2], 13) ^ gf_mul(a[3], 9));
                uint8_t b1 = (uint8_t)(gf_mul(a[0], 9) ^ gf_mul(a[1], 14) ^ gf_mul(a[2], 11) ^ gf_mul(a[3], 13));
                uint8_t b2 = (uint8_t)(gf_mul(a[0], 13) ^ gf_mul(a[1], 9) ^ gf_mul(a[2], 14) ^ gf_mul(a[3], 11));
                uint8_t b3 = (uint8_t)(gf_mul(a[0], 11) ^ gf_mul(a[1], 13) ^ gf_mul(a[2], 9) ^ gf_mul(a[3], 14));
                a[0] = b0; a[1] = b1; a[2] = b2; a[3] = b3;
            }
        }
    }
    memcpy(out, s, 16);
}

void cif_aes128_cbc_cifrar(const uint8_t clave[16], const uint8_t iv[16],
                           const uint8_t *in, uint8_t *out, size_t n) {
    uint8_t rk[240];
    int nr = 0;
    aes_expandir(clave, 16, rk, &nr);
    uint8_t prev[16];
    memcpy(prev, iv, 16);
    for (size_t i = 0; i + 16 <= n; i += 16) {
        uint8_t blk[16];
        for (int j = 0; j < 16; j++) blk[j] = (uint8_t)(in[i + j] ^ prev[j]);
        aes_cifrar_bloque(rk, nr, blk, out + i);
        memcpy(prev, out + i, 16);
    }
}

int cif_aes_cbc_descifrar(const uint8_t *clave, size_t clave_len, const uint8_t iv[16],
                          const uint8_t *in, size_t n, int quitar_pad,
                          uint8_t *out, size_t *out_n) {
    if (clave_len != 16 && clave_len != 32) return 0;
    if (n % 16 != 0) return 0;
    if (n == 0) {
        if (out_n) *out_n = 0;
        return 1;
    }
    uint8_t rk[240];
    int nr = 0;
    aes_expandir(clave, clave_len, rk, &nr);
    uint8_t prev[16];
    memcpy(prev, iv, 16);
    for (size_t i = 0; i < n; i += 16) {
        uint8_t ct[16];
        memcpy(ct, in + i, 16);
        uint8_t blk[16];
        aes_descifrar_bloque(rk, nr, ct, blk);
        for (int j = 0; j < 16; j++) out[i + j] = (uint8_t)(blk[j] ^ prev[j]);
        memcpy(prev, ct, 16);
    }
    size_t len = n;
    if (quitar_pad) {
        uint8_t pad = out[n - 1];
        if (pad == 0 || pad > 16 || pad > n) return 0;
        for (size_t i = n - pad; i < n; i++) {
            if (out[i] != pad) return 0;
        }
        len = n - pad;
    }
    if (out_n) *out_n = len;
    return 1;
}

// ------------------------------------------------------------------ Algorithm 2.B (ISO 32000-2 /R 6)

void cif_hash_r6(const uint8_t *pw, size_t pw_len, const uint8_t salt[8],
                 const uint8_t *ukey, size_t ukey_len, uint8_t out[32]) {
    if (pw_len > 127) pw_len = 127;
    if (ukey_len > 48) ukey_len = 48;

    uint8_t init[127 + 8 + 48];
    size_t init_n = 0;
    if (pw_len && pw) { memcpy(init + init_n, pw, pw_len); init_n += pw_len; }
    memcpy(init + init_n, salt, 8); init_n += 8;
    if (ukey_len && ukey) { memcpy(init + init_n, ukey, ukey_len); init_n += ukey_len; }

    uint8_t k[64];
    cif_sha256(init, init_n, k);
    size_t k_len = 32;

    uint8_t k1[64 * (127 + 64 + 48)];
    uint8_t e_last = 0;
    for (int round = 0; round < 64 || (int)e_last > round - 32; round++) {
        size_t chunk_len = pw_len + k_len + ukey_len;
        size_t pos = 0;
        if (pw_len && pw) { memcpy(k1 + pos, pw, pw_len); pos += pw_len; }
        memcpy(k1 + pos, k, k_len); pos += k_len;
        if (ukey_len && ukey) { memcpy(k1 + pos, ukey, ukey_len); }
        for (size_t rep = 1; rep < 64; rep++) memcpy(k1 + rep * chunk_len, k1, chunk_len);
        size_t total_len = chunk_len * 64;

        cif_aes128_cbc_cifrar(k, k + 16, k1, k1, total_len);
        e_last = k1[total_len - 1];

        unsigned sum = 0;
        for (int i = 0; i < 16; i++) sum += k1[i];
        unsigned mod = sum % 3u;
        if (mod == 0) {
            cif_sha256(k1, total_len, k);
            k_len = 32;
        } else if (mod == 1) {
            cif_sha384(k1, total_len, k);
            k_len = 48;
        } else {
            cif_sha512(k1, total_len, k);
            k_len = 64;
        }
    }
    memcpy(out, k, 32);
}

// ------------------------------------------------------------------ estándar PDF

static const uint8_t PDF_PAD[32] = {
    0x28, 0xBF, 0x4E, 0x5E, 0x4E, 0x75, 0x8A, 0x41,
    0x64, 0x00, 0x4E, 0x56, 0xFF, 0xFA, 0x01, 0x08,
    0x2E, 0x2E, 0x00, 0xB6, 0xD0, 0x68, 0x3E, 0x80,
    0x2F, 0x0C, 0xA9, 0xFE, 0x64, 0x53, 0x69, 0x7A,
};

static void pad_clave(const uint8_t *pw, size_t pw_len, uint8_t out[32]) {
    size_t copia = pw_len < 32 ? pw_len : 32;
    if (copia && pw) memcpy(out, pw, copia);
    if (copia < 32) memcpy(out + copia, PDF_PAD, 32 - copia);
}

static int iniciar_r2_r4(CifCtx *ctx, const CifParams *p, const uint8_t *pw, size_t pw_len) {
    size_t key_len;
    if (p->r == 2) {
        key_len = 5;
    } else {
        int bits = p->length_bits > 0 ? p->length_bits : 128;
        if (bits < 40 || bits > 128 || (bits % 8) != 0) return 0;
        key_len = (size_t)(bits / 8);
    }
    if (!p->o || p->o_len < 32 || !p->u || p->u_len < 32) return 0;

    // Algoritmo 2: derivar clave del documento.
    uint8_t padded[32];
    pad_clave(pw, pw_len, padded);

    Md5Ctx md;
    md5_init(&md);
    md5_update(&md, padded, 32);
    md5_update(&md, p->o, 32);
    uint8_t p_bytes[4];
    pone_le32(p_bytes, (uint32_t)p->p);
    md5_update(&md, p_bytes, 4);
    if (p->id0 && p->id0_len > 0) md5_update(&md, p->id0, p->id0_len);
    if (p->r >= 4 && !p->cifrar_metadata) {
        static const uint8_t ff[4] = {0xff, 0xff, 0xff, 0xff};
        md5_update(&md, ff, 4);
    }
    uint8_t dig[16];
    md5_final(&md, dig);
    if (p->r >= 3) {
        for (int i = 0; i < 50; i++) cif_md5(dig, key_len, dig);
    }
    memcpy(ctx->clave, dig, key_len);
    ctx->clave_len = key_len;

    // Verificar contraseña de usuario (Algoritmos 4 y 5).
    if (p->r == 2) {
        uint8_t u_calc[32];
        cif_rc4(ctx->clave, ctx->clave_len, PDF_PAD, u_calc, 32);
        if (memcmp(u_calc, p->u, 32) != 0) return 0;
    } else {
        md5_init(&md);
        md5_update(&md, PDF_PAD, 32);
        if (p->id0 && p->id0_len > 0) md5_update(&md, p->id0, p->id0_len);
        uint8_t h[16];
        md5_final(&md, h);
        uint8_t u_calc[16];
        cif_rc4(ctx->clave, ctx->clave_len, h, u_calc, 16);
        for (int i = 1; i <= 19; i++) {
            uint8_t tmp[16];
            for (size_t k = 0; k < ctx->clave_len; k++) tmp[k] = (uint8_t)(ctx->clave[k] ^ (uint8_t)i);
            cif_rc4(tmp, ctx->clave_len, u_calc, u_calc, 16);
        }
        if (memcmp(u_calc, p->u, 16) != 0) return 0;
    }

    if (p->r < 4) {
        ctx->stm_alg = CIF_RC4;
        ctx->stm_clave_len = key_len;
        ctx->str_alg = CIF_RC4;
        ctx->str_clave_len = key_len;
    } else {
        const char *stmf = p->stmf ? p->stmf : "Identity";
        const char *strf = p->strf ? p->strf : "Identity";
        if (!cif_buscar_filtro(ctx, stmf, &ctx->stm_alg, &ctx->stm_clave_len)) return 0;
        if (!cif_buscar_filtro(ctx, strf, &ctx->str_alg, &ctx->str_clave_len)) return 0;
    }
    return 1;
}

static int iniciar_r5_r6(CifCtx *ctx, const CifParams *p, const uint8_t *pw, size_t pw_len) {
    if (!p->u || p->u_len < 48 || !p->ue || p->ue_len < 32) return 0;
    if (pw_len > 127) pw_len = 127;

    const uint8_t *u_hash = p->u;
    const uint8_t *u_val_salt = p->u + 32;
    const uint8_t *u_key_salt = p->u + 40;
    uint8_t hash[32];
    uint8_t k_ue[32];
    const uint8_t *enc_key = NULL;

    if (p->r == 5) {
        uint8_t tmp[127 + 8 + 48];
        if (pw_len && pw) memcpy(tmp, pw, pw_len);
        memcpy(tmp + pw_len, u_val_salt, 8);
        cif_sha256(tmp, pw_len + 8, hash);
        if (memcmp(hash, u_hash, 32) == 0) {
            memcpy(tmp + pw_len, u_key_salt, 8);
            cif_sha256(tmp, pw_len + 8, k_ue);
            enc_key = p->ue;
        } else if (p->o && p->o_len >= 48 && p->oe && p->oe_len >= 32) {
            // ISO 32000-2 Alg. 2.A: también probar contraseña de propietario.
            memcpy(tmp + pw_len, p->o + 32, 8);
            memcpy(tmp + pw_len + 8, p->u, 48);
            cif_sha256(tmp, pw_len + 8 + 48, hash);
            if (memcmp(hash, p->o, 32) == 0) {
                memcpy(tmp + pw_len, p->o + 40, 8);
                memcpy(tmp + pw_len + 8, p->u, 48);
                cif_sha256(tmp, pw_len + 8 + 48, k_ue);
                enc_key = p->oe;
            }
        }
    } else {
        cif_hash_r6(pw, pw_len, u_val_salt, NULL, 0, hash);
        if (memcmp(hash, u_hash, 32) == 0) {
            cif_hash_r6(pw, pw_len, u_key_salt, NULL, 0, k_ue);
            enc_key = p->ue;
        } else if (p->o && p->o_len >= 48 && p->oe && p->oe_len >= 32) {
            cif_hash_r6(pw, pw_len, p->o + 32, p->u, 48, hash);
            if (memcmp(hash, p->o, 32) == 0) {
                cif_hash_r6(pw, pw_len, p->o + 40, p->u, 48, k_ue);
                enc_key = p->oe;
            }
        }
    }
    if (!enc_key) {
        // ISO 32000-2 §7.6.1: con /StmF y /StrF en /Identity el cuerpo no está
        // cifrado (p. ej. solo /EFF cifra adjuntos); dejar clave_len = 0 para
        // rechazar cualquier /Crypt /Name /StdCF sobre un adjunto.
        if (p->stmf && strcmp(p->stmf, "Identity") == 0 &&
            p->strf && strcmp(p->strf, "Identity") == 0) {
            ctx->clave_len = 0;
            ctx->stm_alg = CIF_NINGUNO;
            ctx->stm_clave_len = 0;
            ctx->str_alg = CIF_NINGUNO;
            ctx->str_clave_len = 0;
            return 1;
        }
        return 0;
    }

    static const uint8_t iv_cero[16] = {0};
    size_t out_n = 0;
    if (!cif_aes_cbc_descifrar(k_ue, 32, iv_cero, enc_key, 32, 0, ctx->clave, &out_n) || out_n != 32)
        return 0;
    ctx->clave_len = 32;

    const char *stmf = p->stmf ? p->stmf : "Identity";
    const char *strf = p->strf ? p->strf : "Identity";
    if (!cif_buscar_filtro(ctx, stmf, &ctx->stm_alg, &ctx->stm_clave_len)) return 0;
    if (!cif_buscar_filtro(ctx, strf, &ctx->str_alg, &ctx->str_clave_len)) return 0;
    return 1;
}

int cif_buscar_filtro(const CifCtx *ctx, const char *nombre, CifAlg *alg, size_t *clave_len) {
    if (!nombre || strcmp(nombre, "Identity") == 0) {
        if (alg) *alg = CIF_NINGUNO;
        if (clave_len) *clave_len = 0;
        return 1;
    }
    for (int i = 0; i < ctx->n_filtros; i++) {
        if (strcmp(ctx->filtros[i].nombre, nombre) == 0) {
            if (alg) *alg = ctx->filtros[i].alg;
            if (clave_len) *clave_len = ctx->filtros[i].clave_len;
            return 1;
        }
    }
    return 0;
}

int cif_iniciar(CifCtx *ctx, const CifParams *p, const uint8_t *clave_usr, size_t clave_usr_len) {
    if (!ctx || !p) return 0;
    memset(ctx, 0, sizeof *ctx);
    ctx->v = p->v;
    ctx->r = p->r;
    ctx->cifrar_metadata = p->cifrar_metadata ? 1 : 0;

    int nf = p->n_filtros < CIF_FILTROS_MAX ? p->n_filtros : CIF_FILTROS_MAX;
    for (int i = 0; i < nf; i++) {
        ctx->filtros[i] = p->filtros[i];
        ctx->filtros[i].nombre[CIF_NOMBRE_MAX - 1] = '\0';
        if (ctx->filtros[i].alg == CIF_AES128) ctx->filtros[i].clave_len = 16;
        else if (ctx->filtros[i].alg == CIF_AES256) ctx->filtros[i].clave_len = 32;
        else if (ctx->filtros[i].alg == CIF_RC4) {
            if (ctx->filtros[i].clave_len == 0) {
                int bits = p->length_bits > 0 ? p->length_bits : 128;
                ctx->filtros[i].clave_len = (size_t)(bits / 8);
            }
            if (ctx->filtros[i].clave_len < 5) ctx->filtros[i].clave_len = 5;
            if (ctx->filtros[i].clave_len > 16) ctx->filtros[i].clave_len = 16;
        }
    }
    ctx->n_filtros = nf;

    if ((p->v == 1 && p->r == 2) || (p->v == 2 && p->r == 3) || (p->v == 4 && p->r == 4))
        return iniciar_r2_r4(ctx, p, clave_usr, clave_usr_len);
    if (p->v == 5 && (p->r == 5 || p->r == 6))
        return iniciar_r5_r6(ctx, p, clave_usr, clave_usr_len);
    return 0;
}

int cif_descifrar(const CifCtx *ctx, CifAlg alg, size_t clave_len,
                  uint32_t obj_num, uint16_t obj_gen,
                  const uint8_t *datos, size_t n,
                  uint8_t **out, size_t *out_n) {
    if (out) *out = NULL;
    if (out_n) *out_n = 0;
    if (!ctx || !out) return 0;

    if (alg == CIF_NINGUNO) {
        uint8_t *copia = buf_copiar(datos, n);
        if (!copia) return 0;
        *out = copia;
        if (out_n) *out_n = n;
        return 1;
    }

    if (n == 0) {
        uint8_t *vacio = malloc(1);
        if (!vacio) return 0;
        *out = vacio;
        if (out_n) *out_n = 0;
        return 1;
    }

    if (alg == CIF_AES256 || ctx->v == 5) {
        if (alg != CIF_AES256 || ctx->clave_len != 32) return 0;
        if (n < 16 || (n - 16) % 16 != 0) return 0;
        if (n == 16) {
            uint8_t *vacio = malloc(1);
            if (!vacio) return 0;
            *out = vacio;
            if (out_n) *out_n = 0;
            return 1;
        }
        size_t ct_n = n - 16;
        uint8_t *res = malloc(ct_n);
        if (!res) return 0;
        size_t rn = 0;
        if (!cif_aes_cbc_descifrar(ctx->clave, 32, datos, datos + 16, ct_n, 1, res, &rn)) {
            free(res);
            return 0;
        }
        *out = res;
        if (out_n) *out_n = rn;
        return 1;
    }

    // Algoritmo 1: clave por objeto para /R 2..4.
    size_t klen = clave_len ? clave_len : ctx->clave_len;
    if (klen > ctx->clave_len) klen = ctx->clave_len;
    if (klen > 16) klen = 16;

    uint8_t ent[16 + 5 + 4];
    size_t ent_n = klen;
    memcpy(ent, ctx->clave, klen);
    ent[ent_n++] = (uint8_t)(obj_num & 0xffu);
    ent[ent_n++] = (uint8_t)((obj_num >> 8) & 0xffu);
    ent[ent_n++] = (uint8_t)((obj_num >> 16) & 0xffu);
    ent[ent_n++] = (uint8_t)(obj_gen & 0xffu);
    ent[ent_n++] = (uint8_t)((obj_gen >> 8) & 0xffu);
    if (alg == CIF_AES128) {
        ent[ent_n++] = 's';
        ent[ent_n++] = 'A';
        ent[ent_n++] = 'l';
        ent[ent_n++] = 'T';
    }
    uint8_t obj_key[16];
    cif_md5(ent, ent_n, obj_key);
    size_t obj_key_len = klen + 5;
    if (obj_key_len > 16) obj_key_len = 16;

    if (alg == CIF_RC4) {
        uint8_t *res = malloc(n);
        if (!res) return 0;
        cif_rc4(obj_key, obj_key_len, datos, res, n);
        *out = res;
        if (out_n) *out_n = n;
        return 1;
    }

    if (alg == CIF_AES128) {
        if (n < 16 || (n - 16) % 16 != 0) return 0;
        if (n == 16) {
            uint8_t *vacio = malloc(1);
            if (!vacio) return 0;
            *out = vacio;
            if (out_n) *out_n = 0;
            return 1;
        }
        size_t ct_n = n - 16;
        uint8_t *res = malloc(ct_n);
        if (!res) return 0;
        size_t rn = 0;
        if (!cif_aes_cbc_descifrar(obj_key, 16, datos, datos + 16, ct_n, 1, res, &rn)) {
            free(res);
            return 0;
        }
        *out = res;
        if (out_n) *out_n = rn;
        return 1;
    }
    return 0;
}
