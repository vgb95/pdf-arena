// Decodificador JBIG2 (ITU-T T.88) autónomo en C11 para Anacleto.
//
// Soporta el modo incrustado en PDF (flujo principal + /JBIG2Globals opcional):
// análisis de cabeceras de segmento (tipos 0, 4/6/7, 16, 20/22/23, 36/38/39,
// 40/42/43, 48, 49, 50, 51, 53 y 62), codificador aritmético MQ (Anexo E),
// enteros aritméticos IAxx/IAID (Anexo A), tablas Huffman estándar B.1..B.15 y
// personalizadas (Anexo B, tipo 53), MMR T.6, regiones genéricas (plantillas
// 0..3, AT, TPGDON, USESKIP), regiones de refinamiento (plantillas 0..1, AT,
// TPGRON), diccionarios de símbolos (aritmético, Huffman, refinamiento y
// agregación, reutilización de contextos), regiones de texto (franjas, 4
// esquinas, transposición, 5 operadores), diccionarios de patrones y regiones
// de semitonos (bitplanos en código Gray).
//
// Polaridad de salida: 0 = blanco, 1 = negro (convención de página T.88).

#include "jbig2.h"

#include <limits.h>

// Límites contra entradas hostiles.
// ponytail: JBIG2_MAX_SYMBOLS = 1<<20 (en vez de 65536) porque los flujos de
// conformidad symbol-manysyms y symbol-symhuff-texthuff-manysyms declaran
// 262144 símbolos; el tope total de bytes de bitmap (64 MiB) sigue acotando RAM.
#define JBIG2_MAX_DIM 32768
#define JBIG2_MAX_BYTES ((size_t)64 * 1024 * 1024)
#define JBIG2_MAX_SYMBOLS (1u << 20)
#define JBIG2_MAX_PATTERNS 65536u
#define JBIG2_MAX_SEGMENTS 65536u
#define JBIG2_MAX_REFS 4096u
#define JBIG2_MAX_HUFF_LINES 65536u
#define JBIG2_MAX_INSTANCES (1u << 22)
#define JBIG2_MAX_EOF_READS 64
#define JBIG2_MAX_MARKER_READS 262144

enum {
    JB2_OP_OR = 0,
    JB2_OP_AND = 1,
    JB2_OP_XOR = 2,
    JB2_OP_XNOR = 3,
    JB2_OP_REPLACE = 4,
};

enum {
    JB2_CORNER_BL = 0,
    JB2_CORNER_TL = 1,
    JB2_CORNER_BR = 2,
    JB2_CORNER_TR = 3,
};

// ================================================================
// Lectura big-endian segura y utilidades
// ================================================================

static inline uint16_t u16be(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t u32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static inline int32_t i32be(const uint8_t *p) {
    uint32_t u = u32be(p);
    int32_t s;
    memcpy(&s, &u, sizeof s);
    return s;
}

static inline int32_t i16_sign(uint16_t u) {
    int16_t s;
    memcpy(&s, &u, sizeof s);
    return s;
}

static inline int32_t i8_sign(uint8_t u) {
    int8_t s;
    memcpy(&s, &u, sizeof s);
    return s;
}

static inline int64_t div_piso(int64_t num, int64_t den) {
    // den > 0
    if (num >= 0) return num / den;
    return -(((-num) + den - 1) / den);
}

static int ceil_log2_u32(uint32_t n) {
    int bits = 0;
    uint32_t v = 1;
    while (v < n && bits < 32) {
        v <<= 1;
        bits++;
    }
    return bits;
}

// ================================================================
// Bitmaps de 1 bit MSB-first con conteo de referencias y tope global
// ================================================================

typedef struct {
    int rc;
    int w, h, stride;
    uint8_t *data;
} JbBitmap;

typedef struct {
    size_t bitmap_bytes;
    int hay_pagina;
    int pag_unknown_h;
    int pag_default_pix;
    int pag_comb_op;
    uint32_t pag_max_stripe;
    int pag_cur_stripe_y;
    JbBitmap *pagina;
    struct JbSegment *segs;
    size_t n_segs, cap_segs;
} JbCtx;

static int bm_check_dims(int w, int h, size_t *out_stride, size_t *out_bytes) {
    if (w < 0 || h < 0 || w > JBIG2_MAX_DIM || h > JBIG2_MAX_DIM) return 0;
    if (w == 0 || h == 0) {
        *out_stride = 0;
        *out_bytes = 0;
        return 1;
    }
    size_t stride = ((size_t)w + 7u) / 8u;
    if ((size_t)h > JBIG2_MAX_BYTES / stride) return 0;
    *out_stride = stride;
    *out_bytes = stride * (size_t)h;
    return 1;
}

static JbBitmap *bm_new_dim(JbCtx *ctx, int w, int h, int max_w, int fill_bit, AEstado *err) {
    if (w < 0 || h < 0 || w > max_w || h > JBIG2_MAX_DIM) {
        if (err) *err = A_ERR_LIMITE;
        return NULL;
    }
    size_t stride = (w == 0 || h == 0) ? 0 : (((size_t)w + 7u) / 8u);
    size_t bytes = 0;
    if (stride > 0) {
        if ((size_t)h > JBIG2_MAX_BYTES / stride) {
            if (err) *err = A_ERR_LIMITE;
            return NULL;
        }
        bytes = stride * (size_t)h;
    }
    if (bytes > JBIG2_MAX_BYTES - ctx->bitmap_bytes) {
        if (err) *err = A_ERR_LIMITE;
        return NULL;
    }
    JbBitmap *bm = a_calloc(1, sizeof *bm);
    if (!bm) {
        if (err) *err = A_ERR_MEMORIA;
        return NULL;
    }
    bm->rc = 1;
    bm->w = w;
    bm->h = h;
    bm->stride = (int)stride;
    if (bytes > 0) {
        bm->data = a_malloc(bytes);
        if (!bm->data) {
            free(bm);
            if (err) *err = A_ERR_MEMORIA;
            return NULL;
        }
        memset(bm->data, fill_bit ? 0xFF : 0x00, bytes);
        ctx->bitmap_bytes += bytes;
    }
    if (err) *err = A_OK;
    return bm;
}

static JbBitmap *bm_new(JbCtx *ctx, int w, int h, int fill_bit, AEstado *err) {
    return bm_new_dim(ctx, w, h, JBIG2_MAX_DIM, fill_bit, err);
}

static JbBitmap *bm_ref(JbBitmap *bm) {
    if (bm) bm->rc++;
    return bm;
}

static void bm_unref(JbCtx *ctx, JbBitmap *bm) {
    if (!bm) return;
    if (--bm->rc > 0) return;
    if (bm->data && bm->h > 0 && bm->stride > 0) {
        size_t bytes = (size_t)bm->stride * (size_t)bm->h;
        if (bytes <= ctx->bitmap_bytes) ctx->bitmap_bytes -= bytes;
        else ctx->bitmap_bytes = 0;
    }
    free(bm->data);
    free(bm);
}

static void bm_clear_pad(JbBitmap *bm) {
    if (!bm || !bm->data || bm->w <= 0 || bm->h <= 0) return;
    int rem = bm->w & 7;
    if (rem == 0) return;
    uint8_t mask = (uint8_t)(0xFFu << (8 - rem));
    for (int y = 0; y < bm->h; y++) bm->data[(size_t)y * (size_t)bm->stride + (size_t)(bm->stride - 1)] &= mask;
}

static inline int bm_get(const JbBitmap *bm, int x, int y) {
    if (!bm || !bm->data || x < 0 || y < 0 || x >= bm->w || y >= bm->h) return 0;
    return (bm->data[(size_t)y * (size_t)bm->stride + (size_t)(x >> 3)] >> (7 - (x & 7))) & 1;
}

static inline void bm_set(JbBitmap *bm, int x, int y, int v) {
    if (!bm || !bm->data || x < 0 || y < 0 || x >= bm->w || y >= bm->h) return;
    uint8_t *p = &bm->data[(size_t)y * (size_t)bm->stride + (size_t)(x >> 3)];
    uint8_t m = (uint8_t)(0x80u >> (x & 7));
    if (v) *p |= m;
    else *p &= (uint8_t)~m;
}

static JbBitmap *bm_slice(JbCtx *ctx, const JbBitmap *src, int x0, int w, int h, AEstado *err) {
    JbBitmap *dst = bm_new(ctx, w, h, 0, err);
    if (!dst || !dst->data || !src || !src->data) return dst;
    int shift = x0 & 7;
    int byte0 = x0 >> 3;
    int rem = w & 7;
    uint8_t tail_mask = rem ? (uint8_t)(0xFFu << (8 - rem)) : 0xFFu;
    for (int y = 0; y < h && y < src->h; y++) {
        const uint8_t *sr = src->data + (size_t)y * (size_t)src->stride;
        uint8_t *dr = dst->data + (size_t)y * (size_t)dst->stride;
        for (int b = 0; b < dst->stride; b++) {
            int si = byte0 + b;
            uint8_t v = 0;
            if (si >= 0 && si < src->stride) {
                v = (uint8_t)(sr[si] << shift);
                if (shift && si + 1 < src->stride) v |= (uint8_t)(sr[si + 1] >> (8 - shift));
            }
            if (b == dst->stride - 1) v &= tail_mask;
            dr[b] = v;
        }
    }
    return dst;
}

// Combina src sobre dst en (dx, dy) con operador op (0..4).
static void bm_composite(JbBitmap *dst, const JbBitmap *src, int64_t dx, int64_t dy, int op) {
    if (!dst || !src || !dst->data || !src->data || dst->w <= 0 || dst->h <= 0 || src->w <= 0 || src->h <= 0)
        return;
    int64_t x0 = dx < 0 ? 0 : dx;
    int64_t y0 = dy < 0 ? 0 : dy;
    int64_t x1 = dx + src->w > dst->w ? dst->w : dx + src->w;
    int64_t y1 = dy + src->h > dst->h ? dst->h : dy + src->h;
    if (x0 >= x1 || y0 >= y1) return;

    int cw = (int)(x1 - x0);
    int sx0 = (int)(x0 - dx);
    int dx0 = (int)x0;
    int dbyte0 = dx0 >> 3;
    int dbit0 = dx0 & 7;
    int dbyte_last = (int)(x1 - 1) >> 3;
    int nbytes = dbyte_last - dbyte0 + 1;
    int sbyte0 = sx0 >> 3;
    int sbit0 = sx0 & 7;
    int rel = sbit0 - dbit0;

    for (int64_t y = y0; y < y1; y++) {
        const uint8_t *sr = src->data + (size_t)(y - dy) * (size_t)src->stride;
        uint8_t *dr = dst->data + (size_t)y * (size_t)dst->stride;
        for (int i = 0; i < nbytes; i++) {
            uint8_t mask = 0xFFu;
            if (i == 0 && dbit0 > 0) mask &= (uint8_t)(0xFFu >> dbit0);
            if (i == nbytes - 1) {
                int end_bit = (dx0 + cw) & 7;
                if (end_bit > 0) mask &= (uint8_t)(0xFFu << (8 - end_bit));
            }
            uint8_t sv;
            int sb = sbyte0 + i;
            if (rel == 0) {
                sv = (sb >= 0 && sb < src->stride) ? sr[sb] : 0;
            } else if (rel > 0) {
                uint8_t a = (sb >= 0 && sb < src->stride) ? sr[sb] : 0;
                uint8_t b = (sb + 1 >= 0 && sb + 1 < src->stride) ? sr[sb + 1] : 0;
                sv = (uint8_t)((a << rel) | (b >> (8 - rel)));
            } else {
                int r = -rel;
                uint8_t a = (sb - 1 >= 0 && sb - 1 < src->stride) ? sr[sb - 1] : 0;
                uint8_t b = (sb >= 0 && sb < src->stride) ? sr[sb] : 0;
                sv = (uint8_t)((a << (8 - r)) | (b >> r));
            }
            uint8_t dv = dr[dbyte0 + i];
            uint8_t res;
            switch (op) {
            case JB2_OP_OR: res = (uint8_t)(dv | sv); break;
            case JB2_OP_AND: res = (uint8_t)(dv & sv); break;
            case JB2_OP_XOR: res = (uint8_t)(dv ^ sv); break;
            case JB2_OP_XNOR: res = (uint8_t)~(dv ^ sv); break;
            case JB2_OP_REPLACE:
            default: res = sv; break;
            }
            dr[dbyte0 + i] = (uint8_t)((dv & ~mask) | (res & mask));
        }
    }
}

static AEstado pagina_crecer(JbCtx *ctx, int new_h) {
    if (!ctx->pagina || new_h <= ctx->pagina->h) return A_OK;
    if (new_h > JBIG2_MAX_DIM) return A_ERR_LIMITE;
    size_t stride = 0, new_bytes = 0;
    if (!bm_check_dims(ctx->pagina->w, new_h, &stride, &new_bytes)) return A_ERR_LIMITE;
    size_t old_bytes = (size_t)ctx->pagina->stride * (size_t)ctx->pagina->h;
    if (new_bytes > old_bytes && new_bytes - old_bytes > JBIG2_MAX_BYTES - ctx->bitmap_bytes)
        return A_ERR_LIMITE;
    uint8_t *p = a_realloc(ctx->pagina->data, new_bytes);
    if (!p) return A_ERR_MEMORIA;
    if (new_bytes > old_bytes) memset(p + old_bytes, ctx->pag_default_pix ? 0xFF : 0x00, new_bytes - old_bytes);
    ctx->pagina->data = p;
    ctx->pagina->stride = (int)stride;
    ctx->pagina->h = new_h;
    ctx->bitmap_bytes += (new_bytes - old_bytes);
    return A_OK;
}

static AEstado pagina_componer(JbCtx *ctx, const JbBitmap *src, int64_t dx, int64_t dy, int op) {
    if (!ctx->hay_pagina || !ctx->pagina) return A_ERR_FORMATO;
    if (ctx->pag_unknown_h && src && src->h > 0 && dy >= 0) {
        int64_t need = dy + src->h;
        if (need > JBIG2_MAX_DIM) need = JBIG2_MAX_DIM;
        if (need > ctx->pagina->h) {
            AEstado e = pagina_crecer(ctx, (int)need);
            if (e != A_OK) return e;
        }
    }
    bm_composite(ctx->pagina, src, dx, dy, op);
    return A_OK;
}

// ================================================================
// Codificador aritmético MQ (ITU-T T.88 Anexo E) y enteros (Anexo A)
// ================================================================

typedef struct {
    uint16_t qe;
    uint8_t nmps;
    uint8_t nlps;
    uint8_t sw;
} MqEntry;

static const MqEntry mq_tab[47] = {
    {0x5601, 1, 1, 1},   {0x3401, 2, 6, 0},   {0x1801, 3, 9, 0},   {0x0AC1, 4, 12, 0},
    {0x0521, 5, 29, 0},  {0x0221, 38, 33, 0}, {0x5601, 7, 6, 1},   {0x5401, 8, 14, 0},
    {0x4801, 9, 14, 0},  {0x3801, 10, 14, 0}, {0x3001, 11, 17, 0}, {0x2401, 12, 18, 0},
    {0x1C01, 13, 20, 0}, {0x1601, 29, 21, 0}, {0x5601, 15, 14, 1}, {0x5401, 16, 14, 0},
    {0x5101, 17, 15, 0}, {0x4801, 18, 16, 0}, {0x3801, 19, 17, 0}, {0x3401, 20, 18, 0},
    {0x3001, 21, 19, 0}, {0x2801, 22, 19, 0}, {0x2401, 23, 20, 0}, {0x2201, 24, 21, 0},
    {0x1C01, 25, 22, 0}, {0x1801, 26, 23, 0}, {0x1601, 27, 24, 0}, {0x1401, 28, 25, 0},
    {0x1201, 29, 26, 0}, {0x1101, 30, 27, 0}, {0x0AC1, 31, 28, 0}, {0x09C1, 32, 29, 0},
    {0x08A1, 33, 30, 0}, {0x0521, 34, 31, 0}, {0x0441, 35, 32, 0}, {0x02A1, 36, 33, 0},
    {0x0221, 37, 34, 0}, {0x0141, 38, 35, 0}, {0x0111, 39, 36, 0}, {0x0085, 40, 37, 0},
    {0x0049, 41, 38, 0}, {0x0025, 42, 39, 0}, {0x0015, 43, 40, 0}, {0x0009, 44, 41, 0},
    {0x0005, 45, 42, 0}, {0x0001, 45, 43, 0}, {0x5601, 46, 46, 0},
};

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t bp;
    uint32_t c;
    uint32_t a;
    int ct;
    int eof_reads;
    int marker_reads;
    int marker_seen;
} MqDec;

