// Decodificador JPEG 2000 Parte 1 (ISO/IEC 15444-1) autónomo en C11 para Anacleto.
//
// Implementación original sin dependencias externas:
// - Contenedor JP2 (jP  , ftyp, jp2h: ihdr/colr/pclr/cmap/cdef, jp2c) y J2K crudo.
// - Marcadores SOC, SIZ, COD/COC, QCD/QCC, RGN, POC, SOT/SOD, TLM, PLM/PLT,
//   CRG, COM, PPM/PPT, SOP/EPH y EOC.
// - Tier-2: árboles de etiquetas (inclusión y zero-bitplane), Lblock y segmentos,
//   los 5 órdenes de progresión (LRCP, RLCP, RPCL, PCRL, CPRL), múltiples capas y
//   múltiples teselas / partes de tesela.
// - Tier-1: codificador aritmético MQ (Anexo C, tabla de 47 entradas), pasadas
//   SigProp/MagRef/Cleanup, BYPASS, RESET, TERMALL, VERT_CAUSAL, PRED_TERM, SEGSYM.
// - Decuantización escalar (ninguna, derivada, expuesta), IDWT 5-3 reversible y
//   9-7 irreversible con origen arbitrario, RCT/ICT/sYCC, paleta pclr+cmap,
//   submuestreo XRsiz/YRsiz y escalado a 8 bits (1..16 bpc).

#include "jpx.h"
#include "hilos.h"

#include <limits.h>

// Límites estrictos contra flujos hostiles.
#define JPX_MAX_DIM 32768u
#define JPX_MAX_COMP 16
#define JPX_MAX_BYTES ((size_t)64u * 1024u * 1024u)
#define JPX_MAX_TILES 4096u
#define JPX_MAX_CBLKS 65536u
#define JPX_MAX_LEVELS 32
#define JPX_MAX_BANDS (3 * JPX_MAX_LEVELS + 1)
#define JPX_MAX_PCLR_ENTRIES 1024u
#define JPX_MAX_PCLR_COMPS 16
#define JPX_MAX_CMAP 16
#define JPX_MAX_CDEF 16
#define JPX_MAX_POC 32

// Banderas de marcador y estilo de bloque de código.
enum {
    JPX_SCOD_PRECINCTS = 0x01,
    JPX_SCOD_SOP = 0x02,
    JPX_SCOD_EPH = 0x04,

    JPX_CBSTY_BYPASS = 0x01,
    JPX_CBSTY_RESET = 0x02,
    JPX_CBSTY_TERMALL = 0x04,
    JPX_CBSTY_VERT_CAUSAL = 0x08,
    JPX_CBSTY_PRED_TERM = 0x10,
    JPX_CBSTY_SEGSYM = 0x20,

    JPX_PROG_LRCP = 0,
    JPX_PROG_RLCP = 1,
    JPX_PROG_RPCL = 2,
    JPX_PROG_PCRL = 3,
    JPX_PROG_CPRL = 4,

    JPX_Q_NONE = 0,
    JPX_Q_DERIVED = 1,
    JPX_Q_EXPOUNDED = 2,
};

// Marcadores J2K.
enum {
    M_SOC = 0xFF4F,
    M_SIZ = 0xFF51,
    M_COD = 0xFF52,
    M_COC = 0xFF53,
    M_TLM = 0xFF55,
    M_PLM = 0xFF57,
    M_PLT = 0xFF58,
    M_QCD = 0xFF5C,
    M_QCC = 0xFF5D,
    M_RGN = 0xFF5E,
    M_POC = 0xFF5F,
    M_PPM = 0xFF60,
    M_PPT = 0xFF61,
    M_CRG = 0xFF63,
    M_COM = 0xFF64,
    M_SOT = 0xFF90,
    M_SOP = 0xFF91,
    M_EPH = 0xFF92,
    M_SOD = 0xFF93,
    M_EOC = 0xFFD9,
};

// ================================================================
// Utilidades seguras
// ================================================================

static inline uint16_t u16be(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static inline uint32_t u32be(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static inline uint64_t u64be(const uint8_t *p) {
    return ((uint64_t)u32be(p) << 32) | u32be(p + 4);
}

static inline int mul_overflow_size(size_t a, size_t b, size_t *out) {
    if (a != 0 && b > SIZE_MAX / a) return 1;
    *out = a * b;
    return 0;
}

static inline int64_t ceildiv_i64(int64_t a, int64_t b) {
    if (a >= 0) return (a + b - 1) / b;
    return -((-a) / b);
}

static inline int64_t floordiv_i64(int64_t a, int64_t b) {
    if (a >= 0) return a / b;
    return -((-a + b - 1) / b);
}

static inline int64_t ceildiv_pow2(int64_t a, int s) {
    int64_t step = (int64_t)1 << s;
    if (a >= 0) return (a + step - 1) >> s;
    return -((-a) >> s);
}

static inline int64_t floordiv_pow2(int64_t a, int s) {
    if (a >= 0) return a >> s;
    int64_t step = (int64_t)1 << s;
    return -((-a + step - 1) >> s);
}

static inline int32_t floordiv_pow2_i32(int64_t x, int s) {
    if (x >= 0) return (int32_t)(x >> s);
    int64_t step = (int64_t)1 << s;
    return (int32_t)(-(((-x) + step - 1) >> s));
}

static inline int floor_log2_u32(uint32_t v) {
    int r = 0;
    while (v > 1u) {
        v >>= 1;
        r++;
    }
    return r;
}

static inline int64_t i64_min(int64_t a, int64_t b) { return a < b ? a : b; }
static inline int64_t i64_max(int64_t a, int64_t b) { return a > b ? a : b; }

static inline int clamp_int(int v, int lo, int hi) {
    return v < lo ? lo : (v > hi ? hi : v);
}

static inline uint8_t clamp_u8_f(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 255.0f) return 255;
    return (uint8_t)(v + 0.5f);
}

// ================================================================
// Tabla MQ ISO/IEC 15444-1 Anexo C (47 entradas)
// ================================================================

typedef struct {
    uint16_t qe;
    uint8_t nmps;
    uint8_t nlps;
    uint8_t sw;
} MqEnt;

static const MqEnt MQ_TAB[47] = {
    {0x5601,  1,  1, 1}, {0x3401,  2,  6, 0}, {0x1801,  3,  9, 0}, {0x0AC1,  4, 12, 0},
    {0x0521,  5, 29, 0}, {0x0221, 38, 33, 0}, {0x5601,  7,  6, 1}, {0x5401,  8, 14, 0},
    {0x4801,  9, 14, 0}, {0x3801, 10, 14, 0}, {0x3001, 11, 17, 0}, {0x2401, 12, 18, 0},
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
    const uint8_t *buf;
    size_t len;
    size_t pos;
    uint32_t a;
    uint32_t c;
    int ct;
    uint8_t b;
    uint8_t state[19];
    uint8_t mps[19];
} MqDec;

static void mq_reset_contexts(MqDec *mq) {
    memset(mq->state, 0, sizeof mq->state);
    memset(mq->mps, 0, sizeof mq->mps);
    mq->state[0] = 4;    // ZC(0)
    mq->state[17] = 3;   // RLC
    mq->state[18] = 46;  // UNI
}

static inline void mq_bytein(MqDec *mq) {
    if (mq->b == 0xFF) {
        uint8_t next = (mq->pos < mq->len) ? mq->buf[mq->pos] : 0xFF;
        if (next > 0x8F) {
            mq->c += 0xFF00u;
            mq->ct = 8;
            return;
        }
        mq->b = next;
        mq->pos++;
        mq->c += (uint32_t)mq->b << 9;
        mq->ct = 7;
        return;
    }
    uint8_t next = (mq->pos < mq->len) ? mq->buf[mq->pos++] : 0xFF;
    mq->b = next;
    mq->c += (uint32_t)mq->b << 8;
    mq->ct = 8;
}

static void mq_init(MqDec *mq, const uint8_t *buf, size_t len) {
    mq->buf = buf;
    mq->len = len;
    mq->pos = 0;
    mq->b = (len > 0) ? mq->buf[mq->pos++] : 0xFF;
    mq->c = (uint32_t)mq->b << 16;
    mq_bytein(mq);
    mq->c <<= 7;
    mq->ct -= 7;
    mq->a = 0x8000u;
}

static inline void mq_renormd(MqDec *mq) {
    do {
        if (mq->ct == 0) mq_bytein(mq);
        mq->a <<= 1;
        mq->c <<= 1;
        mq->ct--;
    } while (mq->a < 0x8000u);
}

static inline int mq_decode(MqDec *mq, int ctx) {
    uint8_t idx = mq->state[ctx];
    const MqEnt *e = &MQ_TAB[idx];
    uint32_t qe = e->qe;
    uint32_t a = mq->a - qe;

    if ((mq->c >> 16) >= qe) {
        mq->c -= qe << 16;
        if (a >= 0x8000u) {
            mq->a = a;
            return mq->mps[ctx];
        }
        // MPS exchange
        int mps = mq->mps[ctx];
        int d;
        if (a < qe) {
            d = mps ^ 1;
            if (e->sw) mq->mps[ctx] = (uint8_t)d;
            mq->state[ctx] = e->nlps;
        } else {
            d = mps;
            mq->state[ctx] = e->nmps;
        }
        mq->a = a;
        mq_renormd(mq);
        return d;
    }
    // LPS exchange
    int mps = mq->mps[ctx];
    int d;
    if (a < qe) {
        d = mps;
        mq->state[ctx] = e->nmps;
    } else {
        d = mps ^ 1;
        if (e->sw) mq->mps[ctx] = (uint8_t)d;
        mq->state[ctx] = e->nlps;
    }
    mq->a = qe;
    mq_renormd(mq);
    return d;
}

// Lector de bits crudos MSB-first con byte-stuffing JPEG 2000 (modo BYPASS).
typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    uint32_t cur;
    int nbits;
    int prev_ff;
} RawBits;

static void raw_init(RawBits *rb, const uint8_t *buf, size_t len) {
    rb->buf = buf;
    rb->len = len;
    rb->pos = 0;
    rb->cur = 0;
    rb->nbits = 0;
    rb->prev_ff = 0;
}

static int raw_bit(RawBits *rb) {
    if (rb->nbits == 0) {
        if (rb->pos >= rb->len) return 0;
        uint8_t b = rb->buf[rb->pos++];
        rb->cur = b;
        rb->nbits = rb->prev_ff ? 7 : 8;
        rb->prev_ff = (b == 0xFF);
    }
    rb->nbits--;
    return (int)((rb->cur >> rb->nbits) & 1u);
}

// ================================================================
// Estructuras JP2 / J2K
// ================================================================

typedef struct {
    int present;
    uint32_t w, h;
    uint16_t nc;
    uint8_t bpc;
} Jp2Ihdr;

typedef struct {
    int present;
    uint8_t meth;
    uint32_t enumcs;
} Jp2Colr;

typedef struct {
    int present;
    uint16_t ne;
    uint8_t npc;
    uint8_t depth[JPX_MAX_PCLR_COMPS];
    uint8_t sgn[JPX_MAX_PCLR_COMPS];
    int32_t *entries;  // ne * npc
} Jp2Pclr;

typedef struct {
    uint16_t cmp;
    uint8_t mtyp;
    uint8_t pcol;
} Jp2CmapEnt;

typedef struct {
    uint16_t cn;
    uint16_t typ;
    uint16_t asoc;
} Jp2CdefEnt;

typedef struct {
    Jp2Ihdr ihdr;
    Jp2Colr colr;
    Jp2Pclr pclr;
    Jp2CmapEnt cmap[JPX_MAX_CMAP];
    int n_cmap;
    Jp2CdefEnt cdef[JPX_MAX_CDEF];
    int n_cdef;
    const uint8_t *cs;
    size_t cs_len;
} Jp2Meta;

typedef struct {
    int rs, cs_start, lye, re, ce, prog;
} PocEnt;

typedef struct {
    uint8_t scod;
    uint8_t prog;
    uint16_t nlayers;
    uint8_t mct;
    uint8_t nlevels;
    uint8_t cbw_exp;  // 0..8 -> tamaño 4..1024
    uint8_t cbh_exp;
    uint8_t cbsty;
    uint8_t xform;    // 0 = 9-7, 1 = 5-3
    uint8_t ppx[JPX_MAX_LEVELS + 1];
    uint8_t ppy[JPX_MAX_LEVELS + 1];
} CodParams;

typedef struct {
    int present;
    uint8_t qstyle;   // 0=none, 1=derived, 2=expounded
    uint8_t guard;
    uint8_t expn[JPX_MAX_BANDS];
    uint16_t mant[JPX_MAX_BANDS];
    int n_entries;
} QcdParams;

typedef struct {
    int has_cod;
    CodParams cod;
    int has_coc[JPX_MAX_COMP];
    CodParams coc[JPX_MAX_COMP];
    int has_qcd;
    QcdParams qcd;
    int has_qcc[JPX_MAX_COMP];
    QcdParams qcc[JPX_MAX_COMP];
    uint8_t roishift[JPX_MAX_COMP];
    PocEnt poc[JPX_MAX_POC];
    int n_poc;
} HeaderState;

typedef struct {
    uint8_t bpc;
    uint8_t sgn;
    uint8_t xrsiz;
    uint8_t yrsiz;
} CompSiz;

typedef struct {
    uint32_t xsiz, ysiz, xosiz, yosiz;
    uint32_t xtsiz, ytsiz, xtosiz, ytosiz;
    int csiz;
    uint32_t num_tx, num_ty, num_tiles;
    CompSiz comp[JPX_MAX_COMP];
    HeaderState main_hdr;
} J2kInfo;

// Fragmento de datos de un bloque de código (cero copias desde el codestream).
typedef struct {
    const uint8_t *ptr;
    size_t len;
} CbChunk;

// Segmento lógico (agrupa pasadas MQ o RAW continuas; concatena capas al decodificar).
typedef struct {
    int num_passes;
    int is_raw;
    int n_chunks;
    int cap_chunks;
    CbChunk *chunks;
} CbSeg;

typedef struct {
    int64_t x0, y0, x1, y1;
    int included;
    int zero_bp;
    int lblock;
    int total_passes;
    int n_segs;
    int cap_segs;
    CbSeg *segs;
} Cblk;

typedef struct {
    int value;
    int low;
    int known;
} TtNode;

typedef struct {
    int w, h;
    int n_levels;
    int off[18];
    int lw[18], lh[18];
    TtNode *nodes;
} TagTree;

typedef struct {
    int64_t x0, y0, x1, y1;
    int cbx0, cby0, cbx1, cby1;
    int num_cbx, num_cby;
    int xcb, ycb;
    int orient;   // 0=LL, 1=HL, 2=LH, 3=HH
    int res;
    int nb;       // nivel de descomposición
    int expn;
    int mant;
    int guard;
    int roishift;
    Cblk *cblks;
} Subband;

typedef struct {
    int64_t ax, ay;  // esquina en rejilla de referencia
    int cix0[4], ciy0[4], cix1[4], ciy1[4];
    TagTree incl[4];
    TagTree zbp[4];
} Precinct;

typedef struct {
    int64_t x0, y0, x1, y1;
    int ppx, ppy;
    int num_px, num_py;
    int n_bands;
    Subband bands[3];  // r==0 -> 1 banda (LL); r>0 -> HL, LH, HH
    Precinct *precs;
} Resolution;

typedef struct {
    int64_t x0, y0, x1, y1;
    int nlevels;
    CodParams cod;
    QcdParams qcd;
    int roishift;
    Resolution *res;
} TileComp;

typedef struct {
    const uint8_t *ptr;
    size_t len;
    int tpsot;
} TilePart;

typedef struct {
    int has_hdr;
    HeaderState hdr;
    int n_parts;
    int cap_parts;
    TilePart *parts;
} TileData;

// ================================================================
// Contenedor JP2
// ================================================================

static void jp2_free(Jp2Meta *m) {
    free(m->pclr.entries);
    memset(m, 0, sizeof *m);
}

static AEstado jp2_parse_jp2h(const uint8_t *p, size_t len, Jp2Meta *m) {
    size_t pos = 0;
    while (pos + 8 <= len) {
        uint64_t lbox = u32be(p + pos);
        const uint8_t *tbox = p + pos + 4;
        size_t hdr = 8;
        if (lbox == 1) {
            if (pos + 16 > len) return A_ERR_FORMATO;
            lbox = u64be(p + pos + 8);
            hdr = 16;
        } else if (lbox == 0) {
            lbox = len - pos;
        }
        if (lbox < hdr || lbox > len - pos) return A_ERR_FORMATO;
        const uint8_t *body = p + pos + hdr;
        size_t blen = (size_t)lbox - hdr;

        if (memcmp(tbox, "ihdr", 4) == 0) {
            if (blen < 14) return A_ERR_FORMATO;
            m->ihdr.present = 1;
            m->ihdr.h = u32be(body);
            m->ihdr.w = u32be(body + 4);
            m->ihdr.nc = u16be(body + 8);
            m->ihdr.bpc = body[10];
        } else if (memcmp(tbox, "colr", 4) == 0) {
            if (blen >= 3 && !m->colr.present) {
                uint8_t meth = body[0];
                if (meth == 1 && blen >= 7) {
                    m->colr.present = 1;
                    m->colr.meth = 1;
                    m->colr.enumcs = u32be(body + 3);
                } else if (meth == 2) {
                    m->colr.present = 1;
                    m->colr.meth = 2;
                }
            }
        } else if (memcmp(tbox, "pclr", 4) == 0) {
            if (blen < 3) return A_ERR_FORMATO;
            uint16_t ne = u16be(body);
            uint8_t npc = body[2];
            if (ne == 0 || ne > JPX_MAX_PCLR_ENTRIES || npc == 0 || npc > JPX_MAX_PCLR_COMPS)
                return A_ERR_LIMITE;
            if (blen < (size_t)3 + npc) return A_ERR_FORMATO;
            size_t row_bytes = 0;
            uint8_t cbytes[JPX_MAX_PCLR_COMPS];
            for (int c = 0; c < npc; c++) {
                uint8_t b = body[3 + c];
                uint8_t depth = (uint8_t)((b & 0x7Fu) + 1u);
                if (depth > 32u) return A_ERR_FORMATO;
                m->pclr.depth[c] = depth;
                m->pclr.sgn[c] = (uint8_t)(b >> 7);
                cbytes[c] = (uint8_t)((depth + 7u) / 8u);
                row_bytes += cbytes[c];
            }
            size_t need = 0;
            if (mul_overflow_size(ne, row_bytes, &need) || blen < 3u + npc + need)
                return A_ERR_FORMATO;
            size_t ent_cnt = (size_t)ne * npc;
            free(m->pclr.entries);
            m->pclr.entries = a_calloc(ent_cnt, sizeof(int32_t));
            if (!m->pclr.entries) return A_ERR_MEMORIA;
            size_t off = 3u + npc;
            for (uint16_t e = 0; e < ne; e++) {
                for (int c = 0; c < npc; c++) {
                    uint32_t v = 0;
                    for (int k = 0; k < cbytes[c]; k++) v = (v << 8) | body[off++];
                    if (m->pclr.depth[c] < 32u) {
                        uint32_t mask = (1u << m->pclr.depth[c]) - 1u;
                        v &= mask;
                        if (m->pclr.sgn[c] && (v & (1u << (m->pclr.depth[c] - 1u))))
                            v |= ~mask;
                    }
                    m->pclr.entries[(size_t)e * npc + c] = (int32_t)v;
                }
            }
            m->pclr.present = 1;
            m->pclr.ne = ne;
            m->pclr.npc = npc;
        } else if (memcmp(tbox, "cmap", 4) == 0) {
            if (blen % 4 != 0) return A_ERR_FORMATO;
            int cnt = (int)(blen / 4);
            if (cnt > JPX_MAX_CMAP) return A_ERR_LIMITE;
            m->n_cmap = cnt;
            for (int i = 0; i < cnt; i++) {
                m->cmap[i].cmp = u16be(body + i * 4);
                m->cmap[i].mtyp = body[i * 4 + 2];
                m->cmap[i].pcol = body[i * 4 + 3];
            }
        } else if (memcmp(tbox, "cdef", 4) == 0) {
            if (blen < 2) return A_ERR_FORMATO;
            uint16_t n = u16be(body);
            if (n > JPX_MAX_CDEF) return A_ERR_LIMITE;
            if (blen < 2u + (size_t)n * 6u) return A_ERR_FORMATO;
            m->n_cdef = (int)n;
            for (int i = 0; i < n; i++) {
                m->cdef[i].cn = u16be(body + 2 + i * 6);
                m->cdef[i].typ = u16be(body + 2 + i * 6 + 2);
                m->cdef[i].asoc = u16be(body + 2 + i * 6 + 4);
            }
        }
        pos += (size_t)lbox;
    }
    if (pos != len) return A_ERR_FORMATO;
    return A_OK;
}

static AEstado jp2_unwrap(const uint8_t *datos, size_t n, Jp2Meta *m) {
    memset(m, 0, sizeof *m);
    if (n >= 2 && datos[0] == 0xFF && datos[1] == 0x4F) {
        m->cs = datos;
        m->cs_len = n;
        return A_OK;
    }
    if (n < 12 || u32be(datos) != 12u || memcmp(datos + 4, "jP  ", 4) != 0)
        return A_ERR_FORMATO;
    if (u32be(datos + 8) != 0x0D0A870Au) return A_ERR_FORMATO;

    size_t pos = 0;
    int got_jp2h = 0;
    while (pos < n) {
        if (pos + 8 > n) return A_ERR_FORMATO;
        uint64_t lbox = u32be(datos + pos);
        const uint8_t *tbox = datos + pos + 4;
        size_t hdr = 8;
        if (lbox == 1) {
            if (pos + 16 > n) return A_ERR_FORMATO;
            lbox = u64be(datos + pos + 8);
            hdr = 16;
        } else if (lbox == 0) {
            lbox = n - pos;
        }
        if (lbox < hdr || lbox > n - pos) return A_ERR_FORMATO;
        const uint8_t *body = datos + pos + hdr;
        size_t blen = (size_t)lbox - hdr;

        if (memcmp(tbox, "jp2h", 4) == 0) {
            if (blen < 8) return A_ERR_FORMATO;
            AEstado st = jp2_parse_jp2h(body, blen, m);
            if (st != A_OK) return st;
            got_jp2h = 1;
        } else if (memcmp(tbox, "jp2c", 4) == 0 && !m->cs) {
            m->cs = body;
            m->cs_len = blen;
        }
        pos += (size_t)lbox;
    }
    if (!got_jp2h || !m->cs || m->cs_len < 2 || m->cs[0] != 0xFF || m->cs[1] != 0x4F)
        return A_ERR_FORMATO;
    return A_OK;
}

// ================================================================
// Análisis de cabeceras J2K
// ================================================================

static AEstado parse_cod(const uint8_t *b, size_t len, CodParams *c) {
    if (len < 10) return A_ERR_FORMATO;
    c->scod = b[0];
    c->prog = b[1];
    c->nlayers = u16be(b + 2);
    c->mct = b[4];
    c->nlevels = b[5];
    c->cbw_exp = b[6];
    c->cbh_exp = b[7];
    c->cbsty = b[8];
    c->xform = b[9];
    if (c->prog > 4 || c->nlayers == 0 || c->nlevels > JPX_MAX_LEVELS)
        return A_ERR_FORMATO;
    if (c->cbw_exp > 8 || c->cbh_exp > 8 || c->cbw_exp + c->cbh_exp > 8)
        return A_ERR_FORMATO;
    if (c->xform > 1) return A_ERR_FORMATO;
    if (c->scod & JPX_SCOD_PRECINCTS) {
        if (len < (size_t)10 + c->nlevels + 1u) return A_ERR_FORMATO;
        for (int r = 0; r <= c->nlevels; r++) {
            c->ppx[r] = (uint8_t)(b[10 + r] & 0x0Fu);
            c->ppy[r] = (uint8_t)(b[10 + r] >> 4);
            if (r > 0 && (c->ppx[r] == 0 || c->ppy[r] == 0)) return A_ERR_FORMATO;
        }
    } else {
        for (int r = 0; r <= c->nlevels; r++) {
            c->ppx[r] = 15;
            c->ppy[r] = 15;
        }
    }
    return A_OK;
}

static AEstado parse_coc(const uint8_t *b, size_t len, int csiz, int *out_comp,
                         CodParams *c) {
    size_t cbytes = (csiz < 257) ? 1u : 2u;
    if (len < cbytes + 6u) return A_ERR_FORMATO;
    int comp = (cbytes == 1) ? b[0] : (int)u16be(b);
    if (comp < 0 || comp >= csiz) return A_ERR_FORMATO;
    memset(c, 0, sizeof *c);
    c->scod = b[cbytes];
    c->nlevels = b[cbytes + 1];
    c->cbw_exp = b[cbytes + 2];
    c->cbh_exp = b[cbytes + 3];
    c->cbsty = b[cbytes + 4];
    c->xform = b[cbytes + 5];
    if (c->nlevels > JPX_MAX_LEVELS || c->cbw_exp > 8 || c->cbh_exp > 8 ||
        c->cbw_exp + c->cbh_exp > 8 || c->xform > 1)
        return A_ERR_FORMATO;
    if (c->scod & JPX_SCOD_PRECINCTS) {
        if (len < cbytes + 6u + c->nlevels + 1u) return A_ERR_FORMATO;
        for (int r = 0; r <= c->nlevels; r++) {
            c->ppx[r] = (uint8_t)(b[cbytes + 6 + r] & 0x0Fu);
            c->ppy[r] = (uint8_t)(b[cbytes + 6 + r] >> 4);
            if (r > 0 && (c->ppx[r] == 0 || c->ppy[r] == 0)) return A_ERR_FORMATO;
        }
    } else {
        for (int r = 0; r <= c->nlevels; r++) {
            c->ppx[r] = 15;
            c->ppy[r] = 15;
        }
    }
    *out_comp = comp;
    return A_OK;
}

static AEstado parse_qcd(const uint8_t *b, size_t len, QcdParams *q) {
    if (len < 1) return A_ERR_FORMATO;
    memset(q, 0, sizeof *q);
    q->present = 1;
    q->qstyle = (uint8_t)(b[0] & 0x1Fu);
    q->guard = (uint8_t)((b[0] >> 5) & 0x07u);
    if (q->qstyle == JPX_Q_NONE) {
        size_t n = len - 1;
        if (n == 0 || n > JPX_MAX_BANDS) return A_ERR_FORMATO;
        q->n_entries = (int)n;
        for (size_t i = 0; i < n; i++) {
            q->expn[i] = (uint8_t)((b[1 + i] >> 3) & 0x1Fu);
            q->mant[i] = 0;
        }
    } else if (q->qstyle == JPX_Q_DERIVED) {
        if (len < 3) return A_ERR_FORMATO;
        uint16_t v = u16be(b + 1);
        q->n_entries = 1;
        q->expn[0] = (uint8_t)(v >> 11);
        q->mant[0] = (uint16_t)(v & 0x07FFu);
    } else if (q->qstyle == JPX_Q_EXPOUNDED) {
        size_t n = (len - 1) / 2;
        if (n == 0 || n > JPX_MAX_BANDS) return A_ERR_FORMATO;
        q->n_entries = (int)n;
        for (size_t i = 0; i < n; i++) {
            uint16_t v = u16be(b + 1 + i * 2);
            q->expn[i] = (uint8_t)(v >> 11);
            q->mant[i] = (uint16_t)(v & 0x07FFu);
        }
    } else {
        return A_ERR_FORMATO;
    }
    return A_OK;
}

static AEstado parse_poc(const uint8_t *b, size_t len, int csiz, HeaderState *hs) {
    size_t cbytes = (csiz < 257) ? 1u : 2u;
    size_t rec = 5u + 2u * cbytes;
    if (len == 0 || len % rec != 0) return A_ERR_FORMATO;
    size_t n = len / rec;
    for (size_t i = 0; i < n && hs->n_poc < JPX_MAX_POC; i++) {
        const uint8_t *r = b + i * rec;
        PocEnt *pe = &hs->poc[hs->n_poc++];
        pe->rs = r[0];
        pe->cs_start = (cbytes == 1) ? r[1] : (int)u16be(r + 1);
        pe->lye = u16be(r + 1 + cbytes);
        pe->re = r[3 + cbytes];
        pe->ce = (cbytes == 1) ? r[4 + cbytes] : (int)u16be(r + 4 + cbytes);
        pe->prog = r[4 + 2 * cbytes];
        if (pe->prog > 4) return A_ERR_FORMATO;
    }
    return A_OK;
}

static AEstado parse_header_marker(uint16_t mk, const uint8_t *b, size_t blen,
                                   int csiz, HeaderState *hs) {
    if (mk == M_COD) {
        AEstado st = parse_cod(b, blen, &hs->cod);
        if (st != A_OK) return st;
        hs->has_cod = 1;
    } else if (mk == M_COC) {
        int comp = 0;
        CodParams cp;
        AEstado st = parse_coc(b, blen, csiz, &comp, &cp);
        if (st != A_OK) return st;
        hs->coc[comp] = cp;
        hs->has_coc[comp] = 1;
    } else if (mk == M_QCD) {
        AEstado st = parse_qcd(b, blen, &hs->qcd);
        if (st != A_OK) return st;
        hs->has_qcd = 1;
    } else if (mk == M_QCC) {
        size_t cbytes = (csiz < 257) ? 1u : 2u;
        if (blen < cbytes + 1u) return A_ERR_FORMATO;
        int comp = (cbytes == 1) ? b[0] : (int)u16be(b);
        if (comp < 0 || comp >= csiz) return A_ERR_FORMATO;
        AEstado st = parse_qcd(b + cbytes, blen - cbytes, &hs->qcc[comp]);
        if (st != A_OK) return st;
        hs->has_qcc[comp] = 1;
    } else if (mk == M_RGN) {
        size_t cbytes = (csiz < 257) ? 1u : 2u;
        if (blen < cbytes + 2u) return A_ERR_FORMATO;
        int comp = (cbytes == 1) ? b[0] : (int)u16be(b);
        if (comp < 0 || comp >= csiz) return A_ERR_FORMATO;
        if (b[cbytes] != 0) return A_ERR_FORMATO;
        uint8_t s = b[cbytes + 1];
        if (s > 37) return A_ERR_FORMATO;
        hs->roishift[comp] = s;
    } else if (mk == M_POC) {
        return parse_poc(b, blen, csiz, hs);
    }
    // TLM, PLM, PLT, PPM, PPT, CRG, COM se omiten con seguridad por longitud.
    return A_OK;
}

static AEstado parse_siz(const uint8_t *b, size_t len, J2kInfo *info) {
    if (len < 36) return A_ERR_FORMATO;
    info->xsiz = u32be(b + 2);
    info->ysiz = u32be(b + 6);
    info->xosiz = u32be(b + 10);
    info->yosiz = u32be(b + 14);
    info->xtsiz = u32be(b + 18);
    info->ytsiz = u32be(b + 22);
    info->xtosiz = u32be(b + 26);
    info->ytosiz = u32be(b + 30);
    uint16_t csiz = u16be(b + 34);

    if (csiz == 0 || csiz > JPX_MAX_COMP) return A_ERR_LIMITE;
    if (len != 36u + (size_t)csiz * 3u) return A_ERR_FORMATO;
    info->csiz = (int)csiz;

    if (info->xsiz <= info->xosiz || info->ysiz <= info->yosiz) return A_ERR_FORMATO;
    if (info->xtsiz == 0 || info->ytsiz == 0) return A_ERR_FORMATO;
    if (info->xtosiz > info->xosiz || info->ytosiz > info->yosiz) return A_ERR_FORMATO;
    if ((uint64_t)info->xtosiz + info->xtsiz <= info->xosiz ||
        (uint64_t)info->ytosiz + info->ytsiz <= info->yosiz)
        return A_ERR_FORMATO;

    uint64_t iw = (uint64_t)info->xsiz - info->xosiz;
    uint64_t ih = (uint64_t)info->ysiz - info->yosiz;
    if (iw > JPX_MAX_DIM || ih > JPX_MAX_DIM) return A_ERR_LIMITE;

    int64_t ntx = ceildiv_i64((int64_t)info->xsiz - info->xtosiz, info->xtsiz);
    int64_t nty = ceildiv_i64((int64_t)info->ysiz - info->ytosiz, info->ytsiz);
    if (ntx <= 0 || nty <= 0 || ntx > (int64_t)JPX_MAX_TILES ||
        nty > (int64_t)JPX_MAX_TILES)
        return A_ERR_LIMITE;
    uint64_t ntiles = (uint64_t)ntx * (uint64_t)nty;
    if (ntiles > JPX_MAX_TILES) return A_ERR_LIMITE;
    info->num_tx = (uint32_t)ntx;
    info->num_ty = (uint32_t)nty;
    info->num_tiles = (uint32_t)ntiles;

    for (int c = 0; c < info->csiz; c++) {
        uint8_t ss = b[36 + c * 3];
        uint8_t xr = b[36 + c * 3 + 1];
        uint8_t yr = b[36 + c * 3 + 2];
        uint8_t bpc = (uint8_t)((ss & 0x7Fu) + 1u);
        if (bpc == 0 || bpc > 38u || xr == 0 || yr == 0) return A_ERR_FORMATO;
        int64_t cx0 = ceildiv_i64(info->xosiz, xr);
        int64_t cx1 = ceildiv_i64(info->xsiz, xr);
        int64_t cy0 = ceildiv_i64(info->yosiz, yr);
        int64_t cy1 = ceildiv_i64(info->ysiz, yr);
        if (cx1 <= cx0 || cy1 <= cy0) return A_ERR_FORMATO;
        info->comp[c].bpc = bpc;
        info->comp[c].sgn = (uint8_t)(ss >> 7);
        info->comp[c].xrsiz = xr;
        info->comp[c].yrsiz = yr;
    }
    return A_OK;
}