static void mq_bytein(MqDec *mq) {
    uint8_t b = mq->bp < mq->len ? mq->data[mq->bp] : 0xFFu;
    uint8_t b1 = mq->bp + 1 < mq->len ? mq->data[mq->bp + 1] : 0xFFu;
    if (b == 0xFFu) {
        if (b1 > 0x8Fu) {
            mq->c += 0xFF00u;
            mq->ct = 8;
            if (mq->bp < mq->len) {
                mq->marker_seen = 1;
                mq->marker_reads++;
            } else {
                mq->eof_reads++;
            }
        } else {
            mq->bp++;
            mq->c += (uint32_t)b1 << 9;
            mq->ct = 7;
        }
    } else {
        mq->bp++;
        uint8_t nb = mq->bp < mq->len ? mq->data[mq->bp] : 0xFFu;
        mq->c += (uint32_t)nb << 8;
        mq->ct = 8;
        if (mq->bp >= mq->len) mq->eof_reads++;
    }
}

static void mq_init(MqDec *mq, const uint8_t *data, size_t len) {
    memset(mq, 0, sizeof *mq);
    mq->data = data;
    mq->len = len;
    uint8_t b = len > 0 ? data[0] : 0xFFu;
    mq->c = (uint32_t)b << 16;
    mq_bytein(mq);
    mq->c <<= 7;
    mq->ct -= 7;
    mq->a = 0x8000u;
}

static inline int mq_decode(MqDec *mq, uint8_t *cx) {
    uint8_t st = *cx;
    uint8_t idx = st & 0x3Fu;
    uint8_t mps = (uint8_t)(st >> 6);
    if (idx >= 47) idx = 0;
    const MqEntry *e = &mq_tab[idx];
    uint32_t qe = e->qe;
    mq->a -= qe;
    int d;
    if ((mq->c >> 16) < qe) {
        // LPS_EXCHANGE (T.88 Fig. E.17)
        if (mq->a < qe) {
            d = mps;
            *cx = (uint8_t)((mps << 6) | e->nmps);
        } else {
            d = mps ^ 1;
            uint8_t nmps = e->sw ? (uint8_t)(mps ^ 1) : mps;
            *cx = (uint8_t)((nmps << 6) | e->nlps);
        }
        mq->a = qe;
    } else {
        mq->c -= qe << 16;
        if (mq->a & 0x8000u) return mps;
        // MPS_EXCHANGE (T.88 Fig. E.16)
        if (mq->a < qe) {
            d = mps ^ 1;
            uint8_t nmps = e->sw ? (uint8_t)(mps ^ 1) : mps;
            *cx = (uint8_t)((nmps << 6) | e->nlps);
        } else {
            d = mps;
            *cx = (uint8_t)((mps << 6) | e->nmps);
        }
    }
    do {
        if (mq->ct == 0) mq_bytein(mq);
        mq->a <<= 1;
        mq->c <<= 1;
        mq->ct--;
    } while ((mq->a & 0x8000u) == 0);
    return d;
}

static int mq_ia_bit(MqDec *mq, uint8_t *stats, uint32_t *prev) {
    int d = mq_decode(mq, &stats[*prev]);
    if (*prev < 256u) *prev = (*prev << 1) | (uint32_t)d;
    else *prev = (((*prev << 1) | (uint32_t)d) & 511u) | 256u;
    return d;
}

// T.88 Anexo A.2: devuelve 1 con *out válido, 0 si OOB.
static int mq_ia_int(MqDec *mq, uint8_t stats[512], int64_t *out) {
    uint32_t prev = 1;
    int s = mq_ia_bit(mq, stats, &prev);
    int nbits = 0;
    uint32_t base = 0;
    if (mq_ia_bit(mq, stats, &prev) == 0) {
        nbits = 2;
        base = 0;
    } else if (mq_ia_bit(mq, stats, &prev) == 0) {
        nbits = 4;
        base = 4;
    } else if (mq_ia_bit(mq, stats, &prev) == 0) {
        nbits = 6;
        base = 20;
    } else if (mq_ia_bit(mq, stats, &prev) == 0) {
        nbits = 8;
        base = 84;
    } else if (mq_ia_bit(mq, stats, &prev) == 0) {
        nbits = 12;
        base = 340;
    } else {
        nbits = 32;
        base = 4436;
    }
    uint32_t v = 0;
    for (int i = 0; i < nbits; i++) v = (v << 1) | (uint32_t)mq_ia_bit(mq, stats, &prev);
    v += base;
    if (s == 1 && v == 0) {
        *out = 0;
        return 0;  // OOB
    }
    *out = s ? -(int64_t)v : (int64_t)v;
    return 1;
}

static uint32_t mq_iaid(MqDec *mq, uint8_t *stats, int codelen) {
    uint32_t prev = 1;
    for (int i = 0; i < codelen; i++) {
        int d = mq_decode(mq, &stats[prev]);
        prev = (prev << 1) | (uint32_t)d;
    }
    return prev - (1u << codelen);
}

// ================================================================
// Lector de bits MSB-first y Huffman (ITU-T T.88 Anexo B)
// ================================================================

typedef struct {
    const uint8_t *data;
    size_t len;
    size_t bitpos;
    int eof;
} BitReader;

static inline void br_init(BitReader *br, const uint8_t *data, size_t len) {
    br->data = data;
    br->len = len;
    br->bitpos = 0;
    br->eof = 0;
}

static inline void br_align(BitReader *br) {
    size_t rem = br->bitpos & 7u;
    if (rem) br->bitpos += 8u - rem;
}

static inline size_t br_bytepos(const BitReader *br) {
    return (br->bitpos + 7u) >> 3;
}

static inline int br_read_bit(BitReader *br) {
    size_t byte = br->bitpos >> 3;
    if (byte >= br->len) {
        br->eof = 1;
        return 0;
    }
    int bit = (br->data[byte] >> (7 - (br->bitpos & 7u))) & 1;
    br->bitpos++;
    return bit;
}

static uint32_t br_read_bits(BitReader *br, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) v = (v << 1) | (uint32_t)br_read_bit(br);
    return v;
}

typedef struct {
    int64_t range_low;
    uint8_t preflen;
    uint8_t rangelen;
    uint8_t is_lower;
    uint8_t is_oob;
} HuffLine;

typedef struct {
    HuffLine *lines;
    size_t n;
    int oob;
    int max_preflen;
    // Índice canónico ordenado por (preflen, índice original) para búsqueda O(max_preflen).
    uint32_t lencount[33];
    uint32_t firstcode[33];
    uint32_t firstidx[33];
    uint32_t *order;
} HuffTable;

static void huff_free(HuffTable *t) {
    if (!t) return;
    free(t->lines);
    free(t->order);
    memset(t, 0, sizeof *t);
}

static AEstado huff_build(HuffTable *t, const HuffLine *lines, size_t n, int oob) {
    memset(t, 0, sizeof *t);
    if (n == 0 || n > JBIG2_MAX_SYMBOLS) return A_ERR_LIMITE;
    t->lines = a_malloc(n * sizeof *t->lines);
    t->order = a_malloc(n * sizeof *t->order);
    if (!t->lines || !t->order) {
        huff_free(t);
        return A_ERR_MEMORIA;
    }
    memcpy(t->lines, lines, n * sizeof *lines);
    t->n = n;
    t->oob = oob;

    int maxp = 0;
    for (size_t i = 0; i < n; i++) {
        int pl = lines[i].preflen;
        if (pl > 32) {
            huff_free(t);
            return A_ERR_FORMATO;
        }
        if (pl > 0) {
            t->lencount[pl]++;
            if (pl > maxp) maxp = pl;
        }
    }
    t->max_preflen = maxp;
    if (maxp == 0) return A_OK;

    uint32_t code = 0;
    uint32_t off = 0;
    for (int l = 1; l <= maxp; l++) {
        code = (code + t->lencount[l - 1]) << 1;
        t->firstcode[l] = code;
        t->firstidx[l] = off;
        off += t->lencount[l];
    }
    uint32_t cur[33];
    memcpy(cur, t->firstidx, sizeof cur);
    for (size_t i = 0; i < n; i++) {
        int pl = lines[i].preflen;
        if (pl > 0) t->order[cur[pl]++] = (uint32_t)i;
    }
    return A_OK;
}

// Decodifica un entero de Huffman: 1 = valor en *out, 0 = OOB, -1 = error/EOF.
static int huff_decode(const HuffTable *t, BitReader *br, int64_t *out) {
    if (!t || !t->lines) return -1;
    uint32_t code = 0;
    for (int l = 1; l <= t->max_preflen; l++) {
        int bit = br_read_bit(br);
        if (br->eof) return -1;
        code = (code << 1) | (uint32_t)bit;
        uint32_t cnt = t->lencount[l];
        if (cnt > 0 && code >= t->firstcode[l] && code - t->firstcode[l] < cnt) {
            const HuffLine *ln = &t->lines[t->order[t->firstidx[l] + (code - t->firstcode[l])]];
            if (ln->is_oob) {
                *out = 0;
                return 0;
            }
            uint32_t extra = ln->rangelen ? br_read_bits(br, ln->rangelen) : 0;
            if (br->eof && ln->rangelen) return -1;
            if (ln->is_lower) *out = ln->range_low - (int64_t)extra;
            else *out = ln->range_low + (int64_t)extra;
            return 1;
        }
    }
    return -1;
}

// Tablas estándar ITU-T T.88 Anexo B (B.1..B.15).
// Cada fila: {range_low, preflen, rangelen, is_lower, is_oob}.
static const HuffLine jb2_b1[] = {
    {0, 1, 4, 0, 0}, {16, 2, 8, 0, 0}, {272, 3, 16, 0, 0}, {65808, 3, 32, 0, 0},
};
static const HuffLine jb2_b2[] = {
    {0, 1, 0, 0, 0}, {1, 2, 0, 0, 0}, {2, 3, 0, 0, 0}, {3, 4, 3, 0, 0},
    {11, 5, 6, 0, 0}, {75, 6, 32, 0, 0}, {0, 6, 0, 0, 1},
};
static const HuffLine jb2_b3[] = {
    {-256, 8, 8, 0, 0}, {0, 1, 0, 0, 0}, {1, 2, 0, 0, 0}, {2, 3, 0, 0, 0},
    {3, 4, 3, 0, 0}, {11, 5, 6, 0, 0}, {-257, 8, 32, 1, 0}, {75, 7, 32, 0, 0},
    {0, 6, 0, 0, 1},
};
static const HuffLine jb2_b4[] = {
    {1, 1, 0, 0, 0}, {2, 2, 0, 0, 0}, {3, 3, 0, 0, 0}, {4, 4, 3, 0, 0},
    {12, 5, 6, 0, 0}, {76, 5, 32, 0, 0},
};
static const HuffLine jb2_b5[] = {
    {-255, 7, 8, 0, 0}, {1, 1, 0, 0, 0}, {2, 2, 0, 0, 0}, {3, 3, 0, 0, 0},
    {4, 4, 3, 0, 0}, {12, 5, 6, 0, 0}, {-256, 7, 32, 1, 0}, {76, 6, 32, 0, 0},
};
static const HuffLine jb2_b6[] = {
    {-2048, 5, 10, 0, 0}, {-1024, 4, 9, 0, 0}, {-512, 4, 8, 0, 0}, {-256, 4, 7, 0, 0},
    {-128, 5, 6, 0, 0}, {-64, 5, 5, 0, 0}, {-32, 4, 5, 0, 0}, {0, 2, 7, 0, 0},
    {128, 3, 7, 0, 0}, {256, 3, 8, 0, 0}, {512, 4, 9, 0, 0}, {1024, 4, 10, 0, 0},
    {-2049, 6, 32, 1, 0}, {2048, 6, 32, 0, 0},
};
static const HuffLine jb2_b7[] = {
    {-1024, 4, 9, 0, 0}, {-512, 3, 8, 0, 0}, {-256, 4, 7, 0, 0}, {-128, 5, 6, 0, 0},
    {-64, 5, 5, 0, 0}, {-32, 4, 5, 0, 0}, {0, 4, 5, 0, 0}, {32, 5, 5, 0, 0},
    {64, 5, 6, 0, 0}, {128, 4, 7, 0, 0}, {256, 3, 8, 0, 0}, {512, 3, 9, 0, 0},
    {1024, 3, 10, 0, 0}, {-1025, 5, 32, 1, 0}, {2048, 5, 32, 0, 0},
};
static const HuffLine jb2_b8[] = {
    {-15, 8, 3, 0, 0}, {-7, 9, 1, 0, 0}, {-5, 8, 1, 0, 0}, {-3, 9, 0, 0, 0},
    {-2, 7, 0, 0, 0}, {-1, 4, 0, 0, 0}, {0, 2, 1, 0, 0}, {2, 5, 0, 0, 0},
    {3, 6, 0, 0, 0}, {4, 3, 4, 0, 0}, {20, 6, 1, 0, 0}, {22, 4, 4, 0, 0},
    {38, 4, 5, 0, 0}, {70, 5, 6, 0, 0}, {134, 5, 7, 0, 0}, {262, 6, 7, 0, 0},
    {390, 7, 8, 0, 0}, {646, 6, 10, 0, 0}, {-16, 9, 32, 1, 0}, {1670, 9, 32, 0, 0},
    {0, 2, 0, 0, 1},
};
static const HuffLine jb2_b9[] = {
    {-31, 8, 4, 0, 0}, {-15, 9, 2, 0, 0}, {-11, 8, 2, 0, 0}, {-7, 9, 1, 0, 0},
    {-5, 7, 1, 0, 0}, {-3, 4, 1, 0, 0}, {-1, 3, 1, 0, 0}, {1, 3, 1, 0, 0},
    {3, 5, 1, 0, 0}, {5, 6, 1, 0, 0}, {7, 3, 5, 0, 0}, {39, 6, 2, 0, 0},
    {43, 4, 5, 0, 0}, {75, 4, 6, 0, 0}, {139, 5, 7, 0, 0}, {267, 5, 8, 0, 0},
    {523, 6, 8, 0, 0}, {779, 7, 9, 0, 0}, {1291, 6, 11, 0, 0}, {-32, 9, 32, 1, 0},
    {3339, 9, 32, 0, 0}, {0, 2, 0, 0, 1},
};
static const HuffLine jb2_b10[] = {
    {-21, 7, 4, 0, 0}, {-5, 8, 0, 0, 0}, {-4, 7, 0, 0, 0}, {-3, 5, 0, 0, 0},
    {-2, 2, 2, 0, 0}, {2, 5, 0, 0, 0}, {3, 6, 0, 0, 0}, {4, 7, 0, 0, 0},
    {5, 8, 0, 0, 0}, {6, 2, 6, 0, 0}, {70, 5, 5, 0, 0}, {102, 6, 5, 0, 0},
    {134, 6, 6, 0, 0}, {198, 6, 7, 0, 0}, {326, 6, 8, 0, 0}, {582, 6, 9, 0, 0},
    {1094, 6, 10, 0, 0}, {2118, 7, 11, 0, 0}, {-22, 8, 32, 1, 0}, {4166, 8, 32, 0, 0},
    {0, 2, 0, 0, 1},
};
static const HuffLine jb2_b11[] = {
    {1, 1, 0, 0, 0}, {2, 2, 1, 0, 0}, {4, 4, 0, 0, 0}, {5, 4, 1, 0, 0},
    {7, 5, 1, 0, 0}, {9, 5, 2, 0, 0}, {13, 6, 2, 0, 0}, {17, 7, 2, 0, 0},
    {21, 7, 3, 0, 0}, {29, 7, 4, 0, 0}, {45, 7, 5, 0, 0}, {77, 7, 6, 0, 0},
    {141, 7, 32, 0, 0},
};
static const HuffLine jb2_b12[] = {
    {1, 1, 0, 0, 0}, {2, 2, 0, 0, 0}, {3, 3, 1, 0, 0}, {5, 5, 0, 0, 0},
    {6, 5, 1, 0, 0}, {8, 6, 1, 0, 0}, {10, 7, 0, 0, 0}, {11, 7, 1, 0, 0},
    {13, 7, 2, 0, 0}, {17, 7, 3, 0, 0}, {25, 7, 4, 0, 0}, {41, 8, 5, 0, 0},
    {73, 8, 32, 0, 0},
};
static const HuffLine jb2_b13[] = {
    {1, 1, 0, 0, 0}, {2, 3, 0, 0, 0}, {3, 4, 0, 0, 0}, {4, 5, 0, 0, 0},
    {5, 4, 1, 0, 0}, {7, 3, 3, 0, 0}, {15, 6, 1, 0, 0}, {17, 6, 2, 0, 0},
    {21, 6, 3, 0, 0}, {29, 6, 4, 0, 0}, {45, 6, 5, 0, 0}, {77, 7, 6, 0, 0},
    {141, 7, 32, 0, 0},
};
static const HuffLine jb2_b14[] = {
    {-2, 3, 0, 0, 0}, {-1, 3, 0, 0, 0}, {0, 1, 0, 0, 0}, {1, 3, 0, 0, 0},
    {2, 3, 0, 0, 0},
};
static const HuffLine jb2_b15[] = {
    {-24, 7, 4, 0, 0}, {-8, 6, 2, 0, 0}, {-4, 5, 1, 0, 0}, {-2, 4, 0, 0, 0},
    {-1, 3, 0, 0, 0}, {0, 1, 0, 0, 0}, {1, 3, 0, 0, 0}, {2, 4, 0, 0, 0},
    {3, 5, 1, 0, 0}, {5, 6, 2, 0, 0}, {9, 7, 4, 0, 0}, {-25, 7, 32, 1, 0},
    {25, 7, 32, 0, 0},
};

static AEstado huff_std(HuffTable *t, int id) {
    switch (id) {
    case 1: return huff_build(t, jb2_b1, sizeof jb2_b1 / sizeof jb2_b1[0], 0);
    case 2: return huff_build(t, jb2_b2, sizeof jb2_b2 / sizeof jb2_b2[0], 1);
    case 3: return huff_build(t, jb2_b3, sizeof jb2_b3 / sizeof jb2_b3[0], 1);
    case 4: return huff_build(t, jb2_b4, sizeof jb2_b4 / sizeof jb2_b4[0], 0);
    case 5: return huff_build(t, jb2_b5, sizeof jb2_b5 / sizeof jb2_b5[0], 0);
    case 6: return huff_build(t, jb2_b6, sizeof jb2_b6 / sizeof jb2_b6[0], 0);
    case 7: return huff_build(t, jb2_b7, sizeof jb2_b7 / sizeof jb2_b7[0], 0);
    case 8: return huff_build(t, jb2_b8, sizeof jb2_b8 / sizeof jb2_b8[0], 1);
    case 9: return huff_build(t, jb2_b9, sizeof jb2_b9 / sizeof jb2_b9[0], 1);
    case 10: return huff_build(t, jb2_b10, sizeof jb2_b10 / sizeof jb2_b10[0], 1);
    case 11: return huff_build(t, jb2_b11, sizeof jb2_b11 / sizeof jb2_b11[0], 0);
    case 12: return huff_build(t, jb2_b12, sizeof jb2_b12 / sizeof jb2_b12[0], 0);
    case 13: return huff_build(t, jb2_b13, sizeof jb2_b13 / sizeof jb2_b13[0], 0);
    case 14: return huff_build(t, jb2_b14, sizeof jb2_b14 / sizeof jb2_b14[0], 0);
    case 15: return huff_build(t, jb2_b15, sizeof jb2_b15 / sizeof jb2_b15[0], 0);
    default: return A_ERR_FORMATO;
    }
}

// Segmento tipo 53 (T.88 B.2): tabla Huffman personalizada.
static AEstado parse_huff_table(const uint8_t *data, size_t len, HuffTable *out) {
    if (len < 9) return A_ERR_FORMATO;
    uint8_t flags = data[0];
    int oob = flags & 1;
    int htps = ((flags >> 1) & 7) + 1;
    int htrs = ((flags >> 4) & 7) + 1;
    int64_t htlow = i32be(data + 1);
    int64_t hthigh = i32be(data + 5);
    if (hthigh < htlow) return A_ERR_FORMATO;

    BitReader br;
    br_init(&br, data + 9, len - 9);
    HuffLine *lines = NULL;
    size_t n = 0, cap = 0;
    int64_t cur = htlow;
    AEstado err = A_ERR_FORMATO;

    while (cur < hthigh) {
        if (n + 4 > JBIG2_MAX_HUFF_LINES) {
            err = A_ERR_LIMITE;
            goto fail;
        }
        if (n + 4 > cap) {
            size_t nc = cap ? cap * 2 : 32;
            HuffLine *p = a_realloc(lines, nc * sizeof *p);
            if (!p) {
                err = A_ERR_MEMORIA;
                goto fail;
            }
            lines = p;
            cap = nc;
        }
        uint32_t pl = br_read_bits(&br, htps);
        uint32_t rl = br_read_bits(&br, htrs);
        if (br.eof || pl > 32u || rl > 32u) goto fail;
        lines[n++] = (HuffLine){cur, (uint8_t)pl, (uint8_t)rl, 0, 0};
        cur += (int64_t)((uint64_t)1u << rl);
    }

    if (n + 3 > cap) {
        size_t nc = n + 3;
        HuffLine *p = a_realloc(lines, nc * sizeof *p);
        if (!p) {
            err = A_ERR_MEMORIA;
            goto fail;
        }
        lines = p;
        cap = nc;
    }
    uint32_t pl_low = br_read_bits(&br, htps);
    if (br.eof || pl_low > 32u) goto fail;
    lines[n++] = (HuffLine){htlow - 1, (uint8_t)pl_low, 32, 1, 0};

    uint32_t pl_high = br_read_bits(&br, htps);
    if (br.eof || pl_high > 32u) goto fail;
    lines[n++] = (HuffLine){hthigh, (uint8_t)pl_high, 32, 0, 0};

    if (oob) {
        uint32_t pl_oob = br_read_bits(&br, htps);
        if (br.eof || pl_oob > 32u) goto fail;
        lines[n++] = (HuffLine){0, (uint8_t)pl_oob, 0, 0, 1};
    }

    err = huff_build(out, lines, n, oob);
fail:
    free(lines);
    return err;
}

// ================================================================
// Decodificador MMR (ITU-T T.6 / Grupo 4) para JBIG2
// ================================================================

typedef struct {
    const char *bits;
    int val;
} MmrCode;

#define MMR_BITS 13

static const MmrCode mmr_white[] = {
    {"00110101", 0},   {"000111", 1},     {"0111", 2},       {"1000", 3},
    {"1011", 4},       {"1100", 5},       {"1110", 6},       {"1111", 7},
    {"10011", 8},      {"10100", 9},      {"00111", 10},     {"01000", 11},
    {"001000", 12},    {"000011", 13},    {"110100", 14},    {"110101", 15},
    {"101010", 16},    {"101011", 17},    {"0100111", 18},   {"0001100", 19},
    {"0001000", 20},   {"0010111", 21},   {"0000011", 22},   {"0000100", 23},
    {"0101000", 24},   {"0101011", 25},   {"0010011", 26},   {"0100100", 27},
    {"0011000", 28},   {"00000010", 29},  {"00000011", 30},  {"00011010", 31},
    {"00011011", 32},  {"00010010", 33},  {"00010011", 34},  {"00010100", 35},
    {"00010101", 36},  {"00010110", 37},  {"00010111", 38},  {"00101000", 39},
    {"00101001", 40},  {"00101010", 41},  {"00101011", 42},  {"00101100", 43},
    {"00101101", 44},  {"00000100", 45},  {"00000101", 46},  {"00001010", 47},
    {"00001011", 48},  {"01010010", 49},  {"01010011", 50},  {"01010100", 51},
    {"01010101", 52},  {"00100100", 53},  {"00100101", 54},  {"01011000", 55},
    {"01011001", 56},  {"01011010", 57},  {"01011011", 58},  {"01001010", 59},
    {"01001011", 60},  {"00110010", 61},  {"00110011", 62},  {"00110100", 63},
    {"11011", 64},     {"10010", 128},    {"010111", 192},   {"0110111", 256},
    {"00110110", 320}, {"00110111", 384}, {"01100100", 448}, {"01100101", 512},
    {"01101000", 576}, {"01100111", 640}, {"011001100", 704}, {"011001101", 768},
    {"011010010", 832}, {"011010011", 896}, {"011010100", 960}, {"011010101", 1024},
    {"011010110", 1088}, {"011010111", 1152}, {"011011000", 1216}, {"011011001", 1280},
    {"011011010", 1344}, {"011011011", 1408}, {"010011000", 1472}, {"010011001", 1536},
    {"010011010", 1600}, {"011000", 1664}, {"010011011", 1728},
};

static const MmrCode mmr_black[] = {
    {"0000110111", 0},   {"010", 1},        {"11", 2},         {"10", 3},
    {"011", 4},          {"0011", 5},       {"0010", 6},       {"00011", 7},
    {"000101", 8},       {"000100", 9},     {"0000100", 10},   {"0000101", 11},
    {"0000111", 12},     {"00000100", 13},  {"00000111", 14},  {"000011000", 15},
    {"0000010111", 16},  {"0000011000", 17}, {"0000001000", 18}, {"00001100111", 19},
    {"00001101000", 20}, {"00001101100", 21}, {"00000110111", 22}, {"00000101000", 23},
    {"00000010111", 24}, {"00000011000", 25}, {"000011001010", 26}, {"000011001011", 27},
    {"000011001100", 28}, {"000011001101", 29}, {"000001101000", 30}, {"000001101001", 31},
    {"000001101010", 32}, {"000001101011", 33}, {"000011010010", 34}, {"000011010011", 35},
    {"000011010100", 36}, {"000011010101", 37}, {"000011010110", 38}, {"000011010111", 39},
    {"000001101100", 40}, {"000001101101", 41}, {"000011011010", 42}, {"000011011011", 43},
    {"000001010100", 44}, {"000001010101", 45}, {"000001010110", 46}, {"000001010111", 47},
    {"000001100100", 48}, {"000001100101", 49}, {"000001010010", 50}, {"000001010011", 51},
    {"000000100100", 52}, {"000000110111", 53}, {"000000111000", 54}, {"000000100111", 55},
    {"000000101000", 56}, {"000001011000", 57}, {"000001011001", 58}, {"000000101011", 59},
    {"000000101100", 60}, {"000001011010", 61}, {"000001100110", 62}, {"000001100111", 63},
    {"0000001111", 64},   {"000011001000", 128}, {"000011001001", 192}, {"000001011011", 256},
    {"000000110011", 320}, {"000000110100", 384}, {"000000110101", 448}, {"0000001101100", 512},
    {"0000001101101", 576}, {"0000001001010", 640}, {"0000001001011", 704}, {"0000001001100", 768},
    {"0000001001101", 832}, {"0000001110010", 896}, {"0000001110011", 960}, {"0000001110100", 1024},
    {"0000001110101", 1088}, {"0000001110110", 1152}, {"0000001110111", 1216}, {"0000001010010", 1280},
    {"0000001010011", 1344}, {"0000001010100", 1408}, {"0000001010101", 1472}, {"0000001011010", 1536},
    {"0000001011011", 1600}, {"0000001100100", 1664}, {"0000001100101", 1728},
};

static const MmrCode mmr_ext[] = {
    {"00000001000", 1792}, {"00000001100", 1856}, {"00000001101", 1920},
    {"000000010010", 1984}, {"000000010011", 2048}, {"000000010100", 2112},
    {"000000010101", 2176}, {"000000010110", 2240}, {"000000010111", 2304},
    {"000000011100", 2368}, {"000000011101", 2432}, {"000000011110", 2496},
    {"000000011111", 2560},
};

static void mmr_fill_tab(uint32_t *t, const MmrCode *c, size_t n) {
    for (size_t i = 0; i < n; i++) {
        int code = 0, len = 0;
        for (; c[i].bits[len]; len++) code = (code << 1) | (c[i].bits[len] == '1');
        int pad = MMR_BITS - len;
        uint32_t v = ((uint32_t)len << 16) | (uint32_t)c[i].val;
        uint32_t start = (uint32_t)code << pad;
        for (uint32_t k = 0; k < (1u << pad); k++) t[start + k] = v;
    }
}

static uint32_t mmr_peek(const uint8_t *p, size_t nbits, size_t pos, int n) {
    uint32_t v = 0;
    for (int i = 0; i < n; i++) {
        size_t q = pos + (size_t)i;
        int bit = q < nbits ? (p[q >> 3] >> (7 - (q & 7u))) & 1 : 0;
        v = (v << 1) | (uint32_t)bit;
    }
    return v;
}

static int mmr_run(const uint8_t *p, size_t nbits, size_t *pos, const uint32_t *tab, int *out) {
    int total = 0;
    for (int g = 0; g < 64; g++) {
        uint32_t e = tab[mmr_peek(p, nbits, *pos, MMR_BITS)];
        if (!e) return -1;
        int len = (int)(e >> 16);
        int run = (int)(e & 0xFFFFu);
        if (*pos + (size_t)len > nbits) return 0;
        *pos += (size_t)len;
        total += run;
        if (run < 64) {
            *out = total;
            return 1;
        }
    }
    return -1;
}

static void mmr_paint(uint8_t *row, int from, int to, int w, int bit) {
    if (from < 0) from = 0;
    if (to > w) to = w;
    for (int x = from; x < to; x++) {
        if (bit) row[x >> 3] |= (uint8_t)(0x80u >> (x & 7));
        else row[x >> 3] &= (uint8_t)~(0x80u >> (x & 7));
    }
}

static int mmr_transitions(const uint8_t *row, int w, int *ref) {
    int n = 0, prev = 0;
    for (int x = 0; x < w; x++) {
        int bit = (row[x >> 3] >> (7 - (x & 7))) & 1;
        if (bit != prev) {
            ref[n++] = x;
            prev = bit;
        }
    }
    if (prev != 0) ref[n++] = w;
    return n;
}