static CodParams effective_cod(const J2kInfo *info, const HeaderState *th, int c) {
    CodParams cp = th->has_cod ? th->cod : info->main_hdr.cod;
    const CodParams *ov = NULL;
    if (th->has_coc[c]) ov = &th->coc[c];
    else if (info->main_hdr.has_coc[c]) ov = &info->main_hdr.coc[c];
    if (ov) {
        cp.scod = (uint8_t)((cp.scod & ~JPX_SCOD_PRECINCTS) |
                            (ov->scod & JPX_SCOD_PRECINCTS));
        cp.nlevels = ov->nlevels;
        cp.cbw_exp = ov->cbw_exp;
        cp.cbh_exp = ov->cbh_exp;
        cp.cbsty = ov->cbsty;
        cp.xform = ov->xform;
        for (int r = 0; r <= ov->nlevels; r++) {
            cp.ppx[r] = ov->ppx[r];
            cp.ppy[r] = ov->ppy[r];
        }
    }
    return cp;
}

static QcdParams effective_qcd(const J2kInfo *info, const HeaderState *th, int c) {
    if (th->has_qcc[c]) return th->qcc[c];
    if (th->has_qcd) return th->qcd;
    if (info->main_hdr.has_qcc[c]) return info->main_hdr.qcc[c];
    return info->main_hdr.qcd;
}

static uint8_t effective_roi(const J2kInfo *info, const HeaderState *th, int c) {
    if (th->roishift[c]) return th->roishift[c];
    return info->main_hdr.roishift[c];
}

// ================================================================
// Lector de bits de cabecera de paquete y árboles de etiquetas
// ================================================================

typedef struct {
    const uint8_t *buf;
    size_t len;
    size_t pos;
    uint32_t cur;
    int nbits;
    int prev_ff;
} PktBits;

static void pb_init(PktBits *pb, const uint8_t *buf, size_t len, size_t pos) {
    pb->buf = buf;
    pb->len = len;
    pb->pos = pos;
    pb->cur = 0;
    pb->nbits = 0;
    pb->prev_ff = 0;
}

static int pb_bit(PktBits *pb) {
    if (pb->nbits == 0) {
        if (pb->pos >= pb->len) return -1;
        uint8_t b = pb->buf[pb->pos++];
        pb->cur = b;
        pb->nbits = pb->prev_ff ? 7 : 8;
        pb->prev_ff = (b == 0xFF);
    }
    pb->nbits--;
    return (int)((pb->cur >> pb->nbits) & 1u);
}

static int pb_bits(PktBits *pb, int count) {
    int v = 0;
    for (int i = 0; i < count; i++) {
        int b = pb_bit(pb);
        if (b < 0) return -1;
        v = (v << 1) | b;
    }
    return v;
}

static void pb_align(PktBits *pb) {
    if (pb->prev_ff && pb->pos < pb->len) {
        pb->pos++;  // salta byte de relleno tras 0xFF
    }
    pb->cur = 0;
    pb->nbits = 0;
    pb->prev_ff = 0;
}

static AEstado tt_init(TagTree *tt, int w, int h) {
    memset(tt, 0, sizeof *tt);
    if (w <= 0 || h <= 0) return A_OK;
    tt->w = w;
    tt->h = h;
    int lw = w, lh = h;
    int total = 0;
    int lev = 0;
    for (;;) {
        if (lev >= 18) return A_ERR_LIMITE;
        tt->off[lev] = total;
        tt->lw[lev] = lw;
        tt->lh[lev] = lh;
        total += lw * lh;
        lev++;
        if (lw == 1 && lh == 1) break;
        lw = (lw + 1) >> 1;
        lh = (lh + 1) >> 1;
    }
    tt->n_levels = lev;
    tt->nodes = a_calloc((size_t)total, sizeof(TtNode));
    if (!tt->nodes) return A_ERR_MEMORIA;
    for (int i = 0; i < total; i++) {
        tt->nodes[i].value = 999;
        tt->nodes[i].low = 0;
        tt->nodes[i].known = 0;
    }
    return A_OK;
}

static void tt_free(TagTree *tt) {
    free(tt->nodes);
    memset(tt, 0, sizeof *tt);
}

static int tt_decode(TagTree *tt, PktBits *pb, int lx, int ly, int threshold) {
    int stack[18];
    int x = lx, y = ly;
    int sp = 0;
    for (int lev = 0; lev < tt->n_levels; lev++) {
        stack[sp++] = tt->off[lev] + y * tt->lw[lev] + x;
        x >>= 1;
        y >>= 1;
    }
    int low = 0;
    for (int i = sp - 1; i >= 0; i--) {
        TtNode *nd = &tt->nodes[stack[i]];
        if (low > nd->low) nd->low = low;
        while (nd->low < threshold && !nd->known) {
            int b = pb_bit(pb);
            if (b < 0) return -1;
            if (b) {
                nd->value = nd->low;
                nd->known = 1;
            } else {
                nd->low++;
            }
        }
        low = nd->known ? nd->value : nd->low;
    }
    TtNode *leaf = &tt->nodes[stack[0]];
    return leaf->known ? leaf->value : threshold;
}

static int decode_num_passes(PktBits *pb) {
    int b = pb_bit(pb);
    if (b < 0) return -1;
    if (b == 0) return 1;
    b = pb_bit(pb);
    if (b < 0) return -1;
    if (b == 0) return 2;
    b = pb_bits(pb, 2);
    if (b < 0) return -1;
    if (b < 3) return 3 + b;
    b = pb_bits(pb, 5);
    if (b < 0) return -1;
    if (b < 31) return 6 + b;
    b = pb_bits(pb, 7);
    if (b < 0) return -1;
    return 37 + b;
}

// Determina si la pasada `pass_idx` (0-based dentro del bloque) es RAW en BYPASS.
static inline int pass_is_raw(int pass_idx, uint8_t cbsty) {
    if (!(cbsty & JPX_CBSTY_BYPASS) || pass_idx < 10) return 0;
    return ((pass_idx - 10) % 3) != 2;
}

// Determina si la pasada `pass_idx` cierra un segmento de longitud.
static inline int pass_ends_segment(int pass_idx, uint8_t cbsty) {
    if (cbsty & JPX_CBSTY_TERMALL) return 1;
    if (cbsty & JPX_CBSTY_BYPASS) {
        if (pass_idx == 9) return 1;
        if (pass_idx >= 10) {
            int m = (pass_idx - 10) % 3;
            return (m == 1 || m == 2);
        }
    }
    return 0;
}

static AEstado cblk_push_chunk(Cblk *cb, int num_passes, int is_raw,
                               const uint8_t *ptr, size_t len, int new_seg) {
    if (new_seg || cb->n_segs == 0) {
        if (cb->n_segs == cb->cap_segs) {
            int ncap = cb->cap_segs ? cb->cap_segs * 2 : 4;
            CbSeg *ns = a_realloc(cb->segs, (size_t)ncap * sizeof(CbSeg));
            if (!ns) return A_ERR_MEMORIA;
            cb->segs = ns;
            cb->cap_segs = ncap;
        }
        CbSeg *s = &cb->segs[cb->n_segs++];
        memset(s, 0, sizeof *s);
        s->is_raw = is_raw;
    }
    CbSeg *s = &cb->segs[cb->n_segs - 1];
    s->num_passes += num_passes;
    if (len > 0) {
        if (s->n_chunks == s->cap_chunks) {
            int ncap = s->cap_chunks ? s->cap_chunks * 2 : 4;
            CbChunk *nc = a_realloc(s->chunks, (size_t)ncap * sizeof(CbChunk));
            if (!nc) return A_ERR_MEMORIA;
            s->chunks = nc;
            s->cap_chunks = ncap;
        }
        s->chunks[s->n_chunks].ptr = ptr;
        s->chunks[s->n_chunks].len = len;
        s->n_chunks++;
    }
    return A_OK;
}

// ================================================================
// Geometría de tesela y decodificación de paquetes (Tier-2)
// ================================================================

static void tc_free(TileComp *tc) {
    if (!tc->res) return;
    for (int r = 0; r <= tc->nlevels; r++) {
        Resolution *res = &tc->res[r];
        for (int b = 0; b < res->n_bands; b++) {
            Subband *sb = &res->bands[b];
            int total = sb->num_cbx * sb->num_cby;
            if (sb->cblks) {
                for (int i = 0; i < total; i++) {
                    Cblk *cb = &sb->cblks[i];
                    for (int s = 0; s < cb->n_segs; s++) free(cb->segs[s].chunks);
                    free(cb->segs);
                }
                free(sb->cblks);
            }
        }
        if (res->precs) {
            int np = res->num_px * res->num_py;
            for (int i = 0; i < np; i++) {
                for (int b = 0; b < res->n_bands; b++) {
                    tt_free(&res->precs[i].incl[b]);
                    tt_free(&res->precs[i].zbp[b]);
                }
            }
            free(res->precs);
        }
    }
    free(tc->res);
    tc->res = NULL;
}

static AEstado tc_init(TileComp *tc, int64_t tx0, int64_t ty0, int64_t tx1, int64_t ty1,
                       const CompSiz *csiz, const CodParams *cod, const QcdParams *qcd,
                       uint8_t roishift, uint64_t *total_cblks, uint64_t max_cblks) {
    memset(tc, 0, sizeof *tc);
    tc->cod = *cod;
    tc->qcd = *qcd;
    tc->nlevels = cod->nlevels;
    tc->roishift = roishift;

    tc->x0 = ceildiv_i64(tx0, csiz->xrsiz);
    tc->y0 = ceildiv_i64(ty0, csiz->yrsiz);
    tc->x1 = ceildiv_i64(tx1, csiz->xrsiz);
    tc->y1 = ceildiv_i64(ty1, csiz->yrsiz);
    if (tc->x1 <= tc->x0 || tc->y1 <= tc->y0) return A_OK;

    tc->res = a_calloc((size_t)(tc->nlevels + 1), sizeof(Resolution));
    if (!tc->res) return A_ERR_MEMORIA;

    int q_idx = 0;
    for (int r = 0; r <= tc->nlevels; r++) {
        Resolution *res = &tc->res[r];
        int nd_r = tc->nlevels - r;
        res->x0 = ceildiv_pow2(tc->x0, nd_r);
        res->y0 = ceildiv_pow2(tc->y0, nd_r);
        res->x1 = ceildiv_pow2(tc->x1, nd_r);
        res->y1 = ceildiv_pow2(tc->y1, nd_r);
        res->ppx = cod->ppx[r];
        res->ppy = cod->ppy[r];
        res->n_bands = (r == 0) ? 1 : 3;

        if (res->x1 <= res->x0 || res->y1 <= res->y0) {
            q_idx += res->n_bands;
            continue;
        }
        int64_t npx = ceildiv_pow2(res->x1, res->ppx) - floordiv_pow2(res->x0, res->ppx);
        int64_t npy = ceildiv_pow2(res->y1, res->ppy) - floordiv_pow2(res->y0, res->ppy);
        if (npx <= 0 || npy <= 0 || npx > JPX_MAX_CBLKS || npy > JPX_MAX_CBLKS ||
            (uint64_t)npx * (uint64_t)npy > JPX_MAX_CBLKS)
            return A_ERR_LIMITE;
        res->num_px = (int)npx;
        res->num_py = (int)npy;
        res->precs = a_calloc((size_t)(npx * npy), sizeof(Precinct));
        if (!res->precs) return A_ERR_MEMORIA;

        int xcb = cod->cbw_exp + 2;
        int ycb = cod->cbh_exp + 2;
        if (r == 0) {
            if (xcb > res->ppx) xcb = res->ppx;
            if (ycb > res->ppy) ycb = res->ppy;
        } else {
            if (xcb > res->ppx - 1) xcb = res->ppx - 1;
            if (ycb > res->ppy - 1) ycb = res->ppy - 1;
        }

        for (int b = 0; b < res->n_bands; b++) {
            Subband *sb = &res->bands[b];
            int orient = (r == 0) ? 0 : (b + 1);  // 0=LL, 1=HL, 2=LH, 3=HH
            int xob = (orient == 1 || orient == 3) ? 1 : 0;
            int yob = (orient == 2 || orient == 3) ? 1 : 0;
            int nb = (r == 0) ? tc->nlevels : (tc->nlevels - r + 1);
            sb->orient = orient;
            sb->res = r;
            sb->nb = nb;
            sb->xcb = xcb;
            sb->ycb = ycb;
            sb->guard = qcd->guard;
            sb->roishift = roishift;

            if (qcd->qstyle == JPX_Q_DERIVED) {
                int e = (int)qcd->expn[0] - ((r == 0) ? 0 : (r - 1));
                sb->expn = (e > 0) ? e : 0;
                sb->mant = qcd->mant[0];
            } else {
                int qi = (q_idx < qcd->n_entries) ? q_idx : (qcd->n_entries - 1);
                sb->expn = qcd->expn[qi];
                sb->mant = qcd->mant[qi];
            }
            q_idx++;

            if (nb == 0) {
                sb->x0 = tc->x0;
                sb->x1 = tc->x1;
                sb->y0 = tc->y0;
                sb->y1 = tc->y1;
            } else {
                int64_t half = (int64_t)1 << (nb - 1);
                int64_t step = (int64_t)1 << nb;
                sb->x0 = ceildiv_i64(tc->x0 - xob * half, step);
                sb->x1 = ceildiv_i64(tc->x1 - xob * half, step);
                sb->y0 = ceildiv_i64(tc->y0 - yob * half, step);
                sb->y1 = ceildiv_i64(tc->y1 - yob * half, step);
            }
            if (sb->x1 <= sb->x0 || sb->y1 <= sb->y0) continue;

            sb->cbx0 = (int)floordiv_pow2(sb->x0, xcb);
            sb->cbx1 = (int)ceildiv_pow2(sb->x1, xcb);
            sb->cby0 = (int)floordiv_pow2(sb->y0, ycb);
            sb->cby1 = (int)ceildiv_pow2(sb->y1, ycb);
            sb->num_cbx = sb->cbx1 - sb->cbx0;
            sb->num_cby = sb->cby1 - sb->cby0;
            if (sb->num_cbx <= 0 || sb->num_cby <= 0) {
                sb->num_cbx = sb->num_cby = 0;
                continue;
            }
            uint64_t ncb = (uint64_t)sb->num_cbx * (uint64_t)sb->num_cby;
            if (ncb > max_cblks - *total_cblks) return A_ERR_LIMITE;
            *total_cblks += ncb;

            sb->cblks = a_calloc((size_t)ncb, sizeof(Cblk));
            if (!sb->cblks) return A_ERR_MEMORIA;
            for (int cy = 0; cy < sb->num_cby; cy++) {
                for (int cx = 0; cx < sb->num_cbx; cx++) {
                    Cblk *cb = &sb->cblks[cy * sb->num_cbx + cx];
                    int64_t bx0 = ((int64_t)(sb->cbx0 + cx)) << xcb;
                    int64_t by0 = ((int64_t)(sb->cby0 + cy)) << ycb;
                    cb->x0 = i64_max(bx0, sb->x0);
                    cb->y0 = i64_max(by0, sb->y0);
                    cb->x1 = i64_min(bx0 + ((int64_t)1 << xcb), sb->x1);
                    cb->y1 = i64_min(by0 + ((int64_t)1 << ycb), sb->y1);
                    cb->lblock = 3;
                }
            }
        }

        // Inicializar precintos y árboles de etiquetas por banda.
        int64_t p_base_x = floordiv_pow2(res->x0, res->ppx);
        int64_t p_base_y = floordiv_pow2(res->y0, res->ppy);
        for (int py = 0; py < res->num_py; py++) {
            for (int px = 0; px < res->num_px; px++) {
                Precinct *pr = &res->precs[py * res->num_px + px];
                int64_t prx0 = (p_base_x + px) << res->ppx;
                int64_t pry0 = (p_base_y + py) << res->ppy;
                int64_t prx1 = prx0 + ((int64_t)1 << res->ppx);
                int64_t pry1 = pry0 + ((int64_t)1 << res->ppy);
                pr->ax = i64_max(tx0, (prx0 << nd_r) * csiz->xrsiz);
                pr->ay = i64_max(ty0, (pry0 << nd_r) * csiz->yrsiz);

                for (int b = 0; b < res->n_bands; b++) {
                    Subband *sb = &res->bands[b];
                    if (sb->num_cbx == 0 || sb->num_cby == 0) continue;
                    int64_t sbx0 = (r == 0) ? prx0 : floordiv_pow2(prx0, 1);
                    int64_t sbx1 = (r == 0) ? prx1 : floordiv_pow2(prx1, 1);
                    int64_t sby0 = (r == 0) ? pry0 : floordiv_pow2(pry0, 1);
                    int64_t sby1 = (r == 0) ? pry1 : floordiv_pow2(pry1, 1);
                    int64_t cx0 = i64_max(sbx0, sb->x0);
                    int64_t cx1 = i64_min(sbx1, sb->x1);
                    int64_t cy0 = i64_max(sby0, sb->y0);
                    int64_t cy1 = i64_min(sby1, sb->y1);
                    if (cx1 <= cx0 || cy1 <= cy0) continue;
                    int ix0 = (int)floordiv_pow2(cx0, sb->xcb) - sb->cbx0;
                    int ix1 = (int)ceildiv_pow2(cx1, sb->xcb) - sb->cbx0;
                    int iy0 = (int)floordiv_pow2(cy0, sb->ycb) - sb->cby0;
                    int iy1 = (int)ceildiv_pow2(cy1, sb->ycb) - sb->cby0;
                    if (ix0 < 0) ix0 = 0;
                    if (iy0 < 0) iy0 = 0;
                    if (ix1 > sb->num_cbx) ix1 = sb->num_cbx;
                    if (iy1 > sb->num_cby) iy1 = sb->num_cby;
                    if (ix1 <= ix0 || iy1 <= iy0) continue;
                    pr->cix0[b] = ix0;
                    pr->ciy0[b] = iy0;
                    pr->cix1[b] = ix1;
                    pr->ciy1[b] = iy1;
                    AEstado st = tt_init(&pr->incl[b], ix1 - ix0, iy1 - iy0);
                    if (st != A_OK) return st;
                    st = tt_init(&pr->zbp[b], ix1 - ix0, iy1 - iy0);
                    if (st != A_OK) return st;
                }
            }
        }
    }
    return A_OK;
}