static AEstado decode_mmr(const uint8_t *data, size_t len, JbBitmap *bm, size_t *out_consumed) {
    if (bm->w <= 0 || bm->h <= 0 || !bm->data) {
        if (out_consumed) *out_consumed = 0;
        return A_OK;
    }
    static uint32_t tab_w[1 << MMR_BITS];
    static uint32_t tab_b[1 << MMR_BITS];
    static int tabs_ready = 0;
    if (!tabs_ready) {
        mmr_fill_tab(tab_w, mmr_white, sizeof mmr_white / sizeof mmr_white[0]);
        mmr_fill_tab(tab_w, mmr_ext, sizeof mmr_ext / sizeof mmr_ext[0]);
        mmr_fill_tab(tab_b, mmr_black, sizeof mmr_black / sizeof mmr_black[0]);
        mmr_fill_tab(tab_b, mmr_ext, sizeof mmr_ext / sizeof mmr_ext[0]);
        tabs_ready = 1;
    }
    int w = bm->w, h = bm->h;
    int *ref = a_malloc(((size_t)w + 2u) * sizeof *ref);
    if (!ref) return A_ERR_MEMORIA;
    int nref = 0;
    size_t nbits = len * 8u;
    size_t pos = 0;
    memset(bm->data, 0, (size_t)bm->stride * (size_t)h);

    for (int y = 0; y < h; y++) {
        if (pos + 24u <= nbits && mmr_peek(data, nbits, pos, 24) == 0x001001u) {
            pos += 24u;
            break;
        }
        uint8_t *row = bm->data + (size_t)y * (size_t)bm->stride;
        int a0 = -1, color = 0, desde = 0;
        int64_t iter = 0, cap = 4 * (int64_t)w + 256;
        while (a0 < w) {
            if (++iter > cap) {
                free(ref);
                return A_ERR_FORMATO;
            }
            while (desde < nref && ref[desde] <= a0) desde++;
            int b1 = w, b2 = w, i1 = -1;
            for (int i = desde; i < nref; i++) {
                int col = (i & 1) ? 0 : 1;
                if (col != color) {
                    i1 = i;
                    b1 = ref[i];
                    break;
                }
            }
            if (i1 >= 0 && i1 + 1 < nref) b2 = ref[i1 + 1];
            int ini = a0 < 0 ? 0 : a0;

            uint32_t pk = mmr_peek(data, nbits, pos, 12);
            int mode = 999, mlen = 0;
            if (pk & 0x800u) { mode = 0; mlen = 1; }
            else if ((pk >> 9) == 3u) { mode = 1; mlen = 3; }
            else if ((pk >> 9) == 2u) { mode = -1; mlen = 3; }
            else if ((pk >> 9) == 1u) { mode = 101; mlen = 3; }       // H
            else if ((pk >> 8) == 1u) { mode = 100; mlen = 4; }       // P
            else if ((pk >> 6) == 3u) { mode = 2; mlen = 6; }
            else if ((pk >> 6) == 2u) { mode = -2; mlen = 6; }
            else if ((pk >> 5) == 3u) { mode = 3; mlen = 7; }
            else if ((pk >> 5) == 2u) { mode = -3; mlen = 7; }
            else if (pk == 1u) { mode = 102; mlen = 12; }             // EOFB/EOL
            if (mode == 999 || pos + (size_t)mlen > nbits) {
                free(ref);
                return A_ERR_FORMATO;
            }
            pos += (size_t)mlen;
            if (mode == 102) goto done;
            if (mode == 100) {
                if (b2 <= ini) {
                    free(ref);
                    return A_ERR_FORMATO;
                }
                mmr_paint(row, ini, b2, w, color);
                a0 = b2;
            } else if (mode == 101) {
                int r1 = 0, r2 = 0;
                if (mmr_run(data, nbits, &pos, color ? tab_b : tab_w, &r1) <= 0) {
                    free(ref);
                    return A_ERR_FORMATO;
                }
                int a1 = ini + r1;
                if (a1 > w) a1 = w;
                mmr_paint(row, ini, a1, w, color);
                if (mmr_run(data, nbits, &pos, color ? tab_w : tab_b, &r2) <= 0) {
                    free(ref);
                    return A_ERR_FORMATO;
                }
                int a2 = a1 + r2;
                if (a2 > w) a2 = w;
                mmr_paint(row, a1, a2, w, !color);
                if (a2 <= a0) {
                    free(ref);
                    return A_ERR_FORMATO;
                }
                a0 = a2;
            } else {
                int a1 = b1 + mode;
                if (a1 < ini) a1 = ini;
                if (a1 > w) a1 = w;
                mmr_paint(row, ini, a1, w, color);
                a0 = a1;
                color ^= 1;
            }
        }
        nref = mmr_transitions(row, w, ref);
    }
    if (pos + 24u <= nbits && mmr_peek(data, nbits, pos, 24) == 0x001001u) pos += 24u;
done:
    free(ref);
    bm_clear_pad(bm);
    if (out_consumed) *out_consumed = (pos + 7u) >> 3;
    return A_OK;
}

// ================================================================
// Regiones genéricas (T.88 6.2) y de refinamiento (T.88 6.3)
// ================================================================

static size_t gb_stats_size(int tmpl) {
    switch (tmpl) {
    case 0: return 1u << 16;
    case 1: return 1u << 13;
    case 2: return 1u << 10;
    case 3: return 1u << 10;
    default: return 0;
    }
}

static size_t gr_stats_size(int tmpl) {
    return tmpl == 0 ? (1u << 13) : (1u << 10);
}

static inline int mq_agotado(const MqDec *mq) {
    return mq->eof_reads > JBIG2_MAX_EOF_READS || mq->marker_reads > JBIG2_MAX_MARKER_READS;
}

static AEstado decode_generic_arith(MqDec *mq, uint8_t *stats, JbBitmap *bm,
                                    int tmpl, int tpgdon, const int32_t atx[4],
                                    const int32_t aty[4], const JbBitmap *skip) {
    int w = bm->w, h = bm->h;
    if (w <= 0 || h <= 0 || !bm->data) return A_OK;
    static const uint32_t ltp_cx_tab[4] = {0x9B25u, 0x0795u, 0x00E5u, 0x0195u};
    uint32_t ltp_cx = ltp_cx_tab[tmpl & 3];
    int ltp = 0;

    memset(bm->data, 0, (size_t)bm->stride * (size_t)h);

    for (int y = 0; y < h; y++) {
        if (tpgdon) ltp ^= mq_decode(mq, &stats[ltp_cx]);
        if (ltp) {
            if (y > 0) {
                memcpy(bm->data + (size_t)y * (size_t)bm->stride,
                       bm->data + (size_t)(y - 1) * (size_t)bm->stride,
                       (size_t)bm->stride);
            }
            continue;
        }
        for (int x = 0; x < w; x++) {
            if (mq_agotado(mq)) return A_ERR_FORMATO;
            if (skip && bm_get(skip, x, y)) continue;
            uint32_t cx = 0;
            if (tmpl == 0) {
                cx = ((uint32_t)bm_get(bm, x + atx[3], y + aty[3]) << 15) |
                     ((uint32_t)bm_get(bm, x - 1, y - 2) << 14) |
                     ((uint32_t)bm_get(bm, x, y - 2) << 13) |
                     ((uint32_t)bm_get(bm, x + 1, y - 2) << 12) |
                     ((uint32_t)bm_get(bm, x + atx[2], y + aty[2]) << 11) |
                     ((uint32_t)bm_get(bm, x + atx[1], y + aty[1]) << 10) |
                     ((uint32_t)bm_get(bm, x - 2, y - 1) << 9) |
                     ((uint32_t)bm_get(bm, x - 1, y - 1) << 8) |
                     ((uint32_t)bm_get(bm, x, y - 1) << 7) |
                     ((uint32_t)bm_get(bm, x + 1, y - 1) << 6) |
                     ((uint32_t)bm_get(bm, x + 2, y - 1) << 5) |
                     ((uint32_t)bm_get(bm, x + atx[0], y + aty[0]) << 4) |
                     ((uint32_t)bm_get(bm, x - 4, y) << 3) |
                     ((uint32_t)bm_get(bm, x - 3, y) << 2) |
                     ((uint32_t)bm_get(bm, x - 2, y) << 1) |
                     (uint32_t)bm_get(bm, x - 1, y);
            } else if (tmpl == 1) {
                cx = ((uint32_t)bm_get(bm, x - 1, y - 2) << 12) |
                     ((uint32_t)bm_get(bm, x, y - 2) << 11) |
                     ((uint32_t)bm_get(bm, x + 1, y - 2) << 10) |
                     ((uint32_t)bm_get(bm, x + 2, y - 2) << 9) |
                     ((uint32_t)bm_get(bm, x - 2, y - 1) << 8) |
                     ((uint32_t)bm_get(bm, x - 1, y - 1) << 7) |
                     ((uint32_t)bm_get(bm, x, y - 1) << 6) |
                     ((uint32_t)bm_get(bm, x + 1, y - 1) << 5) |
                     ((uint32_t)bm_get(bm, x + 2, y - 1) << 4) |
                     ((uint32_t)bm_get(bm, x + atx[0], y + aty[0]) << 3) |
                     ((uint32_t)bm_get(bm, x - 3, y) << 2) |
                     ((uint32_t)bm_get(bm, x - 2, y) << 1) |
                     (uint32_t)bm_get(bm, x - 1, y);
            } else if (tmpl == 2) {
                cx = ((uint32_t)bm_get(bm, x - 1, y - 2) << 9) |
                     ((uint32_t)bm_get(bm, x, y - 2) << 8) |
                     ((uint32_t)bm_get(bm, x + 1, y - 2) << 7) |
                     ((uint32_t)bm_get(bm, x - 2, y - 1) << 6) |
                     ((uint32_t)bm_get(bm, x - 1, y - 1) << 5) |
                     ((uint32_t)bm_get(bm, x, y - 1) << 4) |
                     ((uint32_t)bm_get(bm, x + 1, y - 1) << 3) |
                     ((uint32_t)bm_get(bm, x + atx[0], y + aty[0]) << 2) |
                     ((uint32_t)bm_get(bm, x - 2, y) << 1) |
                     (uint32_t)bm_get(bm, x - 1, y);
            } else {
                cx = ((uint32_t)bm_get(bm, x - 3, y - 1) << 9) |
                     ((uint32_t)bm_get(bm, x - 2, y - 1) << 8) |
                     ((uint32_t)bm_get(bm, x - 1, y - 1) << 7) |
                     ((uint32_t)bm_get(bm, x, y - 1) << 6) |
                     ((uint32_t)bm_get(bm, x + 1, y - 1) << 5) |
                     ((uint32_t)bm_get(bm, x + atx[0], y + aty[0]) << 4) |
                     ((uint32_t)bm_get(bm, x - 4, y) << 3) |
                     ((uint32_t)bm_get(bm, x - 3, y) << 2) |
                     ((uint32_t)bm_get(bm, x - 2, y) << 1) |
                     (uint32_t)bm_get(bm, x - 1, y);
            }
            if (mq_decode(mq, &stats[cx])) bm_set(bm, x, y, 1);
        }
    }
    bm_clear_pad(bm);
    return A_OK;
}

static AEstado decode_refinement_arith(MqDec *mq, uint8_t *stats, JbBitmap *bm,
                                       const JbBitmap *ref, int64_t ref_dx, int64_t ref_dy,
                                       int tmpl, int tpgron, const int32_t atx[2],
                                       const int32_t aty[2]) {
    int w = bm->w, h = bm->h;
    if (w <= 0 || h <= 0 || !bm->data) return A_OK;
    uint32_t tpgr_cx = tmpl == 0 ? 0x0010u : 0x0008u;
    int ltp = 0;

    memset(bm->data, 0, (size_t)bm->stride * (size_t)h);

    for (int y = 0; y < h; y++) {
        if (tpgron) ltp ^= mq_decode(mq, &stats[tpgr_cx]);
        int ry = (int)((int64_t)y - ref_dy);
        for (int x = 0; x < w; x++) {
            if (mq_agotado(mq)) return A_ERR_FORMATO;
            int rx = (int)((int64_t)x - ref_dx);
            if (ltp) {
                int c = bm_get(ref, rx, ry);
                int same = 1;
                for (int dy = -1; dy <= 1 && same; dy++) {
                    for (int dx = -1; dx <= 1; dx++) {
                        if (bm_get(ref, rx + dx, ry + dy) != c) {
                            same = 0;
                            break;
                        }
                    }
                }
                if (same) {
                    if (c) bm_set(bm, x, y, 1);
                    continue;
                }
            }
            uint32_t cx;
            if (tmpl == 0) {
                cx = ((uint32_t)bm_get(bm, x + atx[0], y + aty[0]) << 12) |
                     ((uint32_t)bm_get(bm, x, y - 1) << 11) |
                     ((uint32_t)bm_get(bm, x + 1, y - 1) << 10) |
                     ((uint32_t)bm_get(bm, x - 1, y) << 9) |
                     ((uint32_t)bm_get(ref, rx + atx[1], ry + aty[1]) << 8) |
                     ((uint32_t)bm_get(ref, rx, ry - 1) << 7) |
                     ((uint32_t)bm_get(ref, rx + 1, ry - 1) << 6) |
                     ((uint32_t)bm_get(ref, rx - 1, ry) << 5) |
                     ((uint32_t)bm_get(ref, rx, ry) << 4) |
                     ((uint32_t)bm_get(ref, rx + 1, ry) << 3) |
                     ((uint32_t)bm_get(ref, rx - 1, ry + 1) << 2) |
                     ((uint32_t)bm_get(ref, rx, ry + 1) << 1) |
                     (uint32_t)bm_get(ref, rx + 1, ry + 1);
            } else {
                cx = ((uint32_t)bm_get(bm, x - 1, y - 1) << 9) |
                     ((uint32_t)bm_get(bm, x, y - 1) << 8) |
                     ((uint32_t)bm_get(bm, x + 1, y - 1) << 7) |
                     ((uint32_t)bm_get(bm, x - 1, y) << 6) |
                     ((uint32_t)bm_get(ref, rx, ry - 1) << 5) |
                     ((uint32_t)bm_get(ref, rx - 1, ry) << 4) |
                     ((uint32_t)bm_get(ref, rx, ry) << 3) |
                     ((uint32_t)bm_get(ref, rx + 1, ry) << 2) |
                     ((uint32_t)bm_get(ref, rx, ry + 1) << 1) |
                     (uint32_t)bm_get(ref, rx + 1, ry + 1);
            }
            if (mq_decode(mq, &stats[cx])) bm_set(bm, x, y, 1);
        }
    }
    bm_clear_pad(bm);
    return A_OK;
}

// ================================================================
// Segmentos almacenados
// ================================================================

typedef enum {
    JB2_SEG_NONE = 0,
    JB2_SEG_SYMDICT,
    JB2_SEG_PATDICT,
    JB2_SEG_BITMAP,
    JB2_SEG_TABLE,
} JbSegKind;

typedef struct {
    JbBitmap **syms;
    size_t n;
    uint8_t *gb_stats;
    size_t gb_len;
    uint8_t *gr_stats;
    size_t gr_len;
} JbSymDict;

typedef struct {
    JbBitmap **pats;
    size_t n;
    int pw, ph;
} JbPatDict;

typedef struct JbSegment {
    uint32_t num;
    JbSegKind kind;
    union {
        JbSymDict sym;
        JbPatDict pat;
        JbBitmap *bm;
        HuffTable tab;
    } u;
} JbSegment;

static JbSegment *seg_find(JbCtx *ctx, uint32_t num) {
    for (size_t i = ctx->n_segs; i > 0; i--) {
        if (ctx->segs[i - 1].num == num) return &ctx->segs[i - 1];
    }
    return NULL;
}

static JbSegment *seg_add(JbCtx *ctx, uint32_t num, JbSegKind kind) {
    if (ctx->n_segs >= JBIG2_MAX_SEGMENTS) return NULL;
    if (ctx->n_segs == ctx->cap_segs) {
        size_t nc = ctx->cap_segs ? ctx->cap_segs * 2 : 32;
        if (nc > JBIG2_MAX_SEGMENTS) nc = JBIG2_MAX_SEGMENTS;
        JbSegment *p = a_realloc(ctx->segs, nc * sizeof *p);
        if (!p) return NULL;
        ctx->segs = p;
        ctx->cap_segs = nc;
    }
    JbSegment *s = &ctx->segs[ctx->n_segs++];
    memset(s, 0, sizeof *s);
    s->num = num;
    s->kind = kind;
    return s;
}

static void ctx_free(JbCtx *ctx) {
    for (size_t i = 0; i < ctx->n_segs; i++) {
        JbSegment *s = &ctx->segs[i];
        switch (s->kind) {
        case JB2_SEG_SYMDICT:
            for (size_t k = 0; k < s->u.sym.n; k++) bm_unref(ctx, s->u.sym.syms[k]);
            free(s->u.sym.syms);
            free(s->u.sym.gb_stats);
            free(s->u.sym.gr_stats);
            break;
        case JB2_SEG_PATDICT:
            for (size_t k = 0; k < s->u.pat.n; k++) bm_unref(ctx, s->u.pat.pats[k]);
            free(s->u.pat.pats);
            break;
        case JB2_SEG_BITMAP:
            bm_unref(ctx, s->u.bm);
            break;
        case JB2_SEG_TABLE:
            huff_free(&s->u.tab);
            break;
        default:
            break;
        }
    }
    free(ctx->segs);
    bm_unref(ctx, ctx->pagina);
    memset(ctx, 0, sizeof *ctx);
}

// ================================================================
// Text Region (T.88 6.4) — usado por segmentos 4/6/7 y agregación SD
// ================================================================

typedef struct {
    int huff;
    int refine;
    int log_strips;
    int ref_corner;
    int transposed;
    int comb_op;
    int def_pixel;
    int ds_offset;
    int rtemplate;
    int32_t ratx[2], raty[2];
    uint32_t num_instances;
    JbBitmap **syms;
    size_t n_syms;
    int sym_codelen;
    const HuffTable *huff_fs, *huff_ds, *huff_dt;
    const HuffTable *huff_rdw, *huff_rdh, *huff_rdx, *huff_rdy, *huff_rsize;
    const HuffTable *huff_sym;
    MqDec *mq;
    uint8_t *iadt, *iafs, *iads, *iait, *iaid, *iari, *iardw, *iardh, *iardx, *iardy;
    uint8_t *gr_stats;
} TextParams;

static int text_int(const TextParams *p, BitReader *br, const HuffTable *ht, uint8_t *ia, int64_t *out) {
    if (p->huff) return huff_decode(ht, br, out);
    return mq_ia_int(p->mq, ia, out);
}

static AEstado decode_text_region(JbCtx *ctx, const TextParams *p, BitReader *br, JbBitmap *bm) {
    if (bm->w <= 0 || bm->h <= 0 || !bm->data) return A_OK;
    if (p->n_syms == 0 && p->num_instances > 0) return A_ERR_FORMATO;
    memset(bm->data, p->def_pixel ? 0xFF : 0x00, (size_t)bm->stride * (size_t)bm->h);

    int strips = 1 << p->log_strips;
    int64_t stript = 0;
    int r = text_int(p, br, p->huff_dt, p->iadt, &stript);
    if (r <= 0) return A_ERR_FORMATO;
    stript = -stript * strips;

    int64_t firsts = 0;
    uint32_t ninst = 0;
    AEstado err = A_OK;

    while (ninst < p->num_instances) {
        if (p->huff ? br->eof : mq_agotado(p->mq)) return A_ERR_FORMATO;
        int64_t dt = 0;
        r = text_int(p, br, p->huff_dt, p->iadt, &dt);
        if (r <= 0) return A_ERR_FORMATO;
        stript += dt * strips;

        int64_t curs = 0;
        int first = 1;
        for (;;) {
            if (p->huff ? br->eof : mq_agotado(p->mq)) return A_ERR_FORMATO;
            if (first) {
                int64_t dfs = 0;
                r = text_int(p, br, p->huff_fs, p->iafs, &dfs);
                if (r <= 0) return A_ERR_FORMATO;
                firsts += dfs;
                curs = firsts;
                first = 0;
            } else {
                int64_t ids = 0;
                r = text_int(p, br, p->huff_ds, p->iads, &ids);
                if (r < 0) return A_ERR_FORMATO;
                if (r == 0) break;  // fin de franja (OOB)
                curs += ids + p->ds_offset;
            }
            if (ninst >= p->num_instances) return A_ERR_FORMATO;

            int64_t curt = 0;
            if (strips > 1) {
                if (p->huff) curt = (int64_t)br_read_bits(br, p->log_strips);
                else if (mq_ia_int(p->mq, p->iait, &curt) <= 0) return A_ERR_FORMATO;
            }
            int64_t ti = stript + curt;

            uint32_t symid = 0;
            if (p->huff) {
                int64_t sid = 0;
                if (huff_decode(p->huff_sym, br, &sid) <= 0 || sid < 0 || (uint64_t)sid >= p->n_syms)
                    return A_ERR_FORMATO;
                symid = (uint32_t)sid;
            } else {
                symid = mq_iaid(p->mq, p->iaid, p->sym_codelen);
                if (symid >= p->n_syms) return A_ERR_FORMATO;
            }
            JbBitmap *I = p->syms[symid];
            if (!I) return A_ERR_FORMATO;

            int ri = 0;
            if (p->refine) {
                if (p->huff) ri = (int)br_read_bits(br, 1);
                else {
                    int64_t riv = 0;
                    if (mq_ia_int(p->mq, p->iari, &riv) <= 0) return A_ERR_FORMATO;
                    ri = (riv != 0);
                }
            }

            JbBitmap *IB = I;
            JbBitmap *refined = NULL;
            if (ri) {
                int64_t rdw = 0, rdh = 0, rdx = 0, rdy = 0;
                if (text_int(p, br, p->huff_rdw, p->iardw, &rdw) <= 0 ||
                    text_int(p, br, p->huff_rdh, p->iardh, &rdh) <= 0 ||
                    text_int(p, br, p->huff_rdx, p->iardx, &rdx) <= 0 ||
                    text_int(p, br, p->huff_rdy, p->iardy, &rdy) <= 0)
                    return A_ERR_FORMATO;
                int64_t wo = (int64_t)I->w + rdw;
                int64_t ho = (int64_t)I->h + rdh;
                if (wo < 0 || ho < 0 || wo > JBIG2_MAX_DIM || ho > JBIG2_MAX_DIM) return A_ERR_LIMITE;
                refined = bm_new(ctx, (int)wo, (int)ho, 0, &err);
                if (!refined) return err;
                int64_t ref_dx = div_piso(rdw, 2) + rdx;
                int64_t ref_dy = div_piso(rdh, 2) + rdy;
                if (p->huff) {
                    int64_t rsize = 0;
                    if (huff_decode(p->huff_rsize, br, &rsize) <= 0 || rsize < 0) {
                        bm_unref(ctx, refined);
                        return A_ERR_FORMATO;
                    }
                    br_align(br);
                    size_t bp = br_bytepos(br);
                    if ((uint64_t)rsize > br->len - bp) {
                        bm_unref(ctx, refined);
                        return A_ERR_FORMATO;
                    }
                    MqDec rmq;
                    mq_init(&rmq, br->data + bp, (size_t)rsize);
                    err = decode_refinement_arith(&rmq, p->gr_stats, refined, I,
                                                  ref_dx, ref_dy, p->rtemplate, 0,
                                                  p->ratx, p->raty);
                    br->bitpos = (bp + (size_t)rsize) * 8u;
                } else {
                    err = decode_refinement_arith(p->mq, p->gr_stats, refined, I,
                                                  ref_dx, ref_dy, p->rtemplate, 0,
                                                  p->ratx, p->raty);
                }
                if (err != A_OK) {
                    bm_unref(ctx, refined);
                    return err;
                }
                IB = refined;
            }

            // Colocación según T.88 6.4.5 pasos 3.c.vi..xi.
            int64_t wi = IB->w, hi = IB->h;
            int64_t px = 0, py = 0;
            if (!p->transposed) {
                px = curs;
                py = (p->ref_corner == JB2_CORNER_BL || p->ref_corner == JB2_CORNER_BR)
                         ? ti - (hi - 1)
                         : ti;
                curs += wi - 1;
            } else {
                px = (p->ref_corner == JB2_CORNER_TR || p->ref_corner == JB2_CORNER_BR)
                         ? ti - (wi - 1)
                         : ti;
                py = curs;
                curs += hi - 1;
            }
            bm_composite(bm, IB, px, py, p->comb_op);
            bm_unref(ctx, refined);
            ninst++;
        }
    }
    bm_clear_pad(bm);
    return A_OK;
}

// ================================================================
// Decodificadores por tipo de segmento
// ================================================================