typedef struct {
    Cblk *cb;
    int num_passes;
    int seg_passes[165];
    int seg_len[165];
    int seg_raw[165];
    int seg_new[165];
    int n_segs;
} PktCbInfo;

static AEstado decode_packet(TileComp *tc, int layer, int r, int pi,
                             const uint8_t *buf, size_t len, size_t *pos_io,
                             uint8_t scod) {
    if (r > tc->nlevels || !tc->res) return A_OK;
    Resolution *res = &tc->res[r];
    if (!res->precs || pi < 0 || pi >= res->num_px * res->num_py) return A_OK;
    Precinct *pr = &res->precs[pi];

    size_t pos = *pos_io;
    if (pos >= len) return A_OK;  // stream truncado/terminado: dejar datos parciales

    // Marcador SOP opcional (FF 91 00 04 Ns_hi Ns_lo).
    if ((scod & JPX_SCOD_SOP) && pos + 6 <= len && buf[pos] == 0xFF && buf[pos + 1] == 0x91) {
        pos += 6;
    }

    PktBits pb;
    pb_init(&pb, buf, len, pos);
    int present = pb_bit(&pb);
    if (present < 0) {
        *pos_io = len;
        return A_OK;
    }
    if (present == 0) {
        pb_align(&pb);
        pos = pb.pos;
        if ((scod & JPX_SCOD_EPH) && pos + 2 <= len && buf[pos] == 0xFF && buf[pos + 1] == 0x92)
            pos += 2;
        *pos_io = pos;
        return A_OK;
    }

    uint8_t cbsty = tc->cod.cbsty;
    PktCbInfo *infos = NULL;
    int n_infos = 0, cap_infos = 0;
    AEstado err = A_OK;

    for (int b = 0; b < res->n_bands; b++) {
        Subband *sb = &res->bands[b];
        int ix0 = pr->cix0[b], ix1 = pr->cix1[b];
        int iy0 = pr->ciy0[b], iy1 = pr->ciy1[b];
        if (!sb->cblks || ix1 <= ix0 || iy1 <= iy0) continue;

        for (int cy = iy0; cy < iy1; cy++) {
            for (int cx = ix0; cx < ix1; cx++) {
                Cblk *cb = &sb->cblks[cy * sb->num_cbx + cx];
                int inc = 0;
                if (!cb->included) {
                    int v = tt_decode(&pr->incl[b], &pb, cx - ix0, cy - iy0, layer + 1);
                    if (v < 0) {
                        *pos_io = len;
                        free(infos);
                        return A_OK;
                    }
                    if (v <= layer) {
                        int z = tt_decode(&pr->zbp[b], &pb, cx - ix0, cy - iy0, 999);
                        if (z < 0) {
                            *pos_io = len;
                            free(infos);
                            return A_OK;
                        }
                        cb->included = 1;
                        cb->zero_bp = z;
                        inc = 1;
                    }
                } else {
                    inc = pb_bit(&pb);
                    if (inc < 0) {
                        *pos_io = len;
                        free(infos);
                        return A_OK;
                    }
                }
                if (!inc) continue;

                int np = decode_num_passes(&pb);
                if (np <= 0) {
                    *pos_io = len;
                    free(infos);
                    return A_OK;
                }
                for (;;) {
                    int bit = pb_bit(&pb);
                    if (bit < 0) {
                        *pos_io = len;
                        free(infos);
                        return A_OK;
                    }
                    if (bit == 0) break;
                    cb->lblock++;
                    if (cb->lblock > 30) {
                        free(infos);
                        return A_ERR_FORMATO;
                    }
                }

                if (n_infos == cap_infos) {
                    int ncap = cap_infos ? cap_infos * 2 : 16;
                    PktCbInfo *ni = a_realloc(infos, (size_t)ncap * sizeof(PktCbInfo));
                    if (!ni) {
                        free(infos);
                        return A_ERR_MEMORIA;
                    }
                    infos = ni;
                    cap_infos = ncap;
                }
                PktCbInfo *inf = &infos[n_infos++];
                memset(inf, 0, sizeof *inf);
                inf->cb = cb;
                inf->num_passes = np;

                // Dividir las `np` pasadas en segmentos según TERMALL / BYPASS.
                int cur_p = cb->total_passes;
                int rem = np;
                while (rem > 0) {
                    int seg_np = 0;
                    int raw = pass_is_raw(cur_p, cbsty);
                    int is_new = (cur_p == 0) || pass_ends_segment(cur_p - 1, cbsty);
                    while (rem > 0) {
                        seg_np++;
                        int ended = pass_ends_segment(cur_p, cbsty);
                        cur_p++;
                        rem--;
                        if (ended) break;
                    }
                    int nbits = cb->lblock + floor_log2_u32((uint32_t)seg_np);
                    if (nbits > 30) {
                        free(infos);
                        return A_ERR_FORMATO;
                    }
                    int slen = pb_bits(&pb, nbits);
                    if (slen < 0) {
                        *pos_io = len;
                        free(infos);
                        return A_OK;
                    }
                    if (inf->n_segs >= 165) {
                        free(infos);
                        return A_ERR_FORMATO;
                    }
                    inf->seg_passes[inf->n_segs] = seg_np;
                    inf->seg_len[inf->n_segs] = slen;
                    inf->seg_raw[inf->n_segs] = raw;
                    inf->seg_new[inf->n_segs] = is_new;
                    inf->n_segs++;
                }
                cb->total_passes += np;
            }
        }
    }

    pb_align(&pb);
    pos = pb.pos;
    if ((scod & JPX_SCOD_EPH) && pos + 2 <= len && buf[pos] == 0xFF && buf[pos + 1] == 0x92)
        pos += 2;

    for (int i = 0; i < n_infos; i++) {
        PktCbInfo *inf = &infos[i];
        for (int s = 0; s < inf->n_segs; s++) {
            size_t slen = (size_t)inf->seg_len[s];
            if (slen > len - pos) {
                err = A_OK;  // truncado: decodificar lo ya recibido
                *pos_io = len;
                free(infos);
                return err;
            }
            err = cblk_push_chunk(inf->cb, inf->seg_passes[s], inf->seg_raw[s],
                                  buf + pos, slen, inf->seg_new[s]);
            if (err != A_OK) {
                free(infos);
                return err;
            }
            pos += slen;
        }
    }

    free(infos);
    *pos_io = pos;
    return A_OK;
}

typedef struct {
    int64_t x, y;
} Anchor;

static int cmp_anchor(const void *a, const void *b) {
    const Anchor *pa = (const Anchor *)a;
    const Anchor *pb = (const Anchor *)b;
    if (pa->y != pb->y) return pa->y < pb->y ? -1 : 1;
    if (pa->x != pb->x) return pa->x < pb->x ? -1 : 1;
    return 0;
}

static AEstado decode_tile_packets(const J2kInfo *info, const HeaderState *th,
                                   TileComp *tcs, const uint8_t *buf, size_t len) {
    CodParams def = th->has_cod ? th->cod : info->main_hdr.cod;
    uint8_t scod = def.scod;
    int nlayers = def.nlayers;
    int max_res = 0;
    for (int c = 0; c < info->csiz; c++) {
        if (tcs[c].nlevels + 1 > max_res) max_res = tcs[c].nlevels + 1;
    }

    // Construir lista de rangos de progresión (POC o orden único de COD).
    PocEnt ranges[JPX_MAX_POC + 1];
    int n_ranges = 0;
    if (th->n_poc > 0) {
        for (int i = 0; i < th->n_poc; i++) ranges[n_ranges++] = th->poc[i];
    } else if (info->main_hdr.n_poc > 0) {
        for (int i = 0; i < info->main_hdr.n_poc; i++) ranges[n_ranges++] = info->main_hdr.poc[i];
    } else {
        ranges[0].rs = 0;
        ranges[0].cs_start = 0;
        ranges[0].lye = nlayers;
        ranges[0].re = max_res;
        ranges[0].ce = info->csiz;
        ranges[0].prog = def.prog;
        n_ranges = 1;
    }

    // Registro de paquetes ya visitados cuando POC solapa rangos.
    size_t pos = 0;
    // ponytail: límite de 1 MiB de entradas de anclaje por tesela; se ordenan con qsort.
    Anchor *anchors = NULL;
    int cap_anchors = 0;

    for (int ri = 0; ri < n_ranges && pos < len; ri++) {
        PocEnt *pe = &ranges[ri];
        int rs = clamp_int(pe->rs, 0, max_res);
        int re = clamp_int(pe->re, 0, max_res);
        int cs = clamp_int(pe->cs_start, 0, info->csiz);
        int ce = clamp_int(pe->ce, 0, info->csiz);
        int lye = clamp_int(pe->lye, 0, nlayers);

        if (pe->prog == JPX_PROG_LRCP) {
            for (int l = 0; l < lye && pos < len; l++) {
                for (int r = rs; r < re && pos < len; r++) {
                    for (int c = cs; c < ce && pos < len; c++) {
                        if (r > tcs[c].nlevels || !tcs[c].res) continue;
                        Resolution *res = &tcs[c].res[r];
                        int np = res->num_px * res->num_py;
                        for (int pi = 0; pi < np && pos < len; pi++) {
                            AEstado st = decode_packet(&tcs[c], l, r, pi, buf, len, &pos, scod);
                            if (st != A_OK) { free(anchors); return st; }
                        }
                    }
                }
            }
        } else if (pe->prog == JPX_PROG_RLCP) {
            for (int r = rs; r < re && pos < len; r++) {
                for (int l = 0; l < lye && pos < len; l++) {
                    for (int c = cs; c < ce && pos < len; c++) {
                        if (r > tcs[c].nlevels || !tcs[c].res) continue;
                        Resolution *res = &tcs[c].res[r];
                        int np = res->num_px * res->num_py;
                        for (int pi = 0; pi < np && pos < len; pi++) {
                            AEstado st = decode_packet(&tcs[c], l, r, pi, buf, len, &pos, scod);
                            if (st != A_OK) { free(anchors); return st; }
                        }
                    }
                }
            }
        } else if (pe->prog == JPX_PROG_RPCL) {
            for (int r = rs; r < re && pos < len; r++) {
                int na = 0;
                for (int c = cs; c < ce; c++) {
                    if (r > tcs[c].nlevels || !tcs[c].res) continue;
                    Resolution *res = &tcs[c].res[r];
                    int np = res->num_px * res->num_py;
                    if (na + np > cap_anchors) {
                        int ncap = (na + np) * 2;
                        if (ncap < 64) ncap = 64;
                        Anchor *na_ptr = a_realloc(anchors, (size_t)ncap * sizeof(Anchor));
                        if (!na_ptr) { free(anchors); return A_ERR_MEMORIA; }
                        anchors = na_ptr;
                        cap_anchors = ncap;
                    }
                    for (int pi = 0; pi < np; pi++) {
                        anchors[na].x = res->precs[pi].ax;
                        anchors[na].y = res->precs[pi].ay;
                        na++;
                    }
                }
                if (na == 0) continue;
                qsort(anchors, (size_t)na, sizeof(Anchor), cmp_anchor);
                int uniq = 0;
                for (int i = 0; i < na; i++) {
                    if (uniq == 0 || anchors[i].x != anchors[uniq - 1].x ||
                        anchors[i].y != anchors[uniq - 1].y) {
                        anchors[uniq++] = anchors[i];
                    }
                }
                for (int ai = 0; ai < uniq && pos < len; ai++) {
                    int64_t ax = anchors[ai].x, ay = anchors[ai].y;
                    for (int c = cs; c < ce && pos < len; c++) {
                        if (r > tcs[c].nlevels || !tcs[c].res) continue;
                        Resolution *res = &tcs[c].res[r];
                        int np = res->num_px * res->num_py;
                        for (int pi = 0; pi < np && pos < len; pi++) {
                            if (res->precs[pi].ax == ax && res->precs[pi].ay == ay) {
                                for (int l = 0; l < lye && pos < len; l++) {
                                    AEstado st = decode_packet(&tcs[c], l, r, pi, buf, len, &pos, scod);
                                    if (st != A_OK) { free(anchors); return st; }
                                }
                            }
                        }
                    }
                }
            }
        } else if (pe->prog == JPX_PROG_PCRL || pe->prog == JPX_PROG_CPRL) {
            int c_outer = (pe->prog == JPX_PROG_CPRL);
            int c_loops = c_outer ? (ce - cs) : 1;
            for (int co = 0; co < c_loops && pos < len; co++) {
                int c0 = c_outer ? (cs + co) : cs;
                int c1 = c_outer ? (c0 + 1) : ce;
                int na = 0;
                for (int c = c0; c < c1; c++) {
                    for (int r = rs; r < re; r++) {
                        if (r > tcs[c].nlevels || !tcs[c].res) continue;
                        Resolution *res = &tcs[c].res[r];
                        int np = res->num_px * res->num_py;
                        if (na + np > cap_anchors) {
                            int ncap = (na + np) * 2;
                            if (ncap < 64) ncap = 64;
                            Anchor *na_ptr = a_realloc(anchors, (size_t)ncap * sizeof(Anchor));
                            if (!na_ptr) { free(anchors); return A_ERR_MEMORIA; }
                            anchors = na_ptr;
                            cap_anchors = ncap;
                        }
                        for (int pi = 0; pi < np; pi++) {
                            anchors[na].x = res->precs[pi].ax;
                            anchors[na].y = res->precs[pi].ay;
                            na++;
                        }
                    }
                }
                if (na == 0) continue;
                qsort(anchors, (size_t)na, sizeof(Anchor), cmp_anchor);
                int uniq = 0;
                for (int i = 0; i < na; i++) {
                    if (uniq == 0 || anchors[i].x != anchors[uniq - 1].x ||
                        anchors[i].y != anchors[uniq - 1].y) {
                        anchors[uniq++] = anchors[i];
                    }
                }
                for (int ai = 0; ai < uniq && pos < len; ai++) {
                    int64_t ax = anchors[ai].x, ay = anchors[ai].y;
                    for (int c = c0; c < c1 && pos < len; c++) {
                        for (int r = rs; r < re && pos < len; r++) {
                            if (r > tcs[c].nlevels || !tcs[c].res) continue;
                            Resolution *res = &tcs[c].res[r];
                            int np = res->num_px * res->num_py;
                            for (int pi = 0; pi < np && pos < len; pi++) {
                                if (res->precs[pi].ax == ax && res->precs[pi].ay == ay) {
                                    for (int l = 0; l < lye && pos < len; l++) {
                                        AEstado st = decode_packet(&tcs[c], l, r, pi, buf, len, &pos, scod);
                                        if (st != A_OK) { free(anchors); return st; }
                                    }
                                }
                            }
                        }
                    }
                }
            }
        }
    }
    free(anchors);
    return A_OK;
}