static AEstado parse_symdict(JbCtx *ctx, uint32_t seg_num, const uint32_t *refs,
                             uint32_t nrefs, const uint8_t *data, size_t len) {
    if (len < 2) return A_ERR_FORMATO;
    size_t pos = 0;
    uint16_t flags = u16be(data);
    pos += 2;

    int sd_huff = flags & 1;
    int sd_refagg = (flags >> 1) & 1;
    int sd_huff_dh = (flags >> 2) & 3;
    int sd_huff_dw = (flags >> 4) & 3;
    int sd_huff_bmsize = (flags >> 6) & 1;
    int sd_huff_agginst = (flags >> 7) & 1;
    int ctx_used = (flags >> 8) & 1;
    int ctx_retained = (flags >> 9) & 1;
    int sd_tmpl = (flags >> 10) & 3;
    int sd_rtmpl = (flags >> 12) & 1;

    int32_t atx[4] = {0}, aty[4] = {0};
    if (!sd_huff) {
        int n_at = sd_tmpl == 0 ? 4 : 1;
        if (pos + (size_t)n_at * 2u > len) return A_ERR_FORMATO;
        for (int i = 0; i < n_at; i++) {
            atx[i] = i8_sign(data[pos++]);
            aty[i] = i8_sign(data[pos++]);
        }
    }
    int32_t ratx[2] = {0}, raty[2] = {0};
    if (sd_refagg && !sd_rtmpl) {
        if (pos + 4 > len) return A_ERR_FORMATO;
        ratx[0] = i8_sign(data[pos++]);
        raty[0] = i8_sign(data[pos++]);
        ratx[1] = i8_sign(data[pos++]);
        raty[1] = i8_sign(data[pos++]);
    }
    if (pos + 8 > len) return A_ERR_FORMATO;
    uint32_t num_ex = u32be(data + pos);
    uint32_t num_new = u32be(data + pos + 4);
    pos += 8;

    if (num_new > JBIG2_MAX_SYMBOLS || num_ex > JBIG2_MAX_SYMBOLS) return A_ERR_LIMITE;

    // Recoger símbolos importados y tablas personalizadas referidas.
    size_t n_in = 0;
    const JbSymDict *last_sd = NULL;
    const HuffTable *custom_tabs[4] = {0};
    size_t n_custom = 0;
    for (uint32_t i = 0; i < nrefs; i++) {
        JbSegment *rs = seg_find(ctx, refs[i]);
        if (!rs) continue;
        if (rs->kind == JB2_SEG_SYMDICT) {
            if (rs->u.sym.n > JBIG2_MAX_SYMBOLS - n_in) return A_ERR_LIMITE;
            n_in += rs->u.sym.n;
            last_sd = &rs->u.sym;
        } else if (rs->kind == JB2_SEG_TABLE && n_custom < 4) {
            custom_tabs[n_custom++] = &rs->u.tab;
        }
    }
    if (num_ex > n_in + num_new) return A_ERR_FORMATO;

    AEstado err = A_OK;
    HuffTable std_dh = {0}, std_dw = {0}, std_bmsize = {0}, std_agg = {0};
    HuffTable agg_fs = {0}, agg_ds = {0}, agg_dt = {0}, agg_rd = {0}, agg_b1 = {0};
    HuffTable agg_sym_tab = {0};
    const HuffTable *ht_dh = NULL, *ht_dw = NULL, *ht_bm = NULL, *ht_agg = NULL;
    size_t ci = 0;

    JbBitmap **all_syms = NULL;
    size_t total_syms = n_in + num_new;
    JbBitmap **ex_syms = NULL;
    uint32_t *hc_widths = NULL;
    uint8_t *gb_stats = NULL, *gr_stats = NULL;
    uint8_t *iadh = NULL, *iadw = NULL, *iaex = NULL, *iaai = NULL;
    uint8_t *iadt = NULL, *iafs = NULL, *iads = NULL, *iait = NULL;
    uint8_t *iari = NULL, *iardw = NULL, *iardh = NULL, *iardx = NULL, *iardy = NULL;
    uint8_t *iaid = NULL;
    int sym_codelen = ceil_log2_u32((uint32_t)total_syms);
    if (sd_huff && sd_refagg && sym_codelen < 1) sym_codelen = 1;

    size_t gb_len = gb_stats_size(sd_tmpl);
    size_t gr_len = gr_stats_size(sd_rtmpl);

    if (total_syms > 0) {
        all_syms = a_calloc(total_syms, sizeof *all_syms);
        if (!all_syms) { err = A_ERR_MEMORIA; goto fail; }
    }
    size_t si = 0;
    for (uint32_t i = 0; i < nrefs; i++) {
        JbSegment *rs = seg_find(ctx, refs[i]);
        if (!rs || rs->kind != JB2_SEG_SYMDICT) continue;
        for (size_t k = 0; k < rs->u.sym.n; k++) all_syms[si++] = bm_ref(rs->u.sym.syms[k]);
    }
    if (num_new > 0) {
        hc_widths = a_calloc(num_new, sizeof *hc_widths);
        if (!hc_widths) { err = A_ERR_MEMORIA; goto fail; }
    }

    if (sd_huff) {
        if (sd_huff_dh == 0) { if ((err = huff_std(&std_dh, 4)) != A_OK) goto fail; ht_dh = &std_dh; }
        else if (sd_huff_dh == 1) { if ((err = huff_std(&std_dh, 5)) != A_OK) goto fail; ht_dh = &std_dh; }
        else if (sd_huff_dh == 3 && ci < n_custom) ht_dh = custom_tabs[ci++];
        else { err = A_ERR_FORMATO; goto fail; }

        if (sd_huff_dw == 0) { if ((err = huff_std(&std_dw, 2)) != A_OK) goto fail; ht_dw = &std_dw; }
        else if (sd_huff_dw == 1) { if ((err = huff_std(&std_dw, 3)) != A_OK) goto fail; ht_dw = &std_dw; }
        else if (sd_huff_dw == 3 && ci < n_custom) ht_dw = custom_tabs[ci++];
        else { err = A_ERR_FORMATO; goto fail; }

        if (sd_huff_bmsize == 0) { if ((err = huff_std(&std_bmsize, 1)) != A_OK) goto fail; ht_bm = &std_bmsize; }
        else if (ci < n_custom) ht_bm = custom_tabs[ci++];
        else { err = A_ERR_FORMATO; goto fail; }

        if (sd_refagg) {
            if (sd_huff_agginst == 0) { if ((err = huff_std(&std_agg, 1)) != A_OK) goto fail; ht_agg = &std_agg; }
            else if (ci < n_custom) ht_agg = custom_tabs[ci++];
            else { err = A_ERR_FORMATO; goto fail; }
            if ((err = huff_std(&agg_fs, 6)) != A_OK ||
                (err = huff_std(&agg_ds, 8)) != A_OK ||
                (err = huff_std(&agg_dt, 11)) != A_OK ||
                (err = huff_std(&agg_rd, 15)) != A_OK ||
                (err = huff_std(&agg_b1, 1)) != A_OK) goto fail;
        } else {
            if ((err = huff_std(&agg_b1, 1)) != A_OK) goto fail;
        }
    }

    if (!sd_huff || sd_refagg) {
        gb_stats = a_calloc(gb_len ? gb_len : 1, 1);
        gr_stats = a_calloc(gr_len ? gr_len : 1, 1);
        if (!gb_stats || !gr_stats) { err = A_ERR_MEMORIA; goto fail; }
        if (ctx_used && last_sd) {
            if (last_sd->gb_stats && last_sd->gb_len == gb_len) memcpy(gb_stats, last_sd->gb_stats, gb_len);
            if (last_sd->gr_stats && last_sd->gr_len == gr_len) memcpy(gr_stats, last_sd->gr_stats, gr_len);
        }
    }
    if (!sd_huff) {
        iadh = a_calloc(512, 1);
        iadw = a_calloc(512, 1);
        iaex = a_calloc(512, 1);
        if (!iadh || !iadw || !iaex) { err = A_ERR_MEMORIA; goto fail; }
    }
    if (sd_refagg) {
        iaai = a_calloc(512, 1);
        iadt = a_calloc(512, 1);
        iafs = a_calloc(512, 1);
        iads = a_calloc(512, 1);
        iait = a_calloc(512, 1);
        iari = a_calloc(512, 1);
        iardw = a_calloc(512, 1);
        iardh = a_calloc(512, 1);
        iardx = a_calloc(512, 1);
        iardy = a_calloc(512, 1);
        if (sym_codelen > 20) { err = A_ERR_LIMITE; goto fail; }
        iaid = a_calloc((size_t)1u << sym_codelen, 1);
        if (!iaai || !iadt || !iafs || !iads || !iait || !iari || !iardw || !iardh || !iardx || !iardy || !iaid) {
            err = A_ERR_MEMORIA;
            goto fail;
        }
    }

    MqDec mq;
    BitReader br;
    mq_init(&mq, data + pos, len - pos);
    br_init(&br, data + pos, len - pos);

    uint32_t decoded = 0;
    int64_t hcheight = 0;
    while (decoded < num_new) {
        if (sd_huff ? br.eof : mq_agotado(&mq)) { err = A_ERR_FORMATO; goto fail; }
        int64_t hcdh = 0;
        int r = sd_huff ? huff_decode(ht_dh, &br, &hcdh) : mq_ia_int(&mq, iadh, &hcdh);
        if (r <= 0) { err = A_ERR_FORMATO; goto fail; }
        hcheight += hcdh;
        if (hcheight < 0 || hcheight > JBIG2_MAX_DIM) { err = A_ERR_LIMITE; goto fail; }

        int64_t symw = 0, totw = 0;
        uint32_t hcfirst = decoded;
        for (;;) {
            if (sd_huff ? br.eof : mq_agotado(&mq)) { err = A_ERR_FORMATO; goto fail; }
            int64_t dw = 0;
            r = sd_huff ? huff_decode(ht_dw, &br, &dw) : mq_ia_int(&mq, iadw, &dw);
            if (r < 0) { err = A_ERR_FORMATO; goto fail; }
            if (r == 0) break;  // OOB: fin de clase de altura
            if (decoded >= num_new) { err = A_ERR_FORMATO; goto fail; }
            symw += dw;
            if (symw < 0 || symw > JBIG2_MAX_DIM) { err = A_ERR_LIMITE; goto fail; }
            totw += symw;
            if (totw < 0 || (uint64_t)totw > JBIG2_MAX_BYTES) { err = A_ERR_LIMITE; goto fail; }

            if (!sd_huff || sd_refagg) {
                JbBitmap *sym = bm_new(ctx, (int)symw, (int)hcheight, 0, &err);
                if (!sym) goto fail;
                if (!sd_refagg) {
                    err = decode_generic_arith(&mq, gb_stats, sym, sd_tmpl, 0, atx, aty, NULL);
                    if (err != A_OK) { bm_unref(ctx, sym); goto fail; }
                } else {
                    int64_t refn = 0;
                    r = sd_huff ? huff_decode(ht_agg, &br, &refn) : mq_ia_int(&mq, iaai, &refn);
                    if (r <= 0 || refn <= 0 || (uint64_t)refn > JBIG2_MAX_INSTANCES) {
                        bm_unref(ctx, sym);
                        err = A_ERR_FORMATO;
                        goto fail;
                    }
                    if (refn == 1) {
                        uint32_t id;
                        int64_t rdx = 0, rdy = 0;
                        if (sd_huff) {
                            id = br_read_bits(&br, sym_codelen);
                            if (br.eof || huff_decode(&agg_rd, &br, &rdx) <= 0 || huff_decode(&agg_rd, &br, &rdy) <= 0) {
                                bm_unref(ctx, sym);
                                err = A_ERR_FORMATO;
                                goto fail;
                            }
                        } else {
                            id = mq_iaid(&mq, iaid, sym_codelen);
                            if (mq_ia_int(&mq, iardx, &rdx) <= 0 || mq_ia_int(&mq, iardy, &rdy) <= 0) {
                                bm_unref(ctx, sym);
                                err = A_ERR_FORMATO;
                                goto fail;
                            }
                        }
                        if (id >= n_in + decoded || !all_syms[id]) {
                            bm_unref(ctx, sym);
                            err = A_ERR_FORMATO;
                            goto fail;
                        }
                        if (sd_huff) {
                            int64_t bmsize = 0;
                            if (huff_decode(ht_bm, &br, &bmsize) <= 0 || bmsize < 0) {
                                bm_unref(ctx, sym);
                                err = A_ERR_FORMATO;
                                goto fail;
                            }
                            br_align(&br);
                            size_t bp = br_bytepos(&br);
                            if ((uint64_t)bmsize > br.len - bp) {
                                bm_unref(ctx, sym);
                                err = A_ERR_FORMATO;
                                goto fail;
                            }
                            MqDec rmq;
                            mq_init(&rmq, br.data + bp, (size_t)bmsize);
                            err = decode_refinement_arith(&rmq, gr_stats, sym, all_syms[id],
                                                          rdx, rdy, sd_rtmpl, 0, ratx, raty);
                            br.bitpos = (bp + (size_t)bmsize) * 8u;
                        } else {
                            err = decode_refinement_arith(&mq, gr_stats, sym, all_syms[id],
                                                          rdx, rdy, sd_rtmpl, 0, ratx, raty);
                        }
                        if (err != A_OK) { bm_unref(ctx, sym); goto fail; }
                    } else {
                        // Agregación (refn > 1): región de texto con refinamiento.
                        if (sd_huff && !agg_sym_tab.lines) {
                            HuffLine *sl = a_malloc(total_syms * sizeof *sl);
                            if (!sl) { bm_unref(ctx, sym); err = A_ERR_MEMORIA; goto fail; }
                            for (size_t k = 0; k < total_syms; k++)
                                sl[k] = (HuffLine){(int64_t)k, (uint8_t)sym_codelen, 0, 0, 0};
                            err = huff_build(&agg_sym_tab, sl, total_syms, 0);
                            free(sl);
                            if (err != A_OK) { bm_unref(ctx, sym); goto fail; }
                        }
                        TextParams tp = {0};
                        tp.huff = sd_huff;
                        tp.refine = 1;
                        tp.log_strips = 0;
                        tp.ref_corner = JB2_CORNER_TL;
                        tp.transposed = 0;
                        tp.comb_op = JB2_OP_OR;
                        tp.def_pixel = 0;
                        tp.ds_offset = 0;
                        tp.rtemplate = sd_rtmpl;
                        tp.ratx[0] = ratx[0]; tp.raty[0] = raty[0];
                        tp.ratx[1] = ratx[1]; tp.raty[1] = raty[1];
                        tp.num_instances = (uint32_t)refn;
                        tp.syms = all_syms;
                        tp.n_syms = n_in + decoded;
                        tp.sym_codelen = sym_codelen;
                        tp.huff_fs = &agg_fs; tp.huff_ds = &agg_ds; tp.huff_dt = &agg_dt;
                        tp.huff_rdw = &agg_rd; tp.huff_rdh = &agg_rd;
                        tp.huff_rdx = &agg_rd; tp.huff_rdy = &agg_rd;
                        tp.huff_rsize = &agg_b1;
                        tp.huff_sym = &agg_sym_tab;
                        tp.mq = &mq;
                        tp.iadt = iadt; tp.iafs = iafs; tp.iads = iads; tp.iait = iait;
                        tp.iaid = iaid; tp.iari = iari; tp.iardw = iardw; tp.iardh = iardh;
                        tp.iardx = iardx; tp.iardy = iardy;
                        tp.gr_stats = gr_stats;
                        err = decode_text_region(ctx, &tp, &br, sym);
                        if (err != A_OK) { bm_unref(ctx, sym); goto fail; }
                    }
                }
                all_syms[n_in + decoded] = sym;
            } else {
                hc_widths[decoded] = (uint32_t)symw;
            }
            decoded++;
        }

        if (sd_huff && !sd_refagg) {
            int64_t bmsize = 0;
            if (huff_decode(ht_bm, &br, &bmsize) <= 0 || bmsize < 0) { err = A_ERR_FORMATO; goto fail; }
            br_align(&br);
            size_t bp = br_bytepos(&br);
            uint32_t count = decoded - hcfirst;
            if (totw == 0 || hcheight == 0 || count == 0) {
                for (uint32_t k = 0; k < count; k++) {
                    all_syms[n_in + hcfirst + k] = bm_new(ctx, (int)hc_widths[hcfirst + k], (int)hcheight, 0, &err);
                    if (!all_syms[n_in + hcfirst + k]) goto fail;
                }
                if ((uint64_t)bmsize > br.len - bp) { err = A_ERR_FORMATO; goto fail; }
                br.bitpos = (bp + (size_t)bmsize) * 8u;
            } else if (totw <= (int64_t)JBIG2_MAX_BYTES) {
                // Bitmap colectivo interno de diccionario de símbolos Huffman:
                // puede superar 32768 px de ancho cuando agrupa muchos símbolos,
                // siempre acotado por JBIG2_MAX_BYTES (64 MiB) y ref <= 1<<22.
                if (totw > (1 << 22)) { err = A_ERR_LIMITE; goto fail; }
                JbBitmap *coll = bm_new_dim(ctx, (int)totw, (int)hcheight, 1 << 22, 0, &err);
                if (!coll) goto fail;
                if (bmsize == 0) {
                    size_t need = (size_t)coll->stride * (size_t)coll->h;
                    if (need > br.len - bp) { bm_unref(ctx, coll); err = A_ERR_FORMATO; goto fail; }
                    memcpy(coll->data, br.data + bp, need);
                    br.bitpos = (bp + need) * 8u;
                } else {
                    if ((uint64_t)bmsize > br.len - bp) { bm_unref(ctx, coll); err = A_ERR_FORMATO; goto fail; }
                    err = decode_mmr(br.data + bp, (size_t)bmsize, coll, NULL);
                    br.bitpos = (bp + (size_t)bmsize) * 8u;
                    if (err != A_OK) { bm_unref(ctx, coll); goto fail; }
                }
                int xoff = 0;
                for (uint32_t k = 0; k < count; k++) {
                    int sw = (int)hc_widths[hcfirst + k];
                    JbBitmap *sym = bm_slice(ctx, coll, xoff, sw, (int)hcheight, &err);
                    if (!sym) { bm_unref(ctx, coll); goto fail; }
                    all_syms[n_in + hcfirst + k] = sym;
                    xoff += sw;
                }
                bm_unref(ctx, coll);
            } else {
                err = A_ERR_LIMITE;
                goto fail;
            }
        }
    }

    // Exportación (T.88 6.5.10).
    if (num_ex > 0) {
        ex_syms = a_calloc(num_ex, sizeof *ex_syms);
        if (!ex_syms) { err = A_ERR_MEMORIA; goto fail; }
    }
    size_t ex_idx = 0, n_exported = 0;
    size_t ex_iter = 0, ex_max = total_syms * 2u + 4u;
    int ex_flag = 0;
    while (ex_idx < total_syms) {
        if (++ex_iter > ex_max) { err = A_ERR_FORMATO; goto fail; }
        if (sd_huff ? br.eof : mq_agotado(&mq)) { err = A_ERR_FORMATO; goto fail; }
        int64_t run = 0;
        int r = sd_huff ? huff_decode(&agg_b1, &br, &run) : mq_ia_int(&mq, iaex, &run);
        if (r <= 0 || run < 0 || (uint64_t)run > total_syms - ex_idx) { err = A_ERR_FORMATO; goto fail; }
        if (ex_flag) {
            if ((uint64_t)run > num_ex - n_exported) { err = A_ERR_FORMATO; goto fail; }
            for (int64_t k = 0; k < run; k++) ex_syms[n_exported++] = bm_ref(all_syms[ex_idx + (size_t)k]);
        }
        ex_idx += (size_t)run;
        ex_flag ^= 1;
    }
    if (n_exported != num_ex) { err = A_ERR_FORMATO; goto fail; }

    JbSegment *seg = seg_add(ctx, seg_num, JB2_SEG_SYMDICT);
    if (!seg) { err = A_ERR_LIMITE; goto fail; }
    seg->u.sym.syms = ex_syms;
    seg->u.sym.n = n_exported;
    ex_syms = NULL;
    if (ctx_retained && gb_stats && gr_stats) {
        seg->u.sym.gb_stats = gb_stats;
        seg->u.sym.gb_len = gb_len;
        seg->u.sym.gr_stats = gr_stats;
        seg->u.sym.gr_len = gr_len;
        gb_stats = NULL;
        gr_stats = NULL;
    }
    err = A_OK;

fail:
    if (all_syms) {
        for (size_t k = 0; k < total_syms; k++) bm_unref(ctx, all_syms[k]);
        free(all_syms);
    }
    if (ex_syms) {
        for (size_t k = 0; k < num_ex; k++) bm_unref(ctx, ex_syms[k]);
        free(ex_syms);
    }
    free(hc_widths);
    free(gb_stats); free(gr_stats);
    free(iadh); free(iadw); free(iaex); free(iaai);
    free(iadt); free(iafs); free(iads); free(iait);
    free(iari); free(iardw); free(iardh); free(iardx); free(iardy);
    free(iaid);
    huff_free(&std_dh); huff_free(&std_dw); huff_free(&std_bmsize); huff_free(&std_agg);
    huff_free(&agg_fs); huff_free(&agg_ds); huff_free(&agg_dt); huff_free(&agg_rd);
    huff_free(&agg_b1); huff_free(&agg_sym_tab);
    return err;
}

static AEstado parse_text_segment(JbCtx *ctx, uint32_t seg_num, int seg_type,
                                  const uint32_t *refs, uint32_t nrefs,
                                  const uint8_t *data, size_t len) {
    if (len < 19) return A_ERR_FORMATO;
    uint32_t rw = u32be(data);
    uint32_t rh = u32be(data + 4);
    int32_t rx = i32be(data + 8);
    int32_t ry = i32be(data + 12);
    int r_comb = data[16] & 7;
    if (r_comb > 4) return A_ERR_FORMATO;
    if (rw > JBIG2_MAX_DIM || rh > JBIG2_MAX_DIM) return A_ERR_LIMITE;

    uint16_t flags = u16be(data + 17);
    size_t pos = 19;
    TextParams tp = {0};
    tp.huff = flags & 1;
    tp.refine = (flags >> 1) & 1;
    tp.log_strips = (flags >> 2) & 3;
    tp.ref_corner = (flags >> 4) & 3;
    tp.transposed = (flags >> 6) & 1;
    tp.comb_op = (flags >> 7) & 3;
    if (tp.comb_op > 4) return A_ERR_FORMATO;
    tp.def_pixel = (flags >> 9) & 1;
    int dso = (flags >> 10) & 0x1F;
    tp.ds_offset = dso >= 16 ? dso - 32 : dso;
    tp.rtemplate = (flags >> 15) & 1;

    uint16_t hflags = 0;
    if (tp.huff) {
        if (pos + 2 > len) return A_ERR_FORMATO;
        hflags = u16be(data + pos);
        pos += 2;
    }
    if (tp.refine && !tp.rtemplate) {
        if (pos + 4 > len) return A_ERR_FORMATO;
        tp.ratx[0] = i8_sign(data[pos++]);
        tp.raty[0] = i8_sign(data[pos++]);
        tp.ratx[1] = i8_sign(data[pos++]);
        tp.raty[1] = i8_sign(data[pos++]);
    }
    if (pos + 4 > len) return A_ERR_FORMATO;
    tp.num_instances = u32be(data + pos);
    pos += 4;
    if (tp.num_instances > JBIG2_MAX_INSTANCES) return A_ERR_LIMITE;

    // Recoger símbolos y tablas personalizadas.
    size_t n_syms = 0;
    const HuffTable *custom_tabs[8] = {0};
    size_t n_custom = 0;
    for (uint32_t i = 0; i < nrefs; i++) {
        JbSegment *rs = seg_find(ctx, refs[i]);
        if (!rs) continue;
        if (rs->kind == JB2_SEG_SYMDICT) {
            if (rs->u.sym.n > JBIG2_MAX_SYMBOLS - n_syms) return A_ERR_LIMITE;
            n_syms += rs->u.sym.n;
        } else if (rs->kind == JB2_SEG_TABLE && n_custom < 8) {
            custom_tabs[n_custom++] = &rs->u.tab;
        }
    }

    AEstado err = A_OK;
    JbBitmap **syms = NULL;
    JbBitmap *bm = NULL;
    HuffTable h_fs = {0}, h_ds = {0}, h_dt = {0}, h_rdw = {0}, h_rdh = {0}, h_rdx = {0}, h_rdy = {0}, h_rsize = {0};
    HuffTable h_run = {0}, h_sym = {0};
    uint8_t *gr_stats = NULL;
    uint8_t *iadt = NULL, *iafs = NULL, *iads = NULL, *iait = NULL, *iaid = NULL;
    uint8_t *iari = NULL, *iardw = NULL, *iardh = NULL, *iardx = NULL, *iardy = NULL;

    if (n_syms > 0) {
        syms = a_malloc(n_syms * sizeof *syms);
        if (!syms) { err = A_ERR_MEMORIA; goto fail; }
        size_t si = 0;
        for (uint32_t i = 0; i < nrefs; i++) {
            JbSegment *rs = seg_find(ctx, refs[i]);
            if (!rs || rs->kind != JB2_SEG_SYMDICT) continue;
            for (size_t k = 0; k < rs->u.sym.n; k++) syms[si++] = rs->u.sym.syms[k];
        }
    }
    tp.syms = syms;
    tp.n_syms = n_syms;
    tp.sym_codelen = ceil_log2_u32((uint32_t)n_syms);

    BitReader br;
    MqDec mq;
    br_init(&br, data + pos, len - pos);
    mq_init(&mq, data + pos, len - pos);
    tp.mq = &mq;

    if (tp.huff) {
        size_t ci = 0;
        int sel_fs = hflags & 3;
        int sel_ds = (hflags >> 2) & 3;
        int sel_dt = (hflags >> 4) & 3;
        int sel_rdw = (hflags >> 6) & 3;
        int sel_rdh = (hflags >> 8) & 3;
        int sel_rdx = (hflags >> 10) & 3;
        int sel_rdy = (hflags >> 12) & 3;
        int sel_rsz = (hflags >> 14) & 1;

        if (sel_fs == 0) { if ((err = huff_std(&h_fs, 6)) != A_OK) goto fail; tp.huff_fs = &h_fs; }
        else if (sel_fs == 1) { if ((err = huff_std(&h_fs, 7)) != A_OK) goto fail; tp.huff_fs = &h_fs; }
        else if (sel_fs == 3 && ci < n_custom) tp.huff_fs = custom_tabs[ci++];
        else { err = A_ERR_FORMATO; goto fail; }

        if (sel_ds == 0) { if ((err = huff_std(&h_ds, 8)) != A_OK) goto fail; tp.huff_ds = &h_ds; }
        else if (sel_ds == 1) { if ((err = huff_std(&h_ds, 9)) != A_OK) goto fail; tp.huff_ds = &h_ds; }
        else if (sel_ds == 2) { if ((err = huff_std(&h_ds, 10)) != A_OK) goto fail; tp.huff_ds = &h_ds; }
        else if (sel_ds == 3 && ci < n_custom) tp.huff_ds = custom_tabs[ci++];
        else { err = A_ERR_FORMATO; goto fail; }

        if (sel_dt == 0) { if ((err = huff_std(&h_dt, 11)) != A_OK) goto fail; tp.huff_dt = &h_dt; }
        else if (sel_dt == 1) { if ((err = huff_std(&h_dt, 12)) != A_OK) goto fail; tp.huff_dt = &h_dt; }
        else if (sel_dt == 2) { if ((err = huff_std(&h_dt, 13)) != A_OK) goto fail; tp.huff_dt = &h_dt; }
        else if (sel_dt == 3 && ci < n_custom) tp.huff_dt = custom_tabs[ci++];
        else { err = A_ERR_FORMATO; goto fail; }

        if (sel_rdw == 0) { if ((err = huff_std(&h_rdw, 14)) != A_OK) goto fail; tp.huff_rdw = &h_rdw; }
        else if (sel_rdw == 1) { if ((err = huff_std(&h_rdw, 15)) != A_OK) goto fail; tp.huff_rdw = &h_rdw; }
        else if (sel_rdw == 3 && ci < n_custom) tp.huff_rdw = custom_tabs[ci++];
        else { err = A_ERR_FORMATO; goto fail; }

        if (sel_rdh == 0) { if ((err = huff_std(&h_rdh, 14)) != A_OK) goto fail; tp.huff_rdh = &h_rdh; }
        else if (sel_rdh == 1) { if ((err = huff_std(&h_rdh, 15)) != A_OK) goto fail; tp.huff_rdh = &h_rdh; }
        else if (sel_rdh == 3 && ci < n_custom) tp.huff_rdh = custom_tabs[ci++];
        else { err = A_ERR_FORMATO; goto fail; }

        if (sel_rdx == 0) { if ((err = huff_std(&h_rdx, 14)) != A_OK) goto fail; tp.huff_rdx = &h_rdx; }
        else if (sel_rdx == 1) { if ((err = huff_std(&h_rdx, 15)) != A_OK) goto fail; tp.huff_rdx = &h_rdx; }
        else if (sel_rdx == 3 && ci < n_custom) tp.huff_rdx = custom_tabs[ci++];
        else { err = A_ERR_FORMATO; goto fail; }

        if (sel_rdy == 0) { if ((err = huff_std(&h_rdy, 14)) != A_OK) goto fail; tp.huff_rdy = &h_rdy; }
        else if (sel_rdy == 1) { if ((err = huff_std(&h_rdy, 15)) != A_OK) goto fail; tp.huff_rdy = &h_rdy; }
        else if (sel_rdy == 3 && ci < n_custom) tp.huff_rdy = custom_tabs[ci++];
        else { err = A_ERR_FORMATO; goto fail; }

        if (sel_rsz == 0) { if ((err = huff_std(&h_rsize, 1)) != A_OK) goto fail; tp.huff_rsize = &h_rsize; }
        else if (ci < n_custom) tp.huff_rsize = custom_tabs[ci++];
        else { err = A_ERR_FORMATO; goto fail; }

        // Tabla Huffman de IDs de símbolo (T.88 7.4.3.1.7).
        if (n_syms > 0) {
            HuffLine rcl[35];
            for (int i = 0; i < 35; i++) rcl[i] = (HuffLine){i, (uint8_t)br_read_bits(&br, 4), 0, 0, 0};
            if (br.eof) { err = A_ERR_FORMATO; goto fail; }
            if ((err = huff_build(&h_run, rcl, 35, 0)) != A_OK) goto fail;
            HuffLine *sl = a_calloc(n_syms, sizeof *sl);
            if (!sl) { err = A_ERR_MEMORIA; goto fail; }
            size_t idx = 0;
            uint8_t prev_len = 0;
            while (idx < n_syms) {
                int64_t code = 0;
                if (huff_decode(&h_run, &br, &code) <= 0) { free(sl); err = A_ERR_FORMATO; goto fail; }
                uint8_t val = 0;
                uint32_t rep = 1;
                if (code < 32) {
                    val = (uint8_t)code;
                    prev_len = val;
                } else if (code == 32) {
                    if (idx == 0) { free(sl); err = A_ERR_FORMATO; goto fail; }
                    val = prev_len;
                    rep = br_read_bits(&br, 2) + 3u;
                } else if (code == 33) {
                    val = 0;
                    rep = br_read_bits(&br, 3) + 3u;
                } else if (code == 34) {
                    val = 0;
                    rep = br_read_bits(&br, 7) + 11u;
                } else {
                    free(sl);
                    err = A_ERR_FORMATO;
                    goto fail;
                }
                if (br.eof) { free(sl); err = A_ERR_FORMATO; goto fail; }
                for (uint32_t k = 0; k < rep && idx < n_syms; k++, idx++)
                    sl[idx] = (HuffLine){(int64_t)idx, val, 0, 0, 0};
            }
            br_align(&br);
            err = huff_build(&h_sym, sl, n_syms, 0);
            free(sl);
            if (err != A_OK) goto fail;
            tp.huff_sym = &h_sym;
        }
    } else {
        if (tp.sym_codelen > 20) { err = A_ERR_LIMITE; goto fail; }
        iadt = a_calloc(512, 1);
        iafs = a_calloc(512, 1);
        iads = a_calloc(512, 1);
        iait = a_calloc(512, 1);
        iaid = a_calloc((size_t)1u << tp.sym_codelen, 1);
        if (!iadt || !iafs || !iads || !iait || !iaid) { err = A_ERR_MEMORIA; goto fail; }
        tp.iadt = iadt; tp.iafs = iafs; tp.iads = iads; tp.iait = iait; tp.iaid = iaid;
    }

    if (tp.refine) {
        gr_stats = a_calloc(gr_stats_size(tp.rtemplate), 1);
        if (!gr_stats) { err = A_ERR_MEMORIA; goto fail; }
        tp.gr_stats = gr_stats;
        if (!tp.huff) {
            iari = a_calloc(512, 1);
            iardw = a_calloc(512, 1);
            iardh = a_calloc(512, 1);
            iardx = a_calloc(512, 1);
            iardy = a_calloc(512, 1);
            if (!iari || !iardw || !iardh || !iardx || !iardy) { err = A_ERR_MEMORIA; goto fail; }
            tp.iari = iari; tp.iardw = iardw; tp.iardh = iardh; tp.iardx = iardx; tp.iardy = iardy;
        }
    }

    bm = bm_new(ctx, (int)rw, (int)rh, tp.def_pixel, &err);
    if (!bm) goto fail;
    err = decode_text_region(ctx, &tp, &br, bm);
    if (err != A_OK) goto fail;

    if (seg_type == 4) {
        JbSegment *seg = seg_add(ctx, seg_num, JB2_SEG_BITMAP);
        if (!seg) { err = A_ERR_LIMITE; goto fail; }
        seg->u.bm = bm;
        bm = NULL;
    } else {
        err = pagina_componer(ctx, bm, rx, ry, r_comb);
    }

fail:
    bm_unref(ctx, bm);
    free(syms);
    free(gr_stats);
    free(iadt); free(iafs); free(iads); free(iait); free(iaid);
    free(iari); free(iardw); free(iardh); free(iardx); free(iardy);
    huff_free(&h_fs); huff_free(&h_ds); huff_free(&h_dt);
    huff_free(&h_rdw); huff_free(&h_rdh); huff_free(&h_rdx); huff_free(&h_rdy);
    huff_free(&h_rsize); huff_free(&h_run); huff_free(&h_sym);
    return err;
}

static AEstado parse_patdict(JbCtx *ctx, uint32_t seg_num, const uint8_t *data, size_t len) {
    if (len < 7) return A_ERR_FORMATO;
    uint8_t flags = data[0];
    int mmr = flags & 1;
    int tmpl = (flags >> 1) & 3;
    int pw = data[1];
    int ph = data[2];
    uint32_t gray_max = u32be(data + 3);
    if (pw == 0 || ph == 0) return A_ERR_FORMATO;
    if (gray_max >= JBIG2_MAX_PATTERNS) return A_ERR_LIMITE;
    uint32_t npats = gray_max + 1u;
    uint64_t total_w = (uint64_t)npats * (uint64_t)pw;
    if (total_w > JBIG2_MAX_DIM) return A_ERR_LIMITE;

    AEstado err = A_OK;
    JbBitmap *coll = bm_new(ctx, (int)total_w, ph, 0, &err);
    if (!coll) return err;

    if (mmr) {
        err = decode_mmr(data + 7, len - 7, coll, NULL);
    } else {
        uint8_t *stats = a_calloc(gb_stats_size(tmpl), 1);
        if (!stats) { bm_unref(ctx, coll); return A_ERR_MEMORIA; }
        int32_t atx[4] = {-pw, -3, 2, -2};
        int32_t aty[4] = {0, -1, -2, -2};
        MqDec mq;
        mq_init(&mq, data + 7, len - 7);
        err = decode_generic_arith(&mq, stats, coll, tmpl, 0, atx, aty, NULL);
        free(stats);
    }
    if (err != A_OK) { bm_unref(ctx, coll); return err; }

    JbBitmap **pats = a_calloc(npats, sizeof *pats);
    if (!pats) { bm_unref(ctx, coll); return A_ERR_MEMORIA; }
    for (uint32_t i = 0; i < npats; i++) {
        pats[i] = bm_slice(ctx, coll, (int)(i * (uint32_t)pw), pw, ph, &err);
        if (!pats[i]) {
            for (uint32_t k = 0; k < i; k++) bm_unref(ctx, pats[k]);
            free(pats);
            bm_unref(ctx, coll);
            return err;
        }
    }
    bm_unref(ctx, coll);

    JbSegment *seg = seg_add(ctx, seg_num, JB2_SEG_PATDICT);
    if (!seg) {
        for (uint32_t k = 0; k < npats; k++) bm_unref(ctx, pats[k]);
        free(pats);
        return A_ERR_LIMITE;
    }
    seg->u.pat.pats = pats;
    seg->u.pat.n = npats;
    seg->u.pat.pw = pw;
    seg->u.pat.ph = ph;
    return A_OK;
}

static AEstado parse_halftone(JbCtx *ctx, uint32_t seg_num, int seg_type,
                              const uint32_t *refs, uint32_t nrefs,
                              const uint8_t *data, size_t len) {
    if (len < 38) return A_ERR_FORMATO;
    uint32_t rw = u32be(data);
    uint32_t rh = u32be(data + 4);
    int32_t rx = i32be(data + 8);
    int32_t ry = i32be(data + 12);
    int r_comb = data[16] & 7;
    if (r_comb > 4) return A_ERR_FORMATO;
    if (rw > JBIG2_MAX_DIM || rh > JBIG2_MAX_DIM) return A_ERR_LIMITE;

    uint8_t hflags = data[17];
    int mmr = hflags & 1;
    int tmpl = (hflags >> 1) & 3;
    int enable_skip = (hflags >> 3) & 1;
    int hcomb = (hflags >> 4) & 7;
    if (hcomb > 4) return A_ERR_FORMATO;
    int def_pix = (hflags >> 7) & 1;

    uint32_t hgw = u32be(data + 18);
    uint32_t hgh = u32be(data + 22);
    int32_t hgx = i32be(data + 26);
    int32_t hgy = i32be(data + 30);
    int32_t hrx = i16_sign(u16be(data + 34));
    int32_t hry = i16_sign(u16be(data + 36));
    if (hgw > JBIG2_MAX_DIM || hgh > JBIG2_MAX_DIM) return A_ERR_LIMITE;

    const JbPatDict *pd = NULL;
    for (uint32_t i = 0; i < nrefs; i++) {
        JbSegment *rs = seg_find(ctx, refs[i]);
        if (rs && rs->kind == JB2_SEG_PATDICT) { pd = &rs->u.pat; break; }
    }
    if (!pd || pd->n == 0) return A_ERR_FORMATO;
    int bpp = ceil_log2_u32((uint32_t)pd->n);
    if (bpp < 1) bpp = 1;
    if (bpp > 16) return A_ERR_LIMITE;

    AEstado err = A_OK;
    JbBitmap *skip = NULL;
    JbBitmap **planes = a_calloc((size_t)bpp, sizeof *planes);
    JbBitmap *bm = NULL;
    uint8_t *stats = NULL;
    if (!planes) return A_ERR_MEMORIA;

    if (enable_skip && !mmr && hgw > 0 && hgh > 0) {
        skip = bm_new(ctx, (int)hgw, (int)hgh, 0, &err);
        if (!skip) goto fail;
        for (uint32_t mg = 0; mg < hgh; mg++) {
            for (uint32_t ng = 0; ng < hgw; ng++) {
                int64_t x = div_piso((int64_t)hgx + (int64_t)mg * hry + (int64_t)ng * hrx, 256);
                int64_t y = div_piso((int64_t)hgy + (int64_t)mg * hrx - (int64_t)ng * hry, 256);
                if (x + pd->pw <= 0 || x >= (int64_t)rw || y + pd->ph <= 0 || y >= (int64_t)rh)
                    bm_set(skip, (int)ng, (int)mg, 1);
            }
        }
    }

    size_t pos = 38;
    if (mmr) {
        for (int j = bpp - 1; j >= 0; j--) {
            planes[j] = bm_new(ctx, (int)hgw, (int)hgh, 0, &err);
            if (!planes[j]) goto fail;
            size_t consumed = 0;
            err = decode_mmr(data + pos, len - pos, planes[j], &consumed);
            if (err != A_OK) goto fail;
            if (consumed > len - pos) consumed = len - pos;
            pos += consumed;
        }
    } else {
        stats = a_calloc(gb_stats_size(tmpl), 1);
        if (!stats) { err = A_ERR_MEMORIA; goto fail; }
        int32_t atx[4] = {tmpl <= 1 ? 3 : 2, -3, 2, -2};
        int32_t aty[4] = {-1, -1, -2, -2};
        MqDec mq;
        mq_init(&mq, data + pos, len - pos);
        for (int j = bpp - 1; j >= 0; j--) {
            planes[j] = bm_new(ctx, (int)hgw, (int)hgh, 0, &err);
            if (!planes[j]) goto fail;
            err = decode_generic_arith(&mq, stats, planes[j], tmpl, 0, atx, aty, skip);
            if (err != A_OK) goto fail;
        }
    }

    // Conversión de código Gray: bitplano[j] ^= bitplano[j+1] (T.88 C.5).
    for (int j = bpp - 2; j >= 0; j--) {
        if (!planes[j]->data || !planes[j + 1]->data) continue;
        size_t nb = (size_t)planes[j]->stride * (size_t)planes[j]->h;
        for (size_t k = 0; k < nb; k++) planes[j]->data[k] ^= planes[j + 1]->data[k];
    }

    bm = bm_new(ctx, (int)rw, (int)rh, def_pix, &err);
    if (!bm) goto fail;
    for (uint32_t mg = 0; mg < hgh; mg++) {
        for (uint32_t ng = 0; ng < hgw; ng++) {
            uint32_t val = 0;
            for (int j = 0; j < bpp; j++)
                val |= (uint32_t)bm_get(planes[j], (int)ng, (int)mg) << j;
            if (val >= pd->n) val = (uint32_t)pd->n - 1u;
            int64_t px = div_piso((int64_t)hgx + (int64_t)mg * hry + (int64_t)ng * hrx, 256);
            int64_t py = div_piso((int64_t)hgy + (int64_t)mg * hrx - (int64_t)ng * hry, 256);
            bm_composite(bm, pd->pats[val], px, py, hcomb);
        }
    }
    bm_clear_pad(bm);

    if (seg_type == 20) {
        JbSegment *seg = seg_add(ctx, seg_num, JB2_SEG_BITMAP);
        if (!seg) { err = A_ERR_LIMITE; goto fail; }
        seg->u.bm = bm;
        bm = NULL;
    } else {
        err = pagina_componer(ctx, bm, rx, ry, r_comb);
    }

fail:
    bm_unref(ctx, bm);
    bm_unref(ctx, skip);
    for (int j = 0; j < bpp; j++) bm_unref(ctx, planes[j]);
    free(planes);
    free(stats);
    return err;
}