// ================================================================
// Tier-1 EBCOT (ISO/IEC 15444-1 Anexo D)
// ================================================================

enum {
    F_SIG = 0x01,
    F_SIGN = 0x02,
    F_VISIT = 0x04,
    F_REF = 0x08,
};

static inline int zc_ctx(const uint8_t *f, int stride, int orient, int vc_last_row) {
    uint8_t n_w = f[-1];
    uint8_t n_e = f[1];
    uint8_t n_n = f[-stride];
    uint8_t n_s = vc_last_row ? 0 : f[stride];
    uint8_t n_nw = f[-stride - 1];
    uint8_t n_ne = f[-stride + 1];
    uint8_t n_sw = vc_last_row ? 0 : f[stride - 1];
    uint8_t n_se = vc_last_row ? 0 : f[stride + 1];

    int h = (n_w & F_SIG) + (n_e & F_SIG);
    int v = (n_n & F_SIG) + (n_s & F_SIG);
    int d = (n_nw & F_SIG) + (n_ne & F_SIG) + (n_sw & F_SIG) + (n_se & F_SIG);

    if (orient == 3) {  // HH
        int hv = h + v;
        if (d >= 3) return 8;
        if (d == 2) return (hv >= 1) ? 7 : 6;
        if (d == 1) return (hv >= 2) ? 5 : ((hv == 1) ? 4 : 3);
        return (hv >= 2) ? 2 : ((hv == 1) ? 1 : 0);
    }
    if (orient == 1) {  // HL: intercambia h y v (ISO Tabla D.1: HL usa v como primario; LL/LH usan h)
        int tmp = h;
        h = v;
        v = tmp;
    }
    if (h == 2) return 8;
    if (h == 1) {
        if (v >= 1) return 7;
        if (d >= 1) return 6;
        return 5;
    }
    if (v == 2) return 4;
    if (v == 1) return 3;
    if (d >= 2) return 2;
    if (d == 1) return 1;
    return 0;
}

static inline int has_sig_neighbor(const uint8_t *f, int stride, int vc_last_row) {
    if ((f[-1] | f[1] | f[-stride] | f[-stride - 1] | f[-stride + 1]) & F_SIG)
        return 1;
    if (!vc_last_row && ((f[stride] | f[stride - 1] | f[stride + 1]) & F_SIG))
        return 1;
    return 0;
}

static inline int sc_contrib(uint8_t fl) {
    if (!(fl & F_SIG)) return 0;
    return (fl & F_SIGN) ? -1 : 1;
}

// ISO Tabla D.2 & D.3: devuelve contexto SC (9..13) y bit XOR de signo.
static inline int sc_ctx(const uint8_t *f, int stride, int vc_last_row, int *out_xor) {
    int h = sc_contrib(f[-1]) + sc_contrib(f[1]);
    int v = sc_contrib(f[-stride]) + (vc_last_row ? 0 : sc_contrib(f[stride]));
    if (h > 1) h = 1;
    if (h < -1) h = -1;
    if (v > 1) v = 1;
    if (v < -1) v = -1;
    int xor_b = 0;
    if (h < 0 || (h == 0 && v < 0)) {
        h = -h;
        v = -v;
        xor_b = 1;
    }
    *out_xor = xor_b;
    if (h == 1) {
        if (v == 1) return 13;
        if (v == 0) return 12;
        return 11;
    }
    return (v == 1) ? 10 : 9;
}

static void t1_sigprop(uint32_t *mag, uint8_t *flags, int w, int h, int stride,
                       int orient, uint32_t one, uint32_t half, uint8_t cbsty,
                       MqDec *mq, RawBits *rb, int is_raw) {
    const int vert_causal = (cbsty & JPX_CBSTY_VERT_CAUSAL) != 0;
    for (int y0 = 0; y0 < h; y0 += 4) {
        int full = (y0 + 4 <= h);
        int y1 = full ? (y0 + 4) : h;
        uint8_t *frow = flags + (y0 + 1) * stride + 1;
        uint32_t *mrow = mag + y0 * w;
        for (int x = 0; x < w; x++) {
            uint8_t *f = frow + x;
            if (full) {
                uint8_t *f1 = f + stride;
                uint8_t *f2 = f1 + stride;
                uint8_t *f3 = f2 + stride;
                uint8_t any = f[-stride - 1] | f[-stride] | f[-stride + 1] |
                              f[-1] | f[0] | f[1] |
                              f1[-1] | f1[0] | f1[1] |
                              f2[-1] | f2[0] | f2[1] |
                              f3[-1] | f3[0] | f3[1];
                if (!vert_causal) any |= f3[stride - 1] | f3[stride] | f3[stride + 1];
                if (!(any & F_SIG)) continue;
            }
            uint32_t *mp = mrow + x;
            for (int y = y0; y < y1; y++, f += stride, mp += w) {
                if (*f & F_SIG) continue;
                int vc = vert_causal && (y == y0 + 3);
                if (!has_sig_neighbor(f, stride, vc)) continue;
                int bit = is_raw ? raw_bit(rb) : mq_decode(mq, zc_ctx(f, stride, orient, vc));
                *f |= F_VISIT;
                if (bit) {
                    int sbit;
                    if (is_raw) {
                        sbit = raw_bit(rb);
                    } else {
                        int xorb = 0;
                        int ctx = sc_ctx(f, stride, vc, &xorb);
                        sbit = mq_decode(mq, ctx) ^ xorb;
                    }
                    *f |= (uint8_t)(F_SIG | (sbit ? F_SIGN : 0));
                    *mp = one | half;
                }
            }
        }
    }
}

static void t1_magref(uint32_t *mag, uint8_t *flags, int w, int h, int stride,
                      uint32_t one, uint32_t half, uint8_t cbsty,
                      MqDec *mq, RawBits *rb, int is_raw) {
    const int vert_causal = (cbsty & JPX_CBSTY_VERT_CAUSAL) != 0;
    for (int y0 = 0; y0 < h; y0 += 4) {
        int full = (y0 + 4 <= h);
        int y1 = full ? (y0 + 4) : h;
        uint8_t *frow = flags + (y0 + 1) * stride + 1;
        uint32_t *mrow = mag + y0 * w;
        for (int x = 0; x < w; x++) {
            uint8_t *f = frow + x;
            if (full && !((f[0] | f[stride] | f[2 * stride] | f[3 * stride]) & F_SIG))
                continue;
            uint32_t *mp = mrow + x;
            for (int y = y0; y < y1; y++, f += stride, mp += w) {
                if (!(*f & F_SIG) || (*f & F_VISIT)) continue;
                int bit;
                if (is_raw) {
                    bit = raw_bit(rb);
                } else {
                    int vc = vert_causal && (y == y0 + 3);
                    int ctx;
                    if (*f & F_REF) ctx = 16;
                    else ctx = has_sig_neighbor(f, stride, vc) ? 15 : 14;
                    bit = mq_decode(mq, ctx);
                }
                *f |= F_REF;
                uint32_t m = *mp;
                *mp = (m & ~one) | (bit ? one : 0u) | half;
            }
        }
    }
}

static void t1_cleanup(uint32_t *mag, uint8_t *flags, int w, int h, int stride,
                       int orient, uint32_t one, uint32_t half, uint8_t cbsty,
                       MqDec *mq) {
    const int vert_causal = (cbsty & JPX_CBSTY_VERT_CAUSAL) != 0;
    for (int y0 = 0; y0 < h; y0 += 4) {
        int full = (y0 + 4 <= h);
        int y1 = full ? (y0 + 4) : h;
        uint8_t *frow = flags + (y0 + 1) * stride + 1;
        uint32_t *mrow = mag + y0 * w;
        for (int x = 0; x < w; x++) {
            int y = y0;
            uint8_t *f0 = frow + x;
            int can_rlc = 0;
            if (full) {
                uint8_t *f1 = f0 + stride;
                uint8_t *f2 = f1 + stride;
                uint8_t *f3 = f2 + stride;
                uint8_t center = f0[0] | f1[0] | f2[0] | f3[0];
                if ((center & (F_SIG | F_VISIT)) == 0) {
                    uint8_t sides = f0[-stride - 1] | f0[-stride] | f0[-stride + 1] |
                                    f0[-1] | f0[1] |
                                    f1[-1] | f1[1] |
                                    f2[-1] | f2[1] |
                                    f3[-1] | f3[1];
                    if (!vert_causal) sides |= f3[stride - 1] | f3[stride] | f3[stride + 1];
                    can_rlc = (sides & F_SIG) == 0;
                }
            }
            if (can_rlc) {
                int rlc = mq_decode(mq, 17);
                if (!rlc) continue;
                int pos = (mq_decode(mq, 18) << 1) | mq_decode(mq, 18);
                y = y0 + pos;
                uint8_t *f = f0 + pos * stride;
                int vc = vert_causal && (pos == 3);
                int xorb = 0;
                int sctx = sc_ctx(f, stride, vc, &xorb);
                int sbit = mq_decode(mq, sctx) ^ xorb;
                *f |= (uint8_t)(F_SIG | (sbit ? F_SIGN : 0));
                mrow[pos * w + x] = one | half;
                y++;
            }
            uint8_t *f = f0 + (y - y0) * stride;
            uint32_t *mp = mrow + (y - y0) * w + x;
            for (; y < y1; y++, f += stride, mp += w) {
                if (*f & (F_SIG | F_VISIT)) {
                    *f &= (uint8_t)~F_VISIT;
                    continue;
                }
                int vc = vert_causal && (y == y0 + 3);
                int bit = mq_decode(mq, zc_ctx(f, stride, orient, vc));
                if (bit) {
                    int xorb = 0;
                    int sctx = sc_ctx(f, stride, vc, &xorb);
                    int sbit = mq_decode(mq, sctx) ^ xorb;
                    *f |= (uint8_t)(F_SIG | (sbit ? F_SIGN : 0));
                    *mp = one | half;
                }
            }
        }
    }
    if (cbsty & JPX_CBSTY_SEGSYM) {
        (void)mq_decode(mq, 18);
        (void)mq_decode(mq, 18);
        (void)mq_decode(mq, 18);
        (void)mq_decode(mq, 18);
    }
}

// Reconstruye un bloque de código en el búfer del componente (int32 o float).
static AEstado decode_cblk(const Cblk *cb, const Subband *sb, uint8_t cbsty,
                           int is_53, int bpc, int64_t comp_w,
                           int32_t *dst_i, float *dst_f,
                           uint32_t **mag_buf, uint8_t **flg_buf, size_t *cap_cb,
                           uint8_t **seg_buf, size_t *cap_seg) {
    if (cb->total_passes <= 0 || cb->n_segs <= 0) return A_OK;
    int w = (int)(cb->x1 - cb->x0);
    int h = (int)(cb->y1 - cb->y0);
    if (w <= 0 || h <= 0) return A_OK;

    int stride = w + 2;
    size_t n_pix = (size_t)w * (size_t)h;
    size_t n_flg = (size_t)(h + 2) * (size_t)stride;
    if (n_flg > *cap_cb) {
        uint32_t *nm = a_realloc(*mag_buf, n_flg * sizeof(uint32_t));
        if (!nm) return A_ERR_MEMORIA;
        *mag_buf = nm;
        uint8_t *nf = a_realloc(*flg_buf, n_flg);
        if (!nf) return A_ERR_MEMORIA;
        *flg_buf = nf;
        *cap_cb = n_flg;
    }
    uint32_t *mag = *mag_buf;
    uint8_t *flags = *flg_buf;
    memset(mag, 0, n_pix * sizeof(uint32_t));
    memset(flags, 0, n_flg);

    int mb = sb->guard + sb->expn - 1;
    if (mb < 0) mb = 0;
    int num_bps = mb + sb->roishift;
    if (num_bps > 30) num_bps = 30;
    int bp = num_bps - 1 - cb->zero_bp;
    if (bp < 0) return A_OK;

    MqDec mq;
    RawBits rb = {0};
    mq_reset_contexts(&mq);

    int pass_idx = 0;
    int pass_type = 2;  // La pasada 0 es siempre Cleanup.
    for (int s = 0; s < cb->n_segs; s++) {
        CbSeg *seg = &cb->segs[s];
        size_t total_len = 0;
        for (int k = 0; k < seg->n_chunks; k++) total_len += seg->chunks[k].len;

        const uint8_t *sptr = NULL;
        if (seg->n_chunks == 1) {
            sptr = seg->chunks[0].ptr;
        } else if (total_len > 0) {
            if (total_len > JPX_MAX_BYTES) return A_ERR_LIMITE;
            if (total_len > *cap_seg) {
                uint8_t *nb = a_realloc(*seg_buf, total_len);
                if (!nb) return A_ERR_MEMORIA;
                *seg_buf = nb;
                *cap_seg = total_len;
            }
            size_t off = 0;
            for (int k = 0; k < seg->n_chunks; k++) {
                memcpy(*seg_buf + off, seg->chunks[k].ptr, seg->chunks[k].len);
                off += seg->chunks[k].len;
            }
            sptr = *seg_buf;
        }

        if (seg->is_raw) raw_init(&rb, sptr, total_len);
        else mq_init(&mq, sptr, total_len);

        for (int p = 0; p < seg->num_passes; p++) {
            if (bp < 0) break;
            uint32_t one = 1u << (bp + 1);
            uint32_t half = 1u << bp;

            if (pass_type == 0) {
                t1_sigprop(mag, flags, w, h, stride, sb->orient, one, half,
                           cbsty, &mq, &rb, seg->is_raw);
            } else if (pass_type == 1) {
                t1_magref(mag, flags, w, h, stride, one, half, cbsty,
                          &mq, &rb, seg->is_raw);
            } else {
                t1_cleanup(mag, flags, w, h, stride, sb->orient, one, half,
                           cbsty, &mq);
                bp--;
            }

            if (cbsty & JPX_CBSTY_RESET) mq_reset_contexts(&mq);
            pass_idx++;
            pass_type = (pass_type + 1) % 3;
        }
    }

    // Calcular paso de decuantización para 9-7.
    float delta = 1.0f;
    if (!is_53) {
        int gain = (sb->orient == 0) ? 0 : ((sb->orient == 3) ? 2 : 1);
        int rb_bits = bpc + gain;
        delta = ldexpf(1.0f + (float)sb->mant / 2048.0f, rb_bits - sb->expn);
    }

    int64_t sb_dx = sb->x0;
    int64_t sb_dy = sb->y0;
    // Calcular desplazamiento de banda dentro del búfer del componente.
    // En la disposición Mallat recursiva:
    //   LL está en (0, 0), HL en (w_ll, 0), LH en (0, h_ll), HH en (w_ll, h_ll).
    // Para cada banda `sb` en `res`:
    //   base_x = (orient==1||orient==3) ? (res_prev_w) : 0
    //   base_y = (orient==2||orient==3) ? (res_prev_h) : 0
    // El llamante ya suma base_x, base_y a dst_i/dst_f antes de llamar.
    for (int y = 0; y < h; y++) {
        int64_t oy = cb->y0 - sb_dy + y;
        for (int x = 0; x < w; x++) {
            uint32_t raw = mag[y * w + x];
            if (raw == 0) continue;
            uint8_t sgn = flags[(y + 1) * stride + (x + 1)] & F_SIGN;

            // Desplazamiento inverso ROI (Maxshift, ISO Anexo H.1).
            if (sb->roishift > 0 && mb >= 0 && mb < 30) {
                uint32_t thresh = 1u << (mb + 1);
                if (raw >= thresh) raw >>= sb->roishift;
            }

            int64_t ox = cb->x0 - sb_dx + x;
            if (is_53) {
                int32_t v = (int32_t)(raw >> 1);
                dst_i[oy * comp_w + ox] = sgn ? -v : v;
            } else {
                float v = (float)raw * 0.5f * delta;
                dst_f[oy * comp_w + ox] = sgn ? -v : v;
            }
        }
    }
    (void)pass_idx;
    return A_OK;
}

// ================================================================
// Transformada Wavelet Inversa (5-3 reversible y 9-7 irreversible)
// ================================================================