static AEstado parse_generic_region(JbCtx *ctx, uint32_t seg_num, int seg_type,
                                    const uint8_t *data, size_t len,
                                    int unknown_len, size_t *out_consumed) {
    if (len < 18) return A_ERR_FORMATO;
    uint32_t rw = u32be(data);
    uint32_t rh = u32be(data + 4);
    int32_t rx = i32be(data + 8);
    int32_t ry = i32be(data + 12);
    int r_comb = data[16] & 7;
    if (r_comb > 4) return A_ERR_FORMATO;
    if (rw > JBIG2_MAX_DIM || rh > JBIG2_MAX_DIM) return A_ERR_LIMITE;

    uint8_t gflags = data[17];
    int mmr = gflags & 1;
    int tmpl = (gflags >> 1) & 3;
    int tpgdon = (gflags >> 3) & 1;
    int ext_tmpl = (gflags >> 4) & 1;
    size_t pos = 18;
    int32_t atx[4] = {0}, aty[4] = {0};

    if (!mmr) {
        if (ext_tmpl && tmpl == 0) return A_ERR_FORMATO;  // T.88 7.4.6.4: extensión AT opcional no usada
        int n_at = tmpl == 0 ? 4 : 1;
        if (pos + (size_t)n_at * 2u > len) return A_ERR_FORMATO;
        for (int i = 0; i < n_at; i++) {
            atx[i] = i8_sign(data[pos++]);
            aty[i] = i8_sign(data[pos++]);
        }
    }

    AEstado err = A_OK;
    JbBitmap *bm = bm_new(ctx, (int)rw, (int)rh, 0, &err);
    if (!bm) return err;

    size_t consumed = len;
    if (mmr) {
        size_t mc = 0;
        err = decode_mmr(data + pos, len - pos, bm, &mc);
        if (unknown_len) {
            consumed = pos + mc;
            if (consumed + 6 <= len && data[consumed] == 0 && data[consumed + 1] == 0) consumed += 6;
            else if (consumed + 4 <= len) consumed += 4;
        }
    } else {
        uint8_t *stats = a_calloc(gb_stats_size(tmpl), 1);
        if (!stats) { bm_unref(ctx, bm); return A_ERR_MEMORIA; }
        MqDec mq;
        mq_init(&mq, data + pos, len - pos);
        err = decode_generic_arith(&mq, stats, bm, tmpl, tpgdon, atx, aty, NULL);
        free(stats);
        if (unknown_len) {
            // Buscar marcador 0xFF 0xAC seguido de altura de 4 bytes.
            size_t scan = pos + mq.bp;
            if (scan > len) scan = len;
            while (scan + 6 <= len) {
                if (data[scan] == 0xFFu && data[scan + 1] == 0xACu) {
                    uint32_t real_h = u32be(data + scan + 2);
                    if (real_h < (uint32_t)bm->h) bm->h = (int)real_h;
                    consumed = scan + 6;
                    break;
                }
                scan++;
            }
        }
    }
    if (out_consumed) *out_consumed = consumed;
    if (err != A_OK) { bm_unref(ctx, bm); return err; }

    if (seg_type == 36) {
        JbSegment *seg = seg_add(ctx, seg_num, JB2_SEG_BITMAP);
        if (!seg) { bm_unref(ctx, bm); return A_ERR_LIMITE; }
        seg->u.bm = bm;
    } else {
        err = pagina_componer(ctx, bm, rx, ry, r_comb);
        bm_unref(ctx, bm);
    }
    return err;
}

static AEstado parse_refinement_region(JbCtx *ctx, uint32_t seg_num, int seg_type,
                                       const uint32_t *refs, uint32_t nrefs,
                                       const uint8_t *data, size_t len) {
    if (len < 18) return A_ERR_FORMATO;
    uint32_t rw = u32be(data);
    uint32_t rh = u32be(data + 4);
    int32_t rx = i32be(data + 8);
    int32_t ry = i32be(data + 12);
    int r_comb = data[16] & 7;
    if (r_comb > 4) return A_ERR_FORMATO;
    if (rw > JBIG2_MAX_DIM || rh > JBIG2_MAX_DIM) return A_ERR_LIMITE;

    uint8_t flags = data[17];
    int tmpl = flags & 1;
    int tpgron = (flags >> 1) & 1;
    size_t pos = 18;
    int32_t atx[2] = {0}, aty[2] = {0};
    if (tmpl == 0) {
        if (pos + 4 > len) return A_ERR_FORMATO;
        atx[0] = i8_sign(data[pos++]);
        aty[0] = i8_sign(data[pos++]);
        atx[1] = i8_sign(data[pos++]);
        aty[1] = i8_sign(data[pos++]);
    }

    const JbBitmap *ref = NULL;
    int64_t ref_dx = 0, ref_dy = 0;
    for (uint32_t i = 0; i < nrefs; i++) {
        JbSegment *rs = seg_find(ctx, refs[i]);
        if (rs && rs->kind == JB2_SEG_BITMAP) { ref = rs->u.bm; break; }
    }
    if (!ref) {
        if (!ctx->hay_pagina || !ctx->pagina) return A_ERR_FORMATO;
        ref = ctx->pagina;
        ref_dx = -(int64_t)rx;
        ref_dy = -(int64_t)ry;
    }

    AEstado err = A_OK;
    JbBitmap *bm = bm_new(ctx, (int)rw, (int)rh, 0, &err);
    if (!bm) return err;
    uint8_t *stats = a_calloc(gr_stats_size(tmpl), 1);
    if (!stats) { bm_unref(ctx, bm); return A_ERR_MEMORIA; }

    MqDec mq;
    mq_init(&mq, data + pos, len - pos);
    err = decode_refinement_arith(&mq, stats, bm, ref, ref_dx, ref_dy, tmpl, tpgron, atx, aty);
    free(stats);
    if (err != A_OK) { bm_unref(ctx, bm); return err; }

    if (seg_type == 40) {
        JbSegment *seg = seg_add(ctx, seg_num, JB2_SEG_BITMAP);
        if (!seg) { bm_unref(ctx, bm); return A_ERR_LIMITE; }
        seg->u.bm = bm;
    } else {
        err = pagina_componer(ctx, bm, rx, ry, r_comb);
        bm_unref(ctx, bm);
    }
    return err;
}

// ================================================================
// Procesador de segmentos (globales y flujo principal)
// ================================================================

static AEstado procesar_flujo(JbCtx *ctx, const uint8_t *data, size_t n, int es_global) {
    size_t pos = 0;
    uint32_t seg_count = 0;

    while (pos < n) {
        if (n - pos < 6) return A_ERR_FORMATO;
        if (++seg_count > JBIG2_MAX_SEGMENTS) return A_ERR_LIMITE;

        uint32_t seg_num = u32be(data + pos);
        pos += 4;
        uint8_t flags = data[pos++];
        int seg_type = flags & 0x3F;
        int pa_4 = (flags >> 6) & 1;

        uint8_t b0 = data[pos++];
        uint32_t ref_count = (uint32_t)(b0 >> 5);
        if (ref_count == 7) {
            if (n - pos < 3) return A_ERR_FORMATO;
            ref_count = ((uint32_t)(b0 & 0x1Fu) << 24) |
                        ((uint32_t)data[pos] << 16) |
                        ((uint32_t)data[pos + 1] << 8) |
                        data[pos + 2];
            pos += 3;
            if (ref_count > JBIG2_MAX_REFS) return A_ERR_LIMITE;
            size_t ret_bytes = ((size_t)ref_count + 1u + 7u) / 8u;
            if (ret_bytes > n - pos) return A_ERR_FORMATO;
            pos += ret_bytes;
        }
        size_t ref_sz = seg_num <= 256u ? 1u : (seg_num <= 65536u ? 2u : 4u);
        if (ref_count > (n - pos) / ref_sz) return A_ERR_FORMATO;
        uint32_t *refs = NULL;
        if (ref_count > 0) {
            refs = a_malloc(ref_count * sizeof *refs);
            if (!refs) return A_ERR_MEMORIA;
            for (uint32_t i = 0; i < ref_count; i++) {
                if (ref_sz == 1) refs[i] = data[pos];
                else if (ref_sz == 2) refs[i] = u16be(data + pos);
                else refs[i] = u32be(data + pos);
                pos += ref_sz;
            }
        }

        size_t pa_bytes = pa_4 ? 4u : 1u;
        if (pa_bytes + 4u > n - pos) { free(refs); return A_ERR_FORMATO; }
        pos += pa_bytes;
        uint32_t dlen = u32be(data + pos);
        pos += 4;

        int unknown_len = 0;
        size_t seg_len = dlen;
        if (dlen == 0xFFFFFFFFu) {
            if (seg_type != 38) { free(refs); return A_ERR_FORMATO; }
            unknown_len = 1;
            seg_len = n - pos;
        } else if (seg_len > n - pos) {
            free(refs);
            return A_ERR_FORMATO;
        }

        const uint8_t *sd = data + pos;
        AEstado err = A_OK;
        size_t consumed = seg_len;

        switch (seg_type) {
        case 0:
            err = parse_symdict(ctx, seg_num, refs, ref_count, sd, seg_len);
            break;
        case 4:
        case 6:
        case 7:
            err = parse_text_segment(ctx, seg_num, seg_type, refs, ref_count, sd, seg_len);
            break;
        case 16:
            err = parse_patdict(ctx, seg_num, sd, seg_len);
            break;
        case 20:
        case 22:
        case 23:
            err = parse_halftone(ctx, seg_num, seg_type, refs, ref_count, sd, seg_len);
            break;
        case 36:
        case 38:
        case 39:
            err = parse_generic_region(ctx, seg_num, seg_type, sd, seg_len, unknown_len, &consumed);
            break;
        case 40:
        case 42:
        case 43:
            err = parse_refinement_region(ctx, seg_num, seg_type, refs, ref_count, sd, seg_len);
            break;
        case 48: {
            if (es_global) break;
            if (seg_len < 19) { err = A_ERR_FORMATO; break; }
            uint32_t pw = u32be(sd);
            uint32_t ph = u32be(sd + 4);
            uint8_t pflags = sd[16];
            uint16_t striping = u16be(sd + 17);
            if (pw == 0 || pw > JBIG2_MAX_DIM) { err = A_ERR_LIMITE; break; }
            int unk_h = (ph == 0xFFFFFFFFu);
            if (!unk_h && (ph == 0 || ph > JBIG2_MAX_DIM)) { err = A_ERR_LIMITE; break; }
            bm_unref(ctx, ctx->pagina);
            ctx->pag_unknown_h = unk_h;
            ctx->pag_default_pix = (pflags >> 2) & 1;
            ctx->pag_comb_op = (pflags >> 3) & 3;
            ctx->pag_max_stripe = striping & 0x7FFFu;
            ctx->pag_cur_stripe_y = 0;
            ctx->pagina = bm_new(ctx, (int)pw, unk_h ? 0 : (int)ph, ctx->pag_default_pix, &err);
            ctx->hay_pagina = (err == A_OK);
            break;
        }
        case 49:  // End of Page
        case 51:  // End of File
            free(refs);
            return A_OK;
        case 50: {  // End of Stripe
            if (seg_len >= 4 && ctx->hay_pagina && ctx->pagina) {
                uint32_t ey = u32be(sd);
                if (ctx->pag_unknown_h && ey < JBIG2_MAX_DIM) {
                    int need_h = (int)ey + 1;
                    if (need_h > ctx->pagina->h) err = pagina_crecer(ctx, need_h);
                }
                if (ey < JBIG2_MAX_DIM) ctx->pag_cur_stripe_y = (int)ey + 1;
            }
            break;
        }
        case 53: {
            HuffTable ht;
            err = parse_huff_table(sd, seg_len, &ht);
            if (err == A_OK) {
                JbSegment *seg = seg_add(ctx, seg_num, JB2_SEG_TABLE);
                if (!seg) { huff_free(&ht); err = A_ERR_LIMITE; }
                else seg->u.tab = ht;
            }
            break;
        }
        case 62:  // Extension: ignorar
        default:
            break;
        }
        free(refs);
        if (err != A_OK) return err;
        pos += consumed;
        if (unknown_len) break;
    }
    return A_OK;
}

AEstado jbig2_decodificar(const uint8_t *datos, size_t n,
                          const uint8_t *globales, size_t n_globales,
                          uint8_t **out_datos, int *out_w, int *out_h,
                          int *out_stride) {
    if (!out_datos || !out_w || !out_h || !out_stride) return A_ERR_FORMATO;
    *out_datos = NULL;
    *out_w = 0;
    *out_h = 0;
    *out_stride = 0;
    if (!datos || n == 0) return A_ERR_FORMATO;

    JbCtx ctx;
    memset(&ctx, 0, sizeof ctx);
    AEstado err = A_OK;

    if (globales && n_globales > 0) {
        err = procesar_flujo(&ctx, globales, n_globales, 1);
        if (err != A_OK) goto fail;
    }
    err = procesar_flujo(&ctx, datos, n, 0);
    if (err != A_OK) goto fail;
    if (!ctx.hay_pagina || !ctx.pagina || ctx.pagina->w <= 0 || ctx.pagina->h <= 0 || !ctx.pagina->data) {
        err = A_ERR_FORMATO;
        goto fail;
    }

    bm_clear_pad(ctx.pagina);
    *out_datos = ctx.pagina->data;
    *out_w = ctx.pagina->w;
    *out_h = ctx.pagina->h;
    *out_stride = ctx.pagina->stride;
    ctx.pagina->data = NULL;
    ctx_free(&ctx);
    return A_OK;

fail:
    ctx_free(&ctx);
    return err;
}