static void idwt_1d_53(int32_t *line, int n, int cas, int32_t *tmp) {
    if (n <= 0) return;
    if (n == 1) {
        if (cas) line[0] = floordiv_pow2_i32(line[0], 1);
        return;
    }
    int sn = (n + 1 - cas) >> 1;  // número de muestras lowpass
    int dn = n - sn;              // número de muestras highpass

    // Desintercalar: L está en [0..sn-1], H en [sn..n-1].
    for (int i = 0; i < sn; i++) tmp[2 * i + cas] = line[i];
    for (int i = 0; i < dn; i++) tmp[2 * i + (1 - cas)] = line[sn + i];

    // Paso 1: actualizar pares (even).
    for (int i = cas; i < n; i += 2) {
        int32_t hm = (i - 1 >= 0) ? tmp[i - 1] : tmp[i + 1];
        int32_t hp = (i + 1 < n) ? tmp[i + 1] : tmp[i - 1];
        tmp[i] -= floordiv_pow2_i32((int64_t)hm + hp + 2, 2);
    }
    // Paso 2: predecir impares (odd).
    for (int i = 1 - cas; i < n; i += 2) {
        int32_t lm = (i - 1 >= 0) ? tmp[i - 1] : tmp[i + 1];
        int32_t lp = (i + 1 < n) ? tmp[i + 1] : tmp[i - 1];
        tmp[i] += floordiv_pow2_i32((int64_t)lm + lp, 1);
    }
    memcpy(line, tmp, (size_t)n * sizeof(int32_t));
}

static inline void lift_step_97(float *tmp, int n, int par, float coeff) {
    int i;
    if (par == 0) {
        tmp[0] -= coeff * (tmp[1] + tmp[1]);
        i = 2;
    } else {
        i = 1;
    }
    for (; i + 1 < n; i += 2) {
        tmp[i] -= coeff * (tmp[i - 1] + tmp[i + 1]);
    }
    if (i == n - 1) {
        tmp[i] -= coeff * (tmp[i - 1] + tmp[i - 1]);
    }
}

static void idwt_1d_97(float *line, int n, int cas, float *tmp) {
    if (n <= 0) return;
    if (n == 1) {
        if (cas) line[0] *= 0.5f;
        return;
    }
    static const float alpha = -1.586134342059924f;
    static const float beta  = -0.052980118572961f;
    static const float gamma =  0.882911075530934f;
    static const float delta =  0.443506852043971f;
    static const float K     =  1.230174104914001f;
    static const float invK  =  0.812893066115961f;

    int sn = (n + 1 - cas) >> 1;
    int dn = n - sn;

    for (int i = 0; i < sn; i++) tmp[2 * i + cas] = line[i] * K;
    for (int i = 0; i < dn; i++) tmp[2 * i + (1 - cas)] = line[sn + i] * invK;

    lift_step_97(tmp, n, cas, delta);
    lift_step_97(tmp, n, 1 - cas, gamma);
    lift_step_97(tmp, n, cas, beta);
    lift_step_97(tmp, n, 1 - cas, alpha);
    memcpy(line, tmp, (size_t)n * sizeof(float));
}

static AEstado idwt_2d_53(int32_t *buf, int stride, const TileComp *tc, int max_r) {
    int max_dim = (int)i64_max(tc->res[max_r].x1 - tc->res[max_r].x0,
                               tc->res[max_r].y1 - tc->res[max_r].y0);
    if (max_dim <= 0) return A_OK;
    int32_t *line = a_malloc((size_t)max_dim * 8u * sizeof(int32_t));
    int32_t *tmp = a_malloc((size_t)max_dim * sizeof(int32_t));
    if (!line || !tmp) {
        free(line);
        free(tmp);
        return A_ERR_MEMORIA;
    }
    for (int r = 1; r <= max_r; r++) {
        Resolution *res = &tc->res[r];
        int rw = (int)(res->x1 - res->x0);
        int rh = (int)(res->y1 - res->y0);
        if (rw <= 0 || rh <= 0) continue;
        int cash = (int)(res->x0 & 1);
        int casv = (int)(res->y0 & 1);
        for (int y = 0; y < rh; y++) idwt_1d_53(buf + (size_t)y * (size_t)stride, rw, cash, tmp);
        for (int x0 = 0; x0 < rw; x0 += 8) {
            int nx = (rw - x0 < 8) ? (rw - x0) : 8;
            for (int y = 0; y < rh; y++) {
                const int32_t *src = buf + (size_t)y * (size_t)stride + x0;
                for (int k = 0; k < nx; k++) line[(size_t)k * (size_t)rh + (size_t)y] = src[k];
            }
            for (int k = 0; k < nx; k++)
                idwt_1d_53(line + (size_t)k * (size_t)rh, rh, casv, tmp);
            for (int y = 0; y < rh; y++) {
                int32_t *dst = buf + (size_t)y * (size_t)stride + x0;
                for (int k = 0; k < nx; k++) dst[k] = line[(size_t)k * (size_t)rh + (size_t)y];
            }
        }
    }
    free(line);
    free(tmp);
    return A_OK;
}

static AEstado idwt_2d_97(float *buf, int stride, const TileComp *tc, int max_r) {
    int max_dim = (int)i64_max(tc->res[max_r].x1 - tc->res[max_r].x0,
                               tc->res[max_r].y1 - tc->res[max_r].y0);
    if (max_dim <= 0) return A_OK;
    float *line = a_malloc((size_t)max_dim * 8u * sizeof(float));
    float *tmp = a_malloc((size_t)max_dim * sizeof(float));
    if (!line || !tmp) {
        free(line);
        free(tmp);
        return A_ERR_MEMORIA;
    }
    for (int r = 1; r <= max_r; r++) {
        Resolution *res = &tc->res[r];
        int rw = (int)(res->x1 - res->x0);
        int rh = (int)(res->y1 - res->y0);
        if (rw <= 0 || rh <= 0) continue;
        int cash = (int)(res->x0 & 1);
        int casv = (int)(res->y0 & 1);
        for (int y = 0; y < rh; y++) idwt_1d_97(buf + (size_t)y * (size_t)stride, rw, cash, tmp);
        for (int x0 = 0; x0 < rw; x0 += 8) {
            int nx = (rw - x0 < 8) ? (rw - x0) : 8;
            for (int y = 0; y < rh; y++) {
                const float *src = buf + (size_t)y * (size_t)stride + x0;
                for (int k = 0; k < nx; k++) line[(size_t)k * (size_t)rh + (size_t)y] = src[k];
            }
            for (int k = 0; k < nx; k++)
                idwt_1d_97(line + (size_t)k * (size_t)rh, rh, casv, tmp);
            for (int y = 0; y < rh; y++) {
                float *dst = buf + (size_t)y * (size_t)stride + x0;
                for (int k = 0; k < nx; k++) dst[k] = line[(size_t)k * (size_t)rh + (size_t)y];
            }
        }
    }
    free(line);
    free(tmp);
    return A_OK;
}

// ================================================================
// Reconstrucción de componente (Tier-1 + IDWT en paralelo) y salida de color
// ================================================================

typedef struct {
    const Cblk *cb;
    const Subband *sb;
    uint8_t cbsty;
    int is_53;
    int bpc;
    int64_t comp_w;
    int32_t *dst_i;
    float *dst_f;
} CblkJob;

typedef struct {
    uint32_t *mag_buf;
    uint8_t *flg_buf;
    size_t cap_cb;
    uint8_t *seg_buf;
    size_t cap_seg;
} CblkScratch;

typedef struct {
    const CblkJob *jobs;
    CblkScratch *scratches;
    int n_scratch;
    _Atomic int err;
} CblkPoolCtx;

static void cblk_pool_worker(void *vctx, int i, int n) {
    (void)n;
    CblkPoolCtx *ctx = vctx;
    if (atomic_load_explicit(&ctx->err, memory_order_relaxed) != (int)A_OK) return;
    int tid = pool_hilo();
    if (tid < 0 || tid >= ctx->n_scratch) tid = 0;
    CblkScratch *sc = &ctx->scratches[tid];
    const CblkJob *j = &ctx->jobs[i];
    AEstado st = decode_cblk(j->cb, j->sb, j->cbsty, j->is_53, j->bpc, j->comp_w,
                             j->dst_i, j->dst_f,
                             &sc->mag_buf, &sc->flg_buf, &sc->cap_cb,
                             &sc->seg_buf, &sc->cap_seg);
    if (st != A_OK) {
        int exp = (int)A_OK;
        atomic_compare_exchange_strong(&ctx->err, &exp, (int)st);
    }
}

typedef struct {
    const TileComp *tcs;
    const int *tc_max_r;
    int32_t **ci;
    float **cf;
    const int *c53;
    _Atomic int err;
} IdwtPoolCtx;

static void idwt_pool_worker(void *vctx, int c, int n) {
    (void)n;
    IdwtPoolCtx *ctx = vctx;
    if (atomic_load_explicit(&ctx->err, memory_order_relaxed) != (int)A_OK) return;
    int mr = ctx->tc_max_r[c];
    if (!ctx->tcs[c].res || mr < 0) return;
    if (ctx->c53[c] ? !ctx->ci[c] : !ctx->cf[c]) return;
    int64_t cw = ctx->tcs[c].res[mr].x1 - ctx->tcs[c].res[mr].x0;
    if (cw <= 0) return;
    AEstado st = ctx->c53[c] ? idwt_2d_53(ctx->ci[c], (int)cw, &ctx->tcs[c], mr)
                             : idwt_2d_97(ctx->cf[c], (int)cw, &ctx->tcs[c], mr);
    if (st != A_OK) {
        int exp = (int)A_OK;
        atomic_compare_exchange_strong(&ctx->err, &exp, (int)st);
    }
}

static AEstado alloc_tile_comp_buf(const TileComp *tc, int max_r,
                                   int32_t **out_i, float **out_f, int *out_is53) {
    if (!tc->res || tc->nlevels < 0 || max_r < 0 || max_r > tc->nlevels) return A_OK;
    int64_t cw = tc->res[max_r].x1 - tc->res[max_r].x0;
    int64_t ch = tc->res[max_r].y1 - tc->res[max_r].y0;
    if (cw <= 0 || ch <= 0) return A_OK;

    int is_53 = (tc->cod.xform == 1);
    *out_is53 = is_53;
    size_t n_pix = 0, bytes = 0;
    if (mul_overflow_size((size_t)cw, (size_t)ch, &n_pix) ||
        mul_overflow_size(n_pix, 4u, &bytes) || bytes > JPX_MAX_BYTES)
        return A_ERR_LIMITE;

    if (is_53) {
        *out_i = a_calloc(n_pix, sizeof(int32_t));
        if (!*out_i) return A_ERR_MEMORIA;
    } else {
        *out_f = a_calloc(n_pix, sizeof(float));
        if (!*out_f) return A_ERR_MEMORIA;
    }
    return A_OK;
}

static inline uint8_t sample_to_u8(float v, int bpc, int sgn, int dc_shift) {
    if (bpc <= 0) return 0;
    if (bpc > 16) bpc = 16;
    float maxv = (float)((1u << bpc) - 1u);
    if (dc_shift || sgn) v += (float)(1u << (bpc - 1));
    if (v <= 0.0f) return 0;
    if (v >= maxv) return 255;
    if (bpc == 8) return (uint8_t)(v + 0.5f);
    return (uint8_t)((v * 255.0f) / maxv + 0.5f);
}

static inline float read_tc_sample(const int32_t *bi, const float *bf, int is_53,
                                   const TileComp *tc, int max_r, int64_t ref_x, int64_t ref_y,
                                   const CompSiz *cs) {
    if (!tc->res || max_r < 0 || max_r > tc->nlevels) return 0.0f;
    if (is_53 ? !bi : !bf) return 0.0f;
    int64_t rx0 = tc->res[max_r].x0;
    int64_t ry0 = tc->res[max_r].y0;
    int64_t cw = tc->res[max_r].x1 - rx0;
    int64_t ch = tc->res[max_r].y1 - ry0;
    if (cw <= 0 || ch <= 0) return 0.0f;
    // ponytail: muestreo por vecino más cercano para submuestreo XRsiz/YRsiz;
    // suficiente y sin artefactos de borde. Mejorar a bilineal si algún PDF lo exige.
    int64_t cx = floordiv_i64(ref_x, cs->xrsiz) - rx0;
    int64_t cy = floordiv_i64(ref_y, cs->yrsiz) - ry0;
    if (cx < 0) cx = 0;
    if (cy < 0) cy = 0;
    if (cx >= cw) cx = cw - 1;
    if (cy >= ch) cy = ch - 1;
    size_t idx = (size_t)cy * (size_t)cw + (size_t)cx;
    return is_53 ? (float)bi[idx] : bf[idx];
}

// Determina el número de canales de salida (1=Gray, 3=RGB, 4=CMYK).
static int resolve_out_comp(const Jp2Meta *jp2, const J2kInfo *info,
                            int chan_map[4], int is_pcol[4], int *out_sycc) {
    *out_sycc = 0;
    for (int i = 0; i < 4; i++) {
        chan_map[i] = i;
        is_pcol[i] = 0;
    }

    int src_n = info->csiz;
    if (jp2->pclr.present && jp2->n_cmap > 0) {
        src_n = jp2->n_cmap;
        for (int i = 0; i < src_n && i < 4; i++) {
            chan_map[i] = jp2->cmap[i].mtyp ? jp2->cmap[i].pcol : jp2->cmap[i].cmp;
            is_pcol[i] = jp2->cmap[i].mtyp ? 1 : 0;
        }
    }

    if (jp2->colr.present && jp2->colr.meth == 1) {
        if (jp2->colr.enumcs == 18) *out_sycc = 1;
        if (jp2->colr.enumcs == 17) return 1;
        if (jp2->colr.enumcs == 16 || jp2->colr.enumcs == 18) return 3;
        if (jp2->colr.enumcs == 12) return 4;
    }

    if (jp2->n_cdef > 0) {
        int color_cnt = 0;
        int tmp_map[4] = {0, 1, 2, 3};
        int tmp_pc[4] = {0, 0, 0, 0};
        for (int i = 0; i < jp2->n_cdef; i++) {
            if (jp2->cdef[i].typ == 0 && jp2->cdef[i].asoc >= 1 && jp2->cdef[i].asoc <= 4) {
                int slot = (int)jp2->cdef[i].asoc - 1;
                int cn = (int)jp2->cdef[i].cn;
                if (jp2->pclr.present && jp2->n_cmap > 0 && cn < jp2->n_cmap) {
                    tmp_map[slot] = jp2->cmap[cn].mtyp ? jp2->cmap[cn].pcol : jp2->cmap[cn].cmp;
                    tmp_pc[slot] = jp2->cmap[cn].mtyp ? 1 : 0;
                } else {
                    tmp_map[slot] = cn;
                }
                if (slot + 1 > color_cnt) color_cnt = slot + 1;
            }
        }
        if (color_cnt == 1 || color_cnt == 3 || color_cnt == 4) {
            for (int i = 0; i < color_cnt; i++) {
                chan_map[i] = tmp_map[i];
                is_pcol[i] = tmp_pc[i];
            }
            return color_cnt;
        }
    }

    if (src_n == 1 || src_n == 2) return 1;
    if (src_n == 3) return 3;
    return 4;
}

static void free_tiles(TileData *tiles, uint32_t num_tiles) {
    if (!tiles) return;
    for (uint32_t i = 0; i < num_tiles; i++) free(tiles[i].parts);
    free(tiles);
}

static int cmp_tpart(const void *a, const void *b) {
    const TilePart *pa = (const TilePart *)a;
    const TilePart *pb = (const TilePart *)b;
    if (pa->tpsot != pb->tpsot) return pa->tpsot < pb->tpsot ? -1 : 1;
    return 0;
}

// ================================================================
// Entrada pública
// ================================================================

static AEstado jpx_decodificar_int(const uint8_t *datos, size_t n,
                                   uint8_t **out_datos, int *out_w, int *out_h,
                                   int *out_comp, int expandir_pclr) {
    if (!datos || !out_datos || !out_w || !out_h || !out_comp) return A_ERR_FORMATO;
    *out_datos = NULL;
    *out_w = *out_h = *out_comp = 0;
    if (n < 2) return A_ERR_FORMATO;

    Jp2Meta jp2;
    AEstado st = jp2_unwrap(datos, n, &jp2);
    if (st != A_OK) {
        jp2_free(&jp2);
        return st;
    }
    // En modo crudo (PDF /Indexed), omitimos la expansión de pclr y conservamos
    // el índice entero de la muestra tal cual.
    if (!expandir_pclr) jp2.pclr.present = 0;

    const uint8_t *cs = jp2.cs;
    size_t cs_len = jp2.cs_len;
    if (cs_len < 2 || u16be(cs) != M_SOC) {
        jp2_free(&jp2);
        return A_ERR_FORMATO;
    }

    // 1. Analizar cabecera principal.
    J2kInfo info;
    memset(&info, 0, sizeof info);
    int got_siz = 0;
    size_t pos = 2;
    while (pos + 2 <= cs_len) {
        uint16_t mk = u16be(cs + pos);
        if (mk == M_SOT || mk == M_EOC) break;
        pos += 2;
        if (mk < 0xFF00 || pos + 2 > cs_len) {
            jp2_free(&jp2);
            return A_ERR_FORMATO;
        }
        uint16_t mlen = u16be(cs + pos);
        if (mlen < 2 || pos + mlen > cs_len) {
            jp2_free(&jp2);
            return A_ERR_FORMATO;
        }
        const uint8_t *body = cs + pos + 2;
        size_t blen = (size_t)mlen - 2u;
        if (mk == M_SIZ) {
            if (got_siz) {  // SIZ duplicado prohibido por ISO 15444-1
                jp2_free(&jp2);
                return A_ERR_FORMATO;
            }
            st = parse_siz(body, blen, &info);
            if (st != A_OK) {
                jp2_free(&jp2);
                return st;
            }
            got_siz = 1;
        } else {
            if (!got_siz) {
                jp2_free(&jp2);
                return A_ERR_FORMATO;
            }
            st = parse_header_marker(mk, body, blen, info.csiz, &info.main_hdr);
            if (st != A_OK) {
                jp2_free(&jp2);
                return st;
            }
        }
        pos += mlen;
    }
    if (!got_siz || !info.main_hdr.has_cod || !info.main_hdr.has_qcd) {
        jp2_free(&jp2);
        return A_ERR_FORMATO;
    }

    int chan_map[4] = {0, 1, 2, 3};
    int is_pcol[4] = {0, 0, 0, 0};
    int is_sycc = 0;
    int out_c;
    if (!expandir_pclr) {
        // En modo crudo (PDF /Indexed), devolvemos los componentes del codestream
        // sin aplicar colr/cdef/pclr: p. ej. una paleta JP2 sobre 1 canal índice
        // suele llevar colr=sRGB y debe seguir entregando 1 canal.
        out_c = (info.csiz >= 1 && info.csiz <= 4) ? info.csiz : 1;
    } else {
        out_c = resolve_out_comp(&jp2, &info, chan_map, is_pcol, &is_sycc);
    }

    // Si la resolución completa supera el límite de 64 MiB (p. ej. issue19517),
    // descartar niveles de detalle DWT (r_discard) hasta caber en presupuesto.
    int min_nlev = (int)info.main_hdr.cod.nlevels;
    for (int c = 0; c < info.csiz; c++) {
        if (info.main_hdr.has_coc[c] && (int)info.main_hdr.coc[c].nlevels < min_nlev)
            min_nlev = (int)info.main_hdr.coc[c].nlevels;
    }
    int r_discard = 0;
    int img_w = 0, img_h = 0;
    size_t out_pix = 0, out_bytes = 0;
    int n_live_est = (info.csiz < 4) ? info.csiz : 4;
    if (jp2.pclr.present && jp2.n_cmap > 0) n_live_est = info.csiz;
    if (n_live_est < 1) n_live_est = 1;
    for (;;) {
        int64_t rx0 = ceildiv_pow2((int64_t)info.xosiz, r_discard);
        int64_t ry0 = ceildiv_pow2((int64_t)info.yosiz, r_discard);
        int64_t rx1 = ceildiv_pow2((int64_t)info.xsiz, r_discard);
        int64_t ry1 = ceildiv_pow2((int64_t)info.ysiz, r_discard);
        int64_t rw = rx1 - rx0, rh = ry1 - ry0;
        size_t live_est = 0;
        int ok_mem = (rw > 0 && rh > 0 &&
                      !mul_overflow_size((size_t)rw, (size_t)rh, &out_pix) &&
                      !mul_overflow_size(out_pix, (size_t)out_c, &out_bytes) &&
                      out_bytes <= JPX_MAX_BYTES);
        if (ok_mem && info.num_tiles == 1 && (out_c > 1 || info.main_hdr.cod.mct)) {
            if (mul_overflow_size(out_pix, 4u, &live_est) ||
                mul_overflow_size(live_est, (size_t)n_live_est, &live_est) ||
                live_est > JPX_MAX_BYTES)
                ok_mem = 0;
        }
        if (ok_mem) {
            img_w = (int)rw;
            img_h = (int)rh;
            break;
        }
        if (r_discard >= min_nlev) {
            jp2_free(&jp2);
            return A_ERR_LIMITE;
        }
        r_discard++;
    }
    int64_t img_rx0 = ceildiv_pow2((int64_t)info.xosiz, r_discard);
    int64_t img_ry0 = ceildiv_pow2((int64_t)info.yosiz, r_discard);

    // 2. Recolectar partes de tesela (SOT / SOD).
    TileData *tiles = a_calloc(info.num_tiles, sizeof(TileData));
    if (!tiles) {
        jp2_free(&jp2);
        return A_ERR_MEMORIA;
    }
    while (pos + 2 <= cs_len) {
        uint16_t mk = u16be(cs + pos);
        if (mk == M_EOC) break;
        if (mk != M_SOT) break;
        if (pos + 12 > cs_len) {
            st = A_ERR_FORMATO;
            goto fail;
        }
        uint16_t lsot = u16be(cs + pos + 2);
        if (lsot != 10) {
            st = A_ERR_FORMATO;
            goto fail;
        }
        uint16_t isot = u16be(cs + pos + 4);
        uint32_t psot = u32be(cs + pos + 6);
        uint8_t tpsot = cs[pos + 10];
        if (isot >= info.num_tiles) {
            st = A_ERR_FORMATO;
            goto fail;
        }
        size_t part_end;
        if (psot == 0) {
            part_end = cs_len;
            if (part_end >= 2 && u16be(cs + part_end - 2) == M_EOC) part_end -= 2;
        } else {
            if (psot < 14 || psot > cs_len - pos) {
                st = A_ERR_FORMATO;
                goto fail;
            }
            part_end = pos + psot;
        }

        size_t hp = pos + 2 + lsot;
        TileData *td = &tiles[isot];
        int got_sod = 0;
        while (hp + 2 <= part_end) {
            uint16_t tmk = u16be(cs + hp);
            hp += 2;
            if (tmk == M_SOD) {
                got_sod = 1;
                break;
            }
            if (tmk < 0xFF00 || hp + 2 > part_end) {
                st = A_ERR_FORMATO;
                goto fail;
            }
            uint16_t tlen = u16be(cs + hp);
            if (tlen < 2 || hp + tlen > part_end) {
                st = A_ERR_FORMATO;
                goto fail;
            }
            if (tpsot == 0 || !td->has_hdr) {
                st = parse_header_marker(tmk, cs + hp + 2, (size_t)tlen - 2u,
                                         info.csiz, &td->hdr);
                if (st != A_OK) goto fail;
                td->has_hdr = 1;
            }
            hp += tlen;
        }
        if (!got_sod) {
            st = A_ERR_FORMATO;
            goto fail;
        }
        if (td->n_parts == td->cap_parts) {
            int ncap = td->cap_parts ? td->cap_parts * 2 : 4;
            TilePart *np = a_realloc(td->parts, (size_t)ncap * sizeof(TilePart));
            if (!np) {
                st = A_ERR_MEMORIA;
                goto fail;
            }
            td->parts = np;
            td->cap_parts = ncap;
        }
        td->parts[td->n_parts].ptr = cs + hp;
        td->parts[td->n_parts].len = part_end - hp;
        td->parts[td->n_parts].tpsot = tpsot;
        td->n_parts++;
        if (psot == 0) break;
        pos = part_end;
    }

    // 3. Reservar imagen de salida y decodificar tesela a tesela.
    uint8_t *out = a_calloc(out_bytes, 1);
    if (!out) {
        st = A_ERR_MEMORIA;
        goto fail;
    }

    uint32_t *mag_buf = NULL;
    uint8_t *flg_buf = NULL;
    size_t cap_cb = 0;
    uint8_t *seg_buf = NULL;
    size_t cap_seg = 0;
    Pool *pool = NULL;
    int n_nucleos = hilos_nucleos_entorno(0);
    uint64_t total_cblks = 0;

    for (uint32_t ti = 0; ti < info.num_tiles; ti++) {
        TileData *td = &tiles[ti];
        if (td->n_parts == 0) continue;

        uint32_t tx = ti % info.num_tx;
        uint32_t ty = ti / info.num_tx;
        int64_t tx0 = i64_max((int64_t)info.xtosiz + (int64_t)tx * info.xtsiz, info.xosiz);
        int64_t ty0 = i64_max((int64_t)info.ytosiz + (int64_t)ty * info.ytsiz, info.yosiz);
        int64_t tx1 = i64_min((int64_t)info.xtosiz + (int64_t)(tx + 1) * info.xtsiz, info.xsiz);
        int64_t ty1 = i64_min((int64_t)info.ytosiz + (int64_t)(ty + 1) * info.ytsiz, info.ysiz);
        if (tx1 <= tx0 || ty1 <= ty0) continue;

        // Concatenar partes de la tesela en orden de TPsot si hay más de una.
        const uint8_t *tbuf = td->parts[0].ptr;
        size_t tlen = td->parts[0].len;
        uint8_t *joined = NULL;
        if (td->n_parts > 1) {
            qsort(td->parts, (size_t)td->n_parts, sizeof(TilePart), cmp_tpart);
            tlen = 0;
            for (int p = 0; p < td->n_parts; p++) tlen += td->parts[p].len;
            if (tlen > JPX_MAX_BYTES) {
                st = A_ERR_LIMITE;
                goto fail_out;
            }
            joined = a_malloc(tlen);
            if (!joined) {
                st = A_ERR_MEMORIA;
                goto fail_out;
            }
            size_t off = 0;
            for (int p = 0; p < td->n_parts; p++) {
                memcpy(joined + off, td->parts[p].ptr, td->parts[p].len);
                off += td->parts[p].len;
            }
            tbuf = joined;
        }

        TileComp tcs[JPX_MAX_COMP];
        memset(tcs, 0, sizeof tcs);
        uint64_t max_cblks = r_discard > 0 ? (uint64_t)JPX_MAX_CBLKS * 8u : (uint64_t)JPX_MAX_CBLKS;
        for (int c = 0; c < info.csiz; c++) {
            CodParams cp = effective_cod(&info, &td->hdr, c);
            QcdParams qp = effective_qcd(&info, &td->hdr, c);
            uint8_t roi = effective_roi(&info, &td->hdr, c);
            st = tc_init(&tcs[c], tx0, ty0, tx1, ty1, &info.comp[c], &cp, &qp,
                         roi, &total_cblks, max_cblks);
            if (st != A_OK) {
                for (int k = 0; k <= c; k++) tc_free(&tcs[k]);
                free(joined);
                goto fail_out;
            }
        }

        st = decode_tile_packets(&info, &td->hdr, tcs, tbuf, tlen);
        if (st != A_OK) {
            for (int c = 0; c < info.csiz; c++) tc_free(&tcs[c]);
            free(joined);
            goto fail_out;
        }

        // Decodificar componentes. Si hay MCT (RCT/ICT) y >=3 componentes con misma
        // geometría reducida, mantener 0..2 simultáneos; si no, procesar componente a componente.
        int32_t *ci[JPX_MAX_COMP] = {0};
        float *cf[JPX_MAX_COMP] = {0};
        int c53[JPX_MAX_COMP] = {0};
        int tc_max_r[JPX_MAX_COMP] = {0};
        for (int c = 0; c < info.csiz; c++) {
            if (!tcs[c].res || tcs[c].nlevels < 0) {
                tc_max_r[c] = -1;
            } else {
                int mr = tcs[c].nlevels - r_discard;
                if (mr < 0) mr = 0;
                if (mr > tcs[c].nlevels) mr = tcs[c].nlevels;
                tc_max_r[c] = mr;
            }
        }

        CodParams tcod = td->hdr.has_cod ? td->hdr.cod : info.main_hdr.cod;
        int do_mct = 0;
        if (tcod.mct && info.csiz >= 3 &&
            tc_max_r[0] >= 0 && tc_max_r[1] >= 0 && tc_max_r[2] >= 0 &&
            tcs[0].res && tcs[1].res && tcs[2].res &&
            tcs[0].cod.xform == tcs[1].cod.xform &&
            tcs[0].cod.xform == tcs[2].cod.xform) {
            const Resolution *r0 = &tcs[0].res[tc_max_r[0]];
            const Resolution *r1 = &tcs[1].res[tc_max_r[1]];
            const Resolution *r2 = &tcs[2].res[tc_max_r[2]];
            if (r0->x1 > r0->x0 && r0->y1 > r0->y0 &&
                r0->x0 == r1->x0 && r0->x1 == r1->x1 &&
                r0->y0 == r1->y0 && r0->y1 == r1->y1 &&
                r0->x0 == r2->x0 && r0->x1 == r2->x1 &&
                r0->y0 == r2->y0 && r0->y1 == r2->y1) {
                do_mct = 1;
            }
        }

        // Comprobar presupuesto total de coeficientes vivos si necesitamos varios a la vez.
        if (do_mct || out_c > 1) {
            size_t live = 0;
            for (int c = 0; c < info.csiz; c++) {
                if (c >= 4 && !(jp2.pclr.present && jp2.n_cmap > 0)) continue;
                int mr = tc_max_r[c];
                if (!tcs[c].res || mr < 0) continue;
                int64_t cw = tcs[c].res[mr].x1 - tcs[c].res[mr].x0;
                int64_t ch = tcs[c].res[mr].y1 - tcs[c].res[mr].y0;
                size_t cb = 0;
                if (cw > 0 && ch > 0 &&
                    (mul_overflow_size((size_t)cw, (size_t)ch, &cb) ||
                     mul_overflow_size(cb, 4u, &cb) ||
                     cb > JPX_MAX_BYTES - live)) {
                    for (int k = 0; k < info.csiz; k++) tc_free(&tcs[k]);
                    free(joined);
                    st = A_ERR_LIMITE;
                    goto fail_out;
                }
                live += cb;
            }
        }

        int n_dec = (info.csiz < 4) ? info.csiz : 4;
        if (jp2.pclr.present && jp2.n_cmap > 0) n_dec = info.csiz;
        for (int c = 0; c < n_dec; c++) {
            if (!tcs[c].res || tc_max_r[c] < 0) continue;
            st = alloc_tile_comp_buf(&tcs[c], tc_max_r[c], &ci[c], &cf[c], &c53[c]);
            if (st != A_OK) {
                for (int k = 0; k < JPX_MAX_COMP; k++) { free(ci[k]); free(cf[k]); }
                for (int k = 0; k < info.csiz; k++) tc_free(&tcs[k]);
                free(joined);
                goto fail_out;
            }
        }

        // Contar bloques de código no vacíos de la tesela para decidir reparto paralelo.
        int n_jobs = 0;
        for (int c = 0; c < n_dec; c++) {
            int mr = tc_max_r[c];
            if (!tcs[c].res || mr < 0 || (c53[c] ? !ci[c] : !cf[c])) continue;
            for (int r = 0; r <= mr; r++) {
                Resolution *res = &tcs[c].res[r];
                for (int b = 0; b < res->n_bands; b++) {
                    Subband *sb = &res->bands[b];
                    if (!sb->cblks) continue;
                    int total = sb->num_cbx * sb->num_cby;
                    for (int i = 0; i < total; i++) {
                        const Cblk *cb = &sb->cblks[i];
                        if (cb->total_passes > 0 && cb->n_segs > 0 &&
                            cb->x1 > cb->x0 && cb->y1 > cb->y0)
                            n_jobs++;
                    }
                }
            }
        }

        int dec_par = 0;
        if (n_jobs >= 16 && n_nucleos >= 2) {
            if (!pool) pool = pool_nuevo(n_nucleos);
            if (pool && pool_nucleos(pool) >= 2) {
                CblkJob *jobs = a_malloc((size_t)n_jobs * sizeof *jobs);
                int n_slots = pool_nucleos(pool);
                CblkScratch *scratches = a_calloc((size_t)n_slots, sizeof *scratches);
                if (jobs && scratches) {
                    int ji = 0;
                    for (int c = 0; c < n_dec; c++) {
                        int mr = tc_max_r[c];
                        if (!tcs[c].res || mr < 0 || (c53[c] ? !ci[c] : !cf[c])) continue;
                        int64_t cw = tcs[c].res[mr].x1 - tcs[c].res[mr].x0;
                        for (int r = 0; r <= mr; r++) {
                            Resolution *res = &tcs[c].res[r];
                            int64_t prev_w = 0, prev_h = 0;
                            if (r > 0) {
                                prev_w = tcs[c].res[r - 1].x1 - tcs[c].res[r - 1].x0;
                                prev_h = tcs[c].res[r - 1].y1 - tcs[c].res[r - 1].y0;
                            }
                            for (int b = 0; b < res->n_bands; b++) {
                                Subband *sb = &res->bands[b];
                                if (!sb->cblks) continue;
                                int64_t bx = (sb->orient == 1 || sb->orient == 3) ? prev_w : 0;
                                int64_t by = (sb->orient == 2 || sb->orient == 3) ? prev_h : 0;
                                int total = sb->num_cbx * sb->num_cby;
                                for (int i = 0; i < total; i++) {
                                    const Cblk *cb = &sb->cblks[i];
                                    if (cb->total_passes <= 0 || cb->n_segs <= 0 ||
                                        cb->x1 <= cb->x0 || cb->y1 <= cb->y0)
                                        continue;
                                    CblkJob *j = &jobs[ji++];
                                    j->cb = cb;
                                    j->sb = sb;
                                    j->cbsty = tcs[c].cod.cbsty;
                                    j->is_53 = c53[c];
                                    j->bpc = info.comp[c].bpc;
                                    j->comp_w = cw;
                                    j->dst_i = ci[c] ? (ci[c] + by * cw + bx) : NULL;
                                    j->dst_f = cf[c] ? (cf[c] + by * cw + bx) : NULL;
                                }
                            }
                        }
                    }
                    CblkPoolCtx cctx;
                    cctx.jobs = jobs;
                    cctx.scratches = scratches;
                    cctx.n_scratch = n_slots;
                    atomic_init(&cctx.err, (int)A_OK);
                    pool_paralelo(pool, cblk_pool_worker, &cctx, ji);
                    st = (AEstado)atomic_load_explicit(&cctx.err, memory_order_relaxed);
                    for (int s = 0; s < n_slots; s++) {
                        free(scratches[s].mag_buf);
                        free(scratches[s].flg_buf);
                        free(scratches[s].seg_buf);
                    }
                    dec_par = 1;
                }
                free(scratches);
                free(jobs);
                if (dec_par && st != A_OK) {
                    for (int k = 0; k < JPX_MAX_COMP; k++) { free(ci[k]); free(cf[k]); }
                    for (int k = 0; k < info.csiz; k++) tc_free(&tcs[k]);
                    free(joined);
                    goto fail_out;
                }
            }
        }

        if (!dec_par) {
            for (int c = 0; c < n_dec; c++) {
                int mr = tc_max_r[c];
                if (!tcs[c].res || mr < 0 || (c53[c] ? !ci[c] : !cf[c])) continue;
                int64_t cw = tcs[c].res[mr].x1 - tcs[c].res[mr].x0;
                for (int r = 0; r <= mr; r++) {
                    Resolution *res = &tcs[c].res[r];
                    int64_t prev_w = 0, prev_h = 0;
                    if (r > 0) {
                        prev_w = tcs[c].res[r - 1].x1 - tcs[c].res[r - 1].x0;
                        prev_h = tcs[c].res[r - 1].y1 - tcs[c].res[r - 1].y0;
                    }
                    for (int b = 0; b < res->n_bands; b++) {
                        Subband *sb = &res->bands[b];
                        if (!sb->cblks) continue;
                        int64_t bx = (sb->orient == 1 || sb->orient == 3) ? prev_w : 0;
                        int64_t by = (sb->orient == 2 || sb->orient == 3) ? prev_h : 0;
                        int total = sb->num_cbx * sb->num_cby;
                        for (int i = 0; i < total; i++) {
                            st = decode_cblk(&sb->cblks[i], sb, tcs[c].cod.cbsty,
                                             c53[c], info.comp[c].bpc, cw,
                                             ci[c] ? (ci[c] + by * cw + bx) : NULL,
                                             cf[c] ? (cf[c] + by * cw + bx) : NULL,
                                             &mag_buf, &flg_buf, &cap_cb, &seg_buf, &cap_seg);
                            if (st != A_OK) {
                                for (int k = 0; k < JPX_MAX_COMP; k++) { free(ci[k]); free(cf[k]); }
                                for (int k = 0; k < info.csiz; k++) tc_free(&tcs[k]);
                                free(joined);
                                goto fail_out;
                            }
                        }
                    }
                }
            }
        }

        // IDWT 2D por componente (en paralelo entre componentes si el pool ya existe).
        if (pool && pool_nucleos(pool) >= 2 && n_dec >= 2) {
            IdwtPoolCtx ictx;
            ictx.tcs = tcs;
            ictx.tc_max_r = tc_max_r;
            ictx.ci = ci;
            ictx.cf = cf;
            ictx.c53 = c53;
            atomic_init(&ictx.err, (int)A_OK);
            pool_paralelo(pool, idwt_pool_worker, &ictx, n_dec);
            st = (AEstado)atomic_load_explicit(&ictx.err, memory_order_relaxed);
            if (st != A_OK) {
                for (int k = 0; k < JPX_MAX_COMP; k++) { free(ci[k]); free(cf[k]); }
                for (int k = 0; k < info.csiz; k++) tc_free(&tcs[k]);
                free(joined);
                goto fail_out;
            }
        } else {
            for (int c = 0; c < n_dec; c++) {
                int mr = tc_max_r[c];
                if (!tcs[c].res || mr < 0 || (c53[c] ? !ci[c] : !cf[c])) continue;
                int64_t cw = tcs[c].res[mr].x1 - tcs[c].res[mr].x0;
                st = c53[c] ? idwt_2d_53(ci[c], (int)cw, &tcs[c], mr)
                            : idwt_2d_97(cf[c], (int)cw, &tcs[c], mr);
                if (st != A_OK) {
                    for (int k = 0; k < JPX_MAX_COMP; k++) { free(ci[k]); free(cf[k]); }
                    for (int k = 0; k < info.csiz; k++) tc_free(&tcs[k]);
                    free(joined);
                    goto fail_out;
                }
            }
        }

        // Aplicar transformada multicomponente RCT (5-3) o ICT (9-7).
        if (do_mct) {
            int mr0 = tc_max_r[0];
            int64_t cw = tcs[0].res[mr0].x1 - tcs[0].res[mr0].x0;
            int64_t ch = tcs[0].res[mr0].y1 - tcs[0].res[mr0].y0;
            size_t np = (cw > 0 && ch > 0) ? (size_t)cw * (size_t)ch : 0;
            if (c53[0]) {
                if (ci[0] && ci[1] && ci[2]) {
                    for (size_t i = 0; i < np; i++) {
                        int32_t y = ci[0][i];
                        int32_t u = ci[1][i];
                        int32_t v = ci[2][i];
                        int32_t g = y - floordiv_pow2_i32((int64_t)u + v, 2);
                        ci[0][i] = v + g;
                        ci[1][i] = g;
                        ci[2][i] = u + g;
                    }
                }
            } else if (cf[0] && cf[1] && cf[2]) {
                for (size_t i = 0; i < np; i++) {
                    float y = cf[0][i];
                    float cb = cf[1][i];
                    float cr = cf[2][i];
                    cf[0][i] = y + 1.402f * cr;
                    cf[1][i] = y - 0.34413f * cb - 0.71414f * cr;
                    cf[2][i] = y + 1.772f * cb;
                }
            }
        }

        // Escribir píxeles de esta tesela en el búfer de salida.
        int ox0 = (int)(ceildiv_pow2(tx0, r_discard) - img_rx0);
        int oy0 = (int)(ceildiv_pow2(ty0, r_discard) - img_ry0);
        int ox1 = (int)(ceildiv_pow2(tx1, r_discard) - img_rx0);
        int oy1 = (int)(ceildiv_pow2(ty1, r_discard) - img_ry0);

        // Ruta rápida para el caso común: 8 bpc sin signo, sin paleta pclr,
        // sin sYCC, xrsiz==yrsiz==1 y mapeo directo de componentes.
        int ruta_rapida = expandir_pclr && !jp2.pclr.present && !is_sycc &&
                          (out_c == 1 || out_c == 3 || out_c == 4);
        if (ruta_rapida) {
            for (int k = 0; k < out_c; k++) {
                int mr = tc_max_r[k];
                if (chan_map[k] != k || k >= n_dec || !tcs[k].res || mr < 0 ||
                    (c53[k] ? !ci[k] : !cf[k]) ||
                    info.comp[k].bpc != 8 || info.comp[k].sgn ||
                    info.comp[k].xrsiz != 1 || info.comp[k].yrsiz != 1) {
                    ruta_rapida = 0;
                    break;
                }
                int64_t rx0 = tcs[k].res[mr].x0;
                int64_t ry0 = tcs[k].res[mr].y0;
                int64_t cw = tcs[k].res[mr].x1 - rx0;
                int64_t ch = tcs[k].res[mr].y1 - ry0;
                if (rx0 != img_rx0 + ox0 || ry0 != img_ry0 + oy0 ||
                    cw != (int64_t)(ox1 - ox0) || ch != (int64_t)(oy1 - oy0)) {
                    ruta_rapida = 0;
                    break;
                }
            }
        }
        if (ruta_rapida) {
            size_t tw = (size_t)(ox1 - ox0);
            if (out_c == 3 && c53[0] && c53[1] && c53[2]) {
                const int32_t *p0 = ci[0], *p1 = ci[1], *p2 = ci[2];
                for (int iy = oy0; iy < oy1; iy++) {
                    uint8_t *row = out + ((size_t)iy * (size_t)img_w + (size_t)ox0) * 3u;
                    for (size_t ix = 0; ix < tw; ix++) {
                        int32_t v0 = p0[ix] + 128;
                        int32_t v1 = p1[ix] + 128;
                        int32_t v2 = p2[ix] + 128;
                        row[0] = (uint8_t)(v0 < 0 ? 0 : (v0 > 255 ? 255 : v0));
                        row[1] = (uint8_t)(v1 < 0 ? 0 : (v1 > 255 ? 255 : v1));
                        row[2] = (uint8_t)(v2 < 0 ? 0 : (v2 > 255 ? 255 : v2));
                        row += 3;
                    }
                    p0 += tw; p1 += tw; p2 += tw;
                }
            } else if (out_c == 3 && !c53[0] && !c53[1] && !c53[2]) {
                const float *p0 = cf[0], *p1 = cf[1], *p2 = cf[2];
                for (int iy = oy0; iy < oy1; iy++) {
                    uint8_t *row = out + ((size_t)iy * (size_t)img_w + (size_t)ox0) * 3u;
                    for (size_t ix = 0; ix < tw; ix++) {
                        float v0 = p0[ix] + 128.0f;
                        float v1 = p1[ix] + 128.0f;
                        float v2 = p2[ix] + 128.0f;
                        row[0] = v0 <= 0.0f ? 0 : (v0 >= 255.0f ? 255 : (uint8_t)(v0 + 0.5f));
                        row[1] = v1 <= 0.0f ? 0 : (v1 >= 255.0f ? 255 : (uint8_t)(v1 + 0.5f));
                        row[2] = v2 <= 0.0f ? 0 : (v2 >= 255.0f ? 255 : (uint8_t)(v2 + 0.5f));
                        row += 3;
                    }
                    p0 += tw; p1 += tw; p2 += tw;
                }
            } else {
                for (int iy = oy0; iy < oy1; iy++) {
                    size_t off = (size_t)(iy - oy0) * tw;
                    uint8_t *row = out + ((size_t)iy * (size_t)img_w + (size_t)ox0) * (size_t)out_c;
                    for (size_t ix = 0; ix < tw; ix++) {
                        size_t sidx = off + ix;
                        for (int k = 0; k < out_c; k++) {
                            if (c53[k]) {
                                int32_t v = ci[k][sidx] + 128;
                                *row++ = (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
                            } else {
                                float v = cf[k][sidx] + 128.0f;
                                *row++ = v <= 0.0f ? 0 : (v >= 255.0f ? 255 : (uint8_t)(v + 0.5f));
                            }
                        }
                    }
                }
            }
        } else {
        for (int iy = oy0; iy < oy1; iy++) {
            int64_t ry = img_ry0 + iy;
            uint8_t *row = out + ((size_t)iy * (size_t)img_w + (size_t)ox0) * (size_t)out_c;
            for (int ix = ox0; ix < ox1; ix++) {
                int64_t rx = img_rx0 + ix;
                uint8_t samp[4] = {0, 0, 0, 0};

                if (jp2.pclr.present && jp2.n_cmap > 0) {
                    for (int k = 0; k < out_c; k++) {
                        if (is_pcol[k] && chan_map[k] < jp2.pclr.npc) {
                            int idx_c = (k < jp2.n_cmap) ? jp2.cmap[k].cmp : jp2.cmap[0].cmp;
                            if (idx_c < 0 || idx_c >= n_dec || (!ci[idx_c] && !cf[idx_c])) continue;
                            float fv = read_tc_sample(ci[idx_c], cf[idx_c], c53[idx_c],
                                                      &tcs[idx_c], tc_max_r[idx_c], rx, ry,
                                                      &info.comp[idx_c]);
                            int bpc = info.comp[idx_c].bpc;
                            int entry = (int)(fv + (info.comp[idx_c].sgn ? (float)(1u << (bpc - 1)) : (float)(1u << (bpc - 1))) + 0.5f);
                            entry = clamp_int(entry, 0, (int)jp2.pclr.ne - 1);
                            int pcol = chan_map[k];
                            float pv = (float)jp2.pclr.entries[(size_t)entry * jp2.pclr.npc + pcol];
                            samp[k] = sample_to_u8(pv, jp2.pclr.depth[pcol], jp2.pclr.sgn[pcol], 0);
                        } else if (!is_pcol[k] && chan_map[k] >= 0 && chan_map[k] < n_dec &&
                                   (ci[chan_map[k]] || cf[chan_map[k]])) {
                            int sc = chan_map[k];
                            float cv = read_tc_sample(ci[sc], cf[sc], c53[sc],
                                                      &tcs[sc], tc_max_r[sc], rx, ry,
                                                      &info.comp[sc]);
                            samp[k] = sample_to_u8(cv, info.comp[sc].bpc, info.comp[sc].sgn, 1);
                        }
                    }
                } else {
                    for (int k = 0; k < out_c; k++) {
                        int sc = chan_map[k];
                        if (sc >= 0 && sc < n_dec && (ci[sc] || cf[sc])) {
                            float cv = read_tc_sample(ci[sc], cf[sc], c53[sc],
                                                      &tcs[sc], tc_max_r[sc], rx, ry,
                                                      &info.comp[sc]);
                            if (!expandir_pclr) {
                                int bpc = info.comp[sc].bpc;
                                if (bpc <= 0) bpc = 1;
                                if (bpc > 8) bpc = 8;
                                int maxv = (1 << bpc) - 1;
                                int iv = (int)(cv + (float)(1u << (bpc - 1)) + 0.5f);
                                samp[k] = (uint8_t)clamp_int(iv, 0, maxv);
                            } else {
                                samp[k] = sample_to_u8(cv, info.comp[sc].bpc, info.comp[sc].sgn, 1);
                            }
                        }
                    }
                    if (is_sycc && out_c == 3 && expandir_pclr) {
                        float y = (float)samp[0];
                        float cb = (float)samp[1] - 128.0f;
                        float cr = (float)samp[2] - 128.0f;
                        samp[0] = clamp_u8_f(y + 1.402f * cr);
                        samp[1] = clamp_u8_f(y - 0.344136f * cb - 0.714136f * cr);
                        samp[2] = clamp_u8_f(y + 1.772f * cb);
                    }
                }
                for (int k = 0; k < out_c; k++) *row++ = samp[k];
            }
        }
        }

        for (int k = 0; k < JPX_MAX_COMP; k++) { free(ci[k]); free(cf[k]); }
        for (int k = 0; k < info.csiz; k++) tc_free(&tcs[k]);
        free(joined);
        continue;

    fail_out:
        pool_libre(pool);
        free(out);
        free(mag_buf);
        free(flg_buf);
        free(seg_buf);
        goto fail;
    }

    pool_libre(pool);
    free(mag_buf);
    free(flg_buf);
    free(seg_buf);
    free_tiles(tiles, info.num_tiles);
    jp2_free(&jp2);

    *out_datos = out;
    *out_w = img_w;
    *out_h = img_h;
    *out_comp = out_c;
    return A_OK;

fail:
    free_tiles(tiles, info.num_tiles);
    jp2_free(&jp2);
    return st;
}

AEstado jpx_decodificar(const uint8_t *datos, size_t n,
                        uint8_t **out_datos, int *out_w, int *out_h,
                        int *out_comp) {
    return jpx_decodificar_int(datos, n, out_datos, out_w, out_h, out_comp, 1);
}

AEstado jpx_decodificar_crudo(const uint8_t *datos, size_t n,
                              uint8_t **out_datos, int *out_w, int *out_h,
                              int *out_comp) {
    return jpx_decodificar_int(datos, n, out_datos, out_w, out_h, out_comp, 0);
}
