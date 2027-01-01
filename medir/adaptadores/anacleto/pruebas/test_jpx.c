// Pruebas autónomas del decodificador JPEG 2000 (src/jpx.c).
// No depende de ficheros externos: construye flujos J2K/JP2 mínimos y hostiles en memoria.

#include "jpx.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fallos = 0;

#define EXIGIR(cond, msg)                                                      \
    do {                                                                       \
        if (!(cond)) {                                                         \
            fprintf(stderr, "FALLO %s:%d: %s\n", __FILE__, __LINE__, (msg));   \
            fallos++;                                                          \
            return;                                                            \
        }                                                                      \
    } while (0)

typedef struct {
    uint8_t *p;
    size_t n, cap;
} Buf;

static void buf_free(Buf *b) {
    free(b->p);
    memset(b, 0, sizeof *b);
}

static void buf_u8(Buf *b, uint8_t v) {
    if (b->n == b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 128;
        b->p = realloc(b->p, nc);
        b->cap = nc;
    }
    b->p[b->n++] = v;
}

static void buf_bytes(Buf *b, const void *src, size_t len) {
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0; i < len; i++) buf_u8(b, s[i]);
}

static void buf_u16(Buf *b, uint16_t v) {
    buf_u8(b, (uint8_t)(v >> 8));
    buf_u8(b, (uint8_t)v);
}

static void buf_u32(Buf *b, uint32_t v) {
    buf_u8(b, (uint8_t)(v >> 24));
    buf_u8(b, (uint8_t)(v >> 16));
    buf_u8(b, (uint8_t)(v >> 8));
    buf_u8(b, (uint8_t)v);
}

// ================================================================
// Codificador MQ mínimo (ISO 15444-1 Anexo C) solo para pruebas
// ================================================================

typedef struct {
    uint16_t qe;
    uint8_t nmps, nlps, sw;
} MqEntT;

static const MqEntT MQT[47] = {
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
    Buf out;
    uint32_t a, c;
    int ct;
    int bp;  // -1 antes del primer byte
    uint8_t state[19];
    uint8_t mps[19];
} MqEnc;

static void mqe_reset(MqEnc *e) {
    memset(e->state, 0, sizeof e->state);
    memset(e->mps, 0, sizeof e->mps);
    e->state[0] = 4;
    e->state[17] = 3;
    e->state[18] = 46;
}

static void mqe_init(MqEnc *e) {
    memset(e, 0, sizeof *e);
    e->a = 0x8000u;
    e->c = 0;
    e->ct = 12;
    e->bp = -1;
    mqe_reset(e);
}

static void mqe_byteout(MqEnc *e) {
    if (e->bp >= 0 && e->out.p[e->bp] == 0xFF) {
        buf_u8(&e->out, (uint8_t)(e->c >> 20));
        e->bp++;
        e->c &= 0xFFFFFu;
        e->ct = 7;
    } else {
        if (e->c < 0x8000000u) {
            buf_u8(&e->out, (uint8_t)(e->c >> 19));
            e->bp++;
            e->c &= 0x7FFFFu;
            e->ct = 8;
        } else {
            if (e->bp >= 0) e->out.p[e->bp]++;
            if (e->bp >= 0 && e->out.p[e->bp] == 0xFF) {
                e->c &= 0x7FFFFFFu;
                buf_u8(&e->out, (uint8_t)(e->c >> 20));
                e->bp++;
                e->c &= 0xFFFFFu;
                e->ct = 7;
            } else {
                buf_u8(&e->out, (uint8_t)(e->c >> 19));
                e->bp++;
                e->c &= 0x7FFFFu;
                e->ct = 8;
            }
        }
    }
}

static void mqe_renorm(MqEnc *e) {
    do {
        e->a <<= 1;
        e->c <<= 1;
        e->ct--;
        if (e->ct == 0) mqe_byteout(e);
    } while ((e->a & 0x8000u) == 0);
}

static void mqe_bit(MqEnc *e, int ctx, int d) {
    const MqEntT *t = &MQT[e->state[ctx]];
    uint32_t qe = t->qe;
    int mps = e->mps[ctx];
    e->a -= qe;
    if (d == mps) {
        if ((e->a & 0x8000u) == 0) {
            if (e->a < qe) e->a = qe;
            else e->c += qe;
            e->state[ctx] = t->nmps;
            mqe_renorm(e);
        } else {
            e->c += qe;
        }
    } else {
        if (e->a < qe) e->c += qe;
        else e->a = qe;
        if (t->sw) e->mps[ctx] = (uint8_t)(mps ^ 1);
        e->state[ctx] = t->nlps;
        mqe_renorm(e);
    }
}

static void mqe_flush(MqEnc *e) {
    uint32_t temp = e->c + e->a;
    e->c |= 0xFFFFu;
    if (e->c >= temp) e->c -= 0x8000u;
    e->c <<= e->ct;
    mqe_byteout(e);
    e->c <<= e->ct;
    mqe_byteout(e);
    if (e->bp >= 0 && e->out.p[e->bp] == 0xFF) e->out.n--;
    // Quitar byte 0x00 inicial no escrito si quedó vacío
    buf_u8(&e->out, 0xFF);
    buf_u8(&e->out, 0x90);
}

// ================================================================
// Constructores de paquetes y cabeceras J2K/JP2 mínimos
// ================================================================

typedef struct {
    Buf b;
    uint32_t cur;
    int nb;
    int prev_ff;
} BitW;

static void bw_bit(BitW *w, int bit) {
    if (w->nb == 0) {
        w->cur = 0;
        w->nb = w->prev_ff ? 7 : 8;
    }
    w->nb--;
    if (bit) w->cur |= (1u << w->nb);
    if (w->nb == 0) {
        buf_u8(&w->b, (uint8_t)w->cur);
        w->prev_ff = (w->cur == 0xFF);
    }
}

static void bw_bits(BitW *w, uint32_t val, int n) {
    for (int i = n - 1; i >= 0; i--) bw_bit(w, (int)((val >> i) & 1u));
}

static void bw_flush(BitW *w) {
    if (w->nb > 0) {
        buf_u8(&w->b, (uint8_t)w->cur);
        w->prev_ff = (w->cur == 0xFF);
        w->nb = 0;
    }
    if (w->prev_ff) {
        buf_u8(&w->b, 0x00);
        w->prev_ff = 0;
    }
}

// Codifica un bloque LL de 1 banda (nlevels=0, sin signo tras DC shift -128)
// en una única pasada cleanup o múltiples pasadas exactas hasta bitplane 0.
static Buf encode_ll_cblk(const int32_t *vals, int w, int h, int num_bps,
                          uint8_t cbsty, int *out_zbp, int *out_passes) {
    // Determinar zero_bp.
    int max_abs = 0;
    for (int i = 0; i < w * h; i++) {
        int a = vals[i] < 0 ? -vals[i] : vals[i];
        if (a > max_abs) max_abs = a;
    }
    int zbp = num_bps;
    for (int b = num_bps - 1; b >= 0; b--) {
        if (max_abs & (1 << b)) { zbp = num_bps - 1 - b; break; }
    }
    if (max_abs == 0) {
        *out_zbp = num_bps;
        *out_passes = 0;
        Buf empty = {0};
        return empty;
    }
    *out_zbp = zbp;

    int stride = w + 2;
    uint8_t *fl = calloc((size_t)(h + 2) * (size_t)stride, 1);
    MqEnc mq;
    mqe_init(&mq);
    int passes = 0;

    enum { FS = 1, FSN = 2, FV = 4, FR = 8 };
    int first_bp = num_bps - 1 - zbp;
    for (int bp = first_bp; bp >= 0; bp--) {
        uint32_t mask = 1u << bp;
        int pass_order_start = (bp == first_bp) ? 2 : 0;
        for (int pt = pass_order_start; pt < 3; pt++) {
            for (int y0 = 0; y0 < h; y0 += 4) {
                int y1 = (y0 + 4 <= h) ? y0 + 4 : h;
                for (int x = 0; x < w; x++) {
                    if (pt == 0) {  // SigProp
                        for (int y = y0; y < y1; y++) {
                            uint8_t *f = &fl[(y + 1) * stride + x + 1];
                            if (*f & FS) continue;
                            int vc = (cbsty & 0x08) && (y == y0 + 3);
                            int hh = (f[-1] & FS) + (f[1] & FS);
                            int vv = (f[-stride] & FS) + (vc ? 0 : (f[stride] & FS));
                            int dd = (f[-stride - 1] & FS) + (f[-stride + 1] & FS) +
                                     (vc ? 0 : ((f[stride - 1] & FS) + (f[stride + 1] & FS)));
                            if (!(hh | vv | dd)) continue;
                            int ctx = 0;
                            if (hh == 2) ctx = 8;
                            else if (hh == 1) ctx = vv ? 7 : (dd ? 6 : 5);
                            else if (vv == 2) ctx = 4;
                            else if (vv == 1) ctx = 3;
                            else if (dd >= 2) ctx = 2;
                            else if (dd == 1) ctx = 1;
                            int val = vals[y * w + x];
                            int mag = val < 0 ? -val : val;
                            int sig = (mag & (int)mask) != 0;
                            mqe_bit(&mq, ctx, sig);
                            *f |= FV;
                            if (sig) {
                                int hc = ((f[-1] & FS) ? ((f[-1] & FSN) ? -1 : 1) : 0) +
                                         ((f[1] & FS) ? ((f[1] & FSN) ? -1 : 1) : 0);
                                int vc2 = ((f[-stride] & FS) ? ((f[-stride] & FSN) ? -1 : 1) : 0) +
                                          ((!vc && (f[stride] & FS)) ? ((f[stride] & FSN) ? -1 : 1) : 0);
                                if (hc > 1) hc = 1; if (hc < -1) hc = -1;
                                if (vc2 > 1) vc2 = 1; if (vc2 < -1) vc2 = -1;
                                int xb = 0;
                                if (hc < 0 || (hc == 0 && vc2 < 0)) { hc = -hc; vc2 = -vc2; xb = 1; }
                                int sctx = (hc == 1) ? (vc2 == 1 ? 13 : (vc2 == 0 ? 12 : 11)) : (vc2 == 1 ? 10 : 9);
                                int sbit = (val < 0) ? 1 : 0;
                                mqe_bit(&mq, sctx, sbit ^ xb);
                                *f |= (uint8_t)(FS | (sbit ? FSN : 0));
                            }
                        }
                    } else if (pt == 1) {  // MagRef
                        for (int y = y0; y < y1; y++) {
                            uint8_t *f = &fl[(y + 1) * stride + x + 1];
                            if (!(*f & FS) || (*f & FV)) continue;
                            int vc = (cbsty & 0x08) && (y == y0 + 3);
                            int has_n = ((f[-1] | f[1] | f[-stride] | f[-stride - 1] | f[-stride + 1]) & FS) ||
                                        (!vc && ((f[stride] | f[stride - 1] | f[stride + 1]) & FS));
                            int ctx = (*f & FR) ? 16 : (has_n ? 15 : 14);
                            int val = vals[y * w + x];
                            int mag = val < 0 ? -val : val;
                            mqe_bit(&mq, ctx, (mag & (int)mask) != 0);
                            *f |= FR;
                        }
                    } else {  // Cleanup
                        int full = (y0 + 4 <= h);
                        int can_rlc = full;
                        if (can_rlc) {
                            for (int k = 0; k < 4; k++) {
                                uint8_t *f = &fl[(y0 + k + 1) * stride + x + 1];
                                int vc = (cbsty & 0x08) && (k == 3);
                                int has_n = ((f[-1] | f[1] | f[-stride] | f[-stride - 1] | f[-stride + 1]) & FS) ||
                                            (!vc && ((f[stride] | f[stride - 1] | f[stride + 1]) & FS));
                                if ((*f & (FS | FV)) || has_n) { can_rlc = 0; break; }
                            }
                        }
                        int y = y0;
                        if (can_rlc) {
                            int found = -1;
                            for (int k = 0; k < 4; k++) {
                                int val = vals[(y0 + k) * w + x];
                                int mag = val < 0 ? -val : val;
                                if (mag & (int)mask) { found = k; break; }
                            }
                            if (found < 0) {
                                mqe_bit(&mq, 17, 0);
                                continue;
                            }
                            mqe_bit(&mq, 17, 1);
                            mqe_bit(&mq, 18, (found >> 1) & 1);
                            mqe_bit(&mq, 18, found & 1);
                            y = y0 + found;
                            uint8_t *f = &fl[(y + 1) * stride + x + 1];
                            int vc = (cbsty & 0x08) && (found == 3);
                            int hc = ((f[-1] & FS) ? ((f[-1] & FSN) ? -1 : 1) : 0) +
                                     ((f[1] & FS) ? ((f[1] & FSN) ? -1 : 1) : 0);
                            int vc2 = ((f[-stride] & FS) ? ((f[-stride] & FSN) ? -1 : 1) : 0) +
                                      ((!vc && (f[stride] & FS)) ? ((f[stride] & FSN) ? -1 : 1) : 0);
                            if (hc > 1) hc = 1; if (hc < -1) hc = -1;
                            if (vc2 > 1) vc2 = 1; if (vc2 < -1) vc2 = -1;
                            int xb = 0;
                            if (hc < 0 || (hc == 0 && vc2 < 0)) { hc = -hc; vc2 = -vc2; xb = 1; }
                            int sctx = (hc == 1) ? (vc2 == 1 ? 13 : (vc2 == 0 ? 12 : 11)) : (vc2 == 1 ? 10 : 9);
                            int val = vals[y * w + x];
                            int sbit = (val < 0) ? 1 : 0;
                            mqe_bit(&mq, sctx, sbit ^ xb);
                            *f |= (uint8_t)(FS | (sbit ? FSN : 0));
                            y++;
                        }
                        for (; y < y1; y++) {
                            uint8_t *f = &fl[(y + 1) * stride + x + 1];
                            if (*f & (FS | FV)) { *f &= (uint8_t)~FV; continue; }
                            int vc = (cbsty & 0x08) && (y == y0 + 3);
                            int hh = (f[-1] & FS) + (f[1] & FS);
                            int vv = (f[-stride] & FS) + (vc ? 0 : (f[stride] & FS));
                            int dd = (f[-stride - 1] & FS) + (f[-stride + 1] & FS) +
                                     (vc ? 0 : ((f[stride - 1] & FS) + (f[stride + 1] & FS)));
                            int ctx = 0;
                            if (hh == 2) ctx = 8;
                            else if (hh == 1) ctx = vv ? 7 : (dd ? 6 : 5);
                            else if (vv == 2) ctx = 4;
                            else if (vv == 1) ctx = 3;
                            else if (dd >= 2) ctx = 2;
                            else if (dd == 1) ctx = 1;
                            int val = vals[y * w + x];
                            int mag = val < 0 ? -val : val;
                            int sig = (mag & (int)mask) != 0;
                            mqe_bit(&mq, ctx, sig);
                            if (sig) {
                                int hc = ((f[-1] & FS) ? ((f[-1] & FSN) ? -1 : 1) : 0) +
                                         ((f[1] & FS) ? ((f[1] & FSN) ? -1 : 1) : 0);
                                int vc2 = ((f[-stride] & FS) ? ((f[-stride] & FSN) ? -1 : 1) : 0) +
                                          ((!vc && (f[stride] & FS)) ? ((f[stride] & FSN) ? -1 : 1) : 0);
                                if (hc > 1) hc = 1; if (hc < -1) hc = -1;
                                if (vc2 > 1) vc2 = 1; if (vc2 < -1) vc2 = -1;
                                int xb = 0;
                                if (hc < 0 || (hc == 0 && vc2 < 0)) { hc = -hc; vc2 = -vc2; xb = 1; }
                                int sctx = (hc == 1) ? (vc2 == 1 ? 13 : (vc2 == 0 ? 12 : 11)) : (vc2 == 1 ? 10 : 9);
                                int sbit = (val < 0) ? 1 : 0;
                                mqe_bit(&mq, sctx, sbit ^ xb);
                                *f |= (uint8_t)(FS | (sbit ? FSN : 0));
                            }
                        }
                    }
                }
            }
            if (pt == 2 && (cbsty & 0x20)) {  // SEGSYM = 0x0A
                mqe_bit(&mq, 18, 1);
                mqe_bit(&mq, 18, 0);
                mqe_bit(&mq, 18, 1);
                mqe_bit(&mq, 18, 0);
            }
            if (cbsty & 0x02) mqe_reset(&mq);
            passes++;
        }
    }
    mqe_flush(&mq);
    free(fl);
    *out_passes = passes;
    return mq.out;
}

static void write_num_passes(BitW *w, int np) {
    if (np == 1) { bw_bit(w, 0); return; }
    if (np == 2) { bw_bits(w, 2, 2); return; }
    if (np <= 5) { bw_bits(w, 0x0C | (uint32_t)(np - 3), 4); return; }
    if (np <= 36) { bw_bits(w, (0x0F << 5) | (uint32_t)(np - 6), 9); return; }
    bw_bits(w, (0x1FF << 7) | (uint32_t)(np - 37), 16);
}

static int ilog2(uint32_t v) {
    int r = 0;
    while (v > 1) { v >>= 1; r++; }
    return r;
}

static Buf build_single_cblk_pkt(const Buf *cb_data, int zbp, int passes, uint8_t scod) {
    Buf pkt = {0};
    if (scod & 0x02) {  // SOP
        buf_u16(&pkt, 0xFF91);
        buf_u16(&pkt, 4);
        buf_u16(&pkt, 0);
    }
    BitW w = {0};
    if (passes == 0) {
        bw_bit(&w, 0);
        bw_flush(&w);
        buf_bytes(&pkt, w.b.p, w.b.n);
        buf_free(&w.b);
        if (scod & 0x04) buf_u16(&pkt, 0xFF92);
        return pkt;
    }
    bw_bit(&w, 1);  // non-empty
    bw_bit(&w, 1);  // inclusion = layer 0
    for (int i = 0; i < zbp; i++) bw_bit(&w, 0);
    bw_bit(&w, 1);  // zero_bp
    write_num_passes(&w, passes);
    int lblock = 3;
    int need_bits = ilog2((uint32_t)passes);
    while ((1u << (lblock + need_bits)) <= cb_data->n) {
        bw_bit(&w, 1);
        lblock++;
    }
    bw_bit(&w, 0);
    bw_bits(&w, (uint32_t)cb_data->n, lblock + need_bits);
    bw_flush(&w);
    buf_bytes(&pkt, w.b.p, w.b.n);
    buf_free(&w.b);
    if (scod & 0x04) buf_u16(&pkt, 0xFF92);  // EPH
    buf_bytes(&pkt, cb_data->p, cb_data->n);
    return pkt;
}

static void emit_siz(Buf *b, uint32_t w, uint32_t h, uint32_t xo, uint32_t yo,
                     uint32_t tw, uint32_t th, uint16_t nc,
                     const uint8_t *xr, const uint8_t *yr, uint8_t bpc) {
    buf_u16(b, 0xFF51);
    buf_u16(b, (uint16_t)(38 + 3 * nc));
    buf_u16(b, 0);  // Rsiz
    buf_u32(b, xo + w); buf_u32(b, yo + h);
    buf_u32(b, xo); buf_u32(b, yo);
    buf_u32(b, tw); buf_u32(b, th);
    buf_u32(b, 0); buf_u32(b, 0);
    buf_u16(b, nc);
    for (uint16_t c = 0; c < nc; c++) {
        buf_u8(b, (uint8_t)(bpc - 1));
        buf_u8(b, xr ? xr[c] : 1);
        buf_u8(b, yr ? yr[c] : 1);
    }
}

static void emit_cod(Buf *b, uint8_t scod, uint8_t prog, uint16_t layers,
                     uint8_t mct, uint8_t nl, uint8_t cbsty, uint8_t xform) {
    buf_u16(b, 0xFF52);
    buf_u16(b, 12);
    buf_u8(b, scod);
    buf_u8(b, prog);
    buf_u16(b, layers);
    buf_u8(b, mct);
    buf_u8(b, nl);
    buf_u8(b, 4);  // 64x64
    buf_u8(b, 4);
    buf_u8(b, cbsty);
    buf_u8(b, xform);
}

static void emit_qcd_none(Buf *b, uint8_t guard, uint8_t expn) {
    buf_u16(b, 0xFF5C);
    buf_u16(b, 4);
    buf_u8(b, (uint8_t)((guard << 5) | 0));
    buf_u8(b, (uint8_t)(expn << 3));
}

static void emit_sot_sod(Buf *b, uint16_t isot, uint8_t tpsot, uint8_t tnsot,
                         const uint8_t *data, size_t len) {
    buf_u16(b, 0xFF90);
    buf_u16(b, 10);
    buf_u16(b, isot);
    buf_u32(b, (uint32_t)(14 + len));
    buf_u8(b, tpsot);
    buf_u8(b, tnsot);
    buf_u16(b, 0xFF93);
    buf_bytes(b, data, len);
}

static Buf build_j2k_simple(int w, int h, int nc, const uint8_t *samples,
                            uint8_t scod, uint8_t prog, uint8_t mct,
                            uint8_t cbsty, const uint8_t *xr, const uint8_t *yr) {
    Buf cs = {0};
    buf_u16(&cs, 0xFF4F);
    emit_siz(&cs, (uint32_t)w, (uint32_t)h, 0, 0, (uint32_t)w, (uint32_t)h, (uint16_t)nc, xr, yr, 8);
    emit_cod(&cs, scod, prog, 1, mct, 0, cbsty, 1);
    emit_qcd_none(&cs, 2, 8);
    // COM marker to ensure skipped cleanly
    buf_u16(&cs, 0xFF64); buf_u16(&cs, 6); buf_u16(&cs, 1); buf_u16(&cs, 0x4142);

    Buf body = {0};
    for (int c = 0; c < nc; c++) {
        int cw = (w + (xr ? xr[c] : 1) - 1) / (xr ? xr[c] : 1);
        int ch = (h + (yr ? yr[c] : 1) - 1) / (yr ? yr[c] : 1);
        int32_t *vals = calloc((size_t)cw * (size_t)ch, sizeof(int32_t));
        for (int y = 0; y < ch; y++) {
            for (int x = 0; x < cw; x++) {
                int sx = x * (xr ? xr[c] : 1);
                int sy = y * (yr ? yr[c] : 1);
                vals[y * cw + x] = (int32_t)samples[(sy * w + sx) * nc + c] - 128;
            }
        }
        int zbp = 0, passes = 0;
        Buf cb = encode_ll_cblk(vals, cw, ch, 9, cbsty, &zbp, &passes);
        Buf pkt = build_single_cblk_pkt(&cb, zbp, passes, scod);
        buf_bytes(&body, pkt.p, pkt.n);
        buf_free(&pkt);
        buf_free(&cb);
        free(vals);
    }
    emit_sot_sod(&cs, 0, 0, 1, body.p, body.n);
    buf_u16(&cs, 0xFFD9);
    buf_free(&body);
    return cs;
}

static void emit_box(Buf *dst, const char *type, const uint8_t *body, size_t len) {
    buf_u32(dst, (uint32_t)(8 + len));
    buf_bytes(dst, type, 4);
    buf_bytes(dst, body, len);
}

static Buf wrap_jp2(const Buf *cs, uint32_t w, uint32_t h, uint16_t nc,
                    uint32_t enumcs, const Buf *extra_jp2h) {
    Buf jp2 = {0};
    const uint8_t sig[4] = {0x0D, 0x0A, 0x87, 0x0A};
    emit_box(&jp2, "jP  ", sig, 4);
    Buf ftyp = {0};
    buf_bytes(&ftyp, "jp2 ", 4);
    buf_u32(&ftyp, 0);
    buf_bytes(&ftyp, "jp2 ", 4);
    emit_box(&jp2, "ftyp", ftyp.p, ftyp.n);
    buf_free(&ftyp);

    Buf jp2h = {0};
    Buf ihdr = {0};
    buf_u32(&ihdr, h); buf_u32(&ihdr, w);
    buf_u16(&ihdr, nc); buf_u8(&ihdr, 7); buf_u8(&ihdr, 7); buf_u8(&ihdr, 0); buf_u8(&ihdr, 0);
    emit_box(&jp2h, "ihdr", ihdr.p, ihdr.n);
    buf_free(&ihdr);

    Buf colr = {0};
    buf_u8(&colr, 1); buf_u8(&colr, 0); buf_u8(&colr, 0); buf_u32(&colr, enumcs);
    emit_box(&jp2h, "colr", colr.p, colr.n);
    buf_free(&colr);

    if (extra_jp2h && extra_jp2h->n > 0) buf_bytes(&jp2h, extra_jp2h->p, extra_jp2h->n);
    emit_box(&jp2, "jp2h", jp2h.p, jp2h.n);
    buf_free(&jp2h);

    emit_box(&jp2, "jp2c", cs->p, cs->n);
    return jp2;
}

// ================================================================
// Casos de prueba
// ================================================================

static void test_entradas_invalidas(void) {
    uint8_t *out = NULL;
    int w = 0, h = 0, c = 0;
    EXIGIR(jpx_decodificar(NULL, 0, &out, &w, &h, &c) == A_ERR_FORMATO, "NULL");
    uint8_t junk[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    EXIGIR(jpx_decodificar(junk, sizeof junk, &out, &w, &h, &c) == A_ERR_FORMATO, "basura");
    uint8_t soc[2] = {0xFF, 0x4F};
    EXIGIR(jpx_decodificar(soc, sizeof soc, &out, &w, &h, &c) == A_ERR_FORMATO, "solo SOC");
    // Caja JP2 truncada
    const uint8_t bad_jp2[] = {
        0, 0, 0, 12, 'j', 'P', ' ', ' ', 0x0D, 0x0A, 0x87, 0x0A,
        0, 0, 0, 64, 'j', 'p', '2', 'h'
    };
    EXIGIR(jpx_decodificar(bad_jp2, sizeof bad_jp2, &out, &w, &h, &c) == A_ERR_FORMATO, "jp2h truncada");
}

static void test_hostiles(void) {
    uint8_t *out = NULL;
    int w = 0, h = 0, c = 0;

    // 1. SIZ duplicado
    Buf b = {0};
    buf_u16(&b, 0xFF4F);
    emit_siz(&b, 8, 8, 0, 0, 8, 8, 1, NULL, NULL, 8);
    emit_siz(&b, 64, 64, 0, 0, 64, 64, 1, NULL, NULL, 8);
    emit_cod(&b, 0, 0, 1, 0, 0, 0, 1);
    emit_qcd_none(&b, 2, 8);
    EXIGIR(jpx_decodificar(b.p, b.n, &out, &w, &h, &c) == A_ERR_FORMATO, "SIZ doble");
    buf_free(&b);

    // 2. Origen pasado primera tesela (tesela vacía)
    b = (Buf){0};
    buf_u16(&b, 0xFF4F);
    emit_siz(&b, 1000, 1000, 1000, 0, 500, 1000, 1, NULL, NULL, 8);
    emit_cod(&b, 0, 0, 1, 0, 0, 0, 1);
    emit_qcd_none(&b, 2, 8);
    EXIGIR(jpx_decodificar(b.p, b.n, &out, &w, &h, &c) == A_ERR_FORMATO, "tesela vacia");
    buf_free(&b);

    // 3. Componente vacío por submuestreo
    b = (Buf){0};
    uint8_t xr[2] = {1, 255}, yr[2] = {1, 1};
    buf_u16(&b, 0xFF4F);
    emit_siz(&b, 199, 200, 1, 0, 200, 200, 2, xr, yr, 8);
    emit_cod(&b, 0, 0, 1, 0, 0, 0, 1);
    emit_qcd_none(&b, 2, 8);
    EXIGIR(jpx_decodificar(b.p, b.n, &out, &w, &h, &c) == A_ERR_FORMATO, "componente vacio");
    buf_free(&b);

    // 4. Demasiados componentes (> 16)
    b = (Buf){0};
    buf_u16(&b, 0xFF4F);
    emit_siz(&b, 16, 16, 0, 0, 16, 16, 20, NULL, NULL, 8);
    emit_cod(&b, 0, 0, 1, 0, 0, 0, 1);
    emit_qcd_none(&b, 2, 8);
    EXIGIR(jpx_decodificar(b.p, b.n, &out, &w, &h, &c) == A_ERR_LIMITE, "componentes > 16");
    buf_free(&b);

    // 5. Dimensión enorme (32768x32768x3 > 64 MiB)
    b = (Buf){0};
    buf_u16(&b, 0xFF4F);
    emit_siz(&b, 32768, 32768, 0, 0, 32768, 32768, 3, NULL, NULL, 8);
    emit_cod(&b, 0, 0, 1, 0, 0, 0, 1);
    emit_qcd_none(&b, 2, 8);
    EXIGIR(jpx_decodificar(b.p, b.n, &out, &w, &h, &c) == A_ERR_LIMITE, "lado enorme");
    buf_free(&b);

    // 6. Demasiadas teselas (100x100 = 10000 > 4096)
    b = (Buf){0};
    buf_u16(&b, 0xFF4F);
    emit_siz(&b, 100, 100, 0, 0, 1, 1, 1, NULL, NULL, 8);
    emit_cod(&b, 0, 0, 1, 0, 0, 0, 1);
    emit_qcd_none(&b, 2, 8);
    EXIGIR(jpx_decodificar(b.p, b.n, &out, &w, &h, &c) == A_ERR_LIMITE, "teselas > 4096");
    buf_free(&b);

    // 7. Demasiados bloques de código (1024x1024 con bloques 4x4 = 65536+; 2048x2048 > 65536)
    b = (Buf){0};
    buf_u16(&b, 0xFF4F);
    emit_siz(&b, 2048, 2048, 0, 0, 2048, 2048, 1, NULL, NULL, 8);
    buf_u16(&b, 0xFF52); buf_u16(&b, 12);
    buf_u8(&b, 0); buf_u8(&b, 0); buf_u16(&b, 1); buf_u8(&b, 0);
    buf_u8(&b, 0); buf_u8(&b, 0); buf_u8(&b, 0);  // cb 4x4
    buf_u8(&b, 0); buf_u8(&b, 1);
    emit_qcd_none(&b, 2, 8);
    emit_sot_sod(&b, 0, 0, 1, (const uint8_t[]){0}, 1);
    buf_u16(&b, 0xFFD9);
    EXIGIR(jpx_decodificar(b.p, b.n, &out, &w, &h, &c) == A_ERR_LIMITE, "bloques > 65536");
    buf_free(&b);
}

static void test_gris_y_flags(void) {
    uint8_t img[8 * 8];
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            img[y * 8 + x] = (uint8_t)((x * 32 + y * 17) & 0xFF);

    const uint8_t flags[] = {0x00, 0x02, 0x20, 0x22, 0x08, 0x2A};  // normal, RESET, SEGSYM, RESET+SEGSYM, VERT_CAUSAL, combo
    for (size_t fi = 0; fi < sizeof flags; fi++) {
        for (uint8_t prog = 0; prog < 5; prog++) {
            uint8_t scod = (uint8_t)(fi == 0 ? 0x06 : 0x00);  // SOP+EPH en primera vuelta
            Buf cs = build_j2k_simple(8, 8, 1, img, scod, prog, 0, flags[fi], NULL, NULL);
            uint8_t *out = NULL;
            int w = 0, h = 0, c = 0;
            AEstado st = jpx_decodificar(cs.p, cs.n, &out, &w, &h, &c);
            buf_free(&cs);
            EXIGIR(st == A_OK && w == 8 && h == 8 && c == 1, "gris decode ok");
            EXIGIR(memcmp(out, img, sizeof img) == 0, "gris exacto");
            free(out);
        }
    }
}

static void test_rgb_y_submuestreo(void) {
    uint8_t rgb[8 * 8 * 3];
    for (int y = 0; y < 8; y++) {
        for (int x = 0; x < 8; x++) {
            size_t i = (size_t)(y * 8 + x) * 3;
            rgb[i + 0] = (uint8_t)(x * 30);
            rgb[i + 1] = (uint8_t)(y * 30);
            rgb[i + 2] = (uint8_t)(200 - x * 20);
        }
    }
    Buf cs = build_j2k_simple(8, 8, 3, rgb, 0, 0, 0, 0, NULL, NULL);
    uint8_t *out = NULL; int w = 0, h = 0, c = 0;
    AEstado st = jpx_decodificar(cs.p, cs.n, &out, &w, &h, &c);
    buf_free(&cs);
    EXIGIR(st == A_OK && w == 8 && h == 8 && c == 3, "rgb decode ok");
    EXIGIR(memcmp(out, rgb, sizeof rgb) == 0, "rgb exacto");
    free(out);

    // Submuestreo 4:2:0 en Cb/Cr (XRsiz/YRsiz = {1,2,2})
    uint8_t sy[8 * 8 * 3];
    for (int i = 0; i < 64; i++) { sy[i * 3] = 128; sy[i * 3 + 1] = 128; sy[i * 3 + 2] = 200; }
    uint8_t xr[3] = {1, 2, 2}, yr[3] = {1, 2, 2};
    cs = build_j2k_simple(8, 8, 3, sy, 0, 0, 0, 0, xr, yr);
    Buf jp2 = wrap_jp2(&cs, 8, 8, 3, 18, NULL);  // colr 18 = sYCC
    buf_free(&cs);
    st = jpx_decodificar(jp2.p, jp2.n, &out, &w, &h, &c);
    buf_free(&jp2);
    EXIGIR(st == A_OK && w == 8 && h == 8 && c == 3, "sYCC 4:2:0 ok");
    // Y=128, Cb=128, Cr=200 -> R = 128 + 1.402*72 = 229, G = 128 - 0.714136*72 = 77, B = 128
    EXIGIR(abs((int)out[0] - 229) <= 2 && abs((int)out[1] - 77) <= 2 && abs((int)out[2] - 128) <= 2,
           "sYCC color correcto");
    free(out);
}

static void test_paleta_pclr_cmap(void) {
    // 4x4 índices 0..3 mapeados por pclr a RGB
    uint8_t idx[16] = {0, 1, 2, 3, 3, 2, 1, 0, 0, 0, 2, 2, 1, 1, 3, 3};
    Buf cs = build_j2k_simple(4, 4, 1, idx, 0, 0, 0, 0, NULL, NULL);

    Buf extra = {0};
    Buf pclr = {0};
    buf_u16(&pclr, 4);  // NE=4
    buf_u8(&pclr, 3);   // NPC=3
    buf_u8(&pclr, 7); buf_u8(&pclr, 7); buf_u8(&pclr, 7);  // 8-bit unsigned
    const uint8_t pal[4][3] = {
        {255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {255, 255, 0}
    };
    buf_bytes(&pclr, pal, sizeof pal);
    emit_box(&extra, "pclr", pclr.p, pclr.n);
    buf_free(&pclr);

    Buf cmap = {0};
    for (int k = 0; k < 3; k++) {
        buf_u16(&cmap, 0);
        buf_u8(&cmap, 1);  // MTYP=1 palette
        buf_u8(&cmap, (uint8_t)k);
    }
    emit_box(&extra, "cmap", cmap.p, cmap.n);
    buf_free(&cmap);

    Buf jp2 = wrap_jp2(&cs, 4, 4, 1, 16, &extra);
    buf_free(&extra);
    buf_free(&cs);

    uint8_t *out = NULL; int w = 0, h = 0, c = 0;
    AEstado st = jpx_decodificar(jp2.p, jp2.n, &out, &w, &h, &c);
    EXIGIR(st == A_OK && w == 4 && h == 4 && c == 3, "paleta ok");
    for (int i = 0; i < 16; i++) {
        EXIGIR(out[i * 3 + 0] == pal[idx[i]][0] &&
               out[i * 3 + 1] == pal[idx[i]][1] &&
               out[i * 3 + 2] == pal[idx[i]][2],
               "paleta rgb exacto");
    }
    free(out);

    // Modo crudo: omite pclr/colr=sRGB y devuelve índices 1 canal intactos.
    uint8_t *raw = NULL; int rw = 0, rh = 0, rc = 0;
    AEstado rst = jpx_decodificar_crudo(jp2.p, jp2.n, &raw, &rw, &rh, &rc);
    buf_free(&jp2);
    EXIGIR(rst == A_OK && rw == 4 && rh == 4 && rc == 1, "paleta cruda 1 canal ok");
    if (raw) {
        EXIGIR(memcmp(raw, idx, sizeof idx) == 0, "paleta cruda índices exactos");
        free(raw);
    }
}

static void test_cmyk_y_cdef(void) {
    uint8_t cmyk[4 * 4 * 4];
    for (int i = 0; i < 16; i++) {
        cmyk[i * 4 + 0] = 10;
        cmyk[i * 4 + 1] = 20;
        cmyk[i * 4 + 2] = 30;
        cmyk[i * 4 + 3] = (uint8_t)(i * 15);
    }
    Buf cs = build_j2k_simple(4, 4, 4, cmyk, 0, 0, 0, 0, NULL, NULL);
    Buf jp2 = wrap_jp2(&cs, 4, 4, 4, 12, NULL);  // colr 12 = CMYK
    uint8_t *out = NULL; int w = 0, h = 0, c = 0;
    AEstado st = jpx_decodificar(jp2.p, jp2.n, &out, &w, &h, &c);
    buf_free(&jp2);
    EXIGIR(st == A_OK && w == 4 && h == 4 && c == 4, "CMYK ok");
    EXIGIR(memcmp(out, cmyk, sizeof cmyk) == 0, "CMYK exacto");
    free(out);

    // Mismo codestream 4-comp con colr=16 (sRGB) + cdef RGBA -> debe salir c=3 (RGB)
    Buf extra = {0};
    Buf cdef = {0};
    buf_u16(&cdef, 4);
    buf_u16(&cdef, 0); buf_u16(&cdef, 0); buf_u16(&cdef, 1);
    buf_u16(&cdef, 1); buf_u16(&cdef, 0); buf_u16(&cdef, 2);
    buf_u16(&cdef, 2); buf_u16(&cdef, 0); buf_u16(&cdef, 3);
    buf_u16(&cdef, 3); buf_u16(&cdef, 1); buf_u16(&cdef, 0);  // alpha
    emit_box(&extra, "cdef", cdef.p, cdef.n);
    buf_free(&cdef);
    jp2 = wrap_jp2(&cs, 4, 4, 4, 16, &extra);
    buf_free(&extra);
    buf_free(&cs);
    st = jpx_decodificar(jp2.p, jp2.n, &out, &w, &h, &c);
    buf_free(&jp2);
    EXIGIR(st == A_OK && w == 4 && h == 4 && c == 3, "RGBA cdef -> RGB ok");
    EXIGIR(out[0] == 10 && out[1] == 20 && out[2] == 30, "RGBA valores RGB");
    free(out);
}

static void test_multitesela(void) {
    // 2x2 teselas de 4x4 -> imagen 8x8 gris
    Buf cs = {0};
    buf_u16(&cs, 0xFF4F);
    emit_siz(&cs, 8, 8, 0, 0, 4, 4, 1, NULL, NULL, 8);
    emit_cod(&cs, 0, 0, 1, 0, 0, 0, 1);
    emit_qcd_none(&cs, 2, 8);
    const int vals[4] = {20, 90, 160, 230};
    for (int t = 0; t < 4; t++) {
        int32_t block[16];
        for (int i = 0; i < 16; i++) block[i] = vals[t] - 128;
        int zbp = 0, passes = 0;
        Buf cb = encode_ll_cblk(block, 4, 4, 9, 0, &zbp, &passes);
        Buf pkt = build_single_cblk_pkt(&cb, zbp, passes, 0);
        emit_sot_sod(&cs, (uint16_t)t, 0, 1, pkt.p, pkt.n);
        buf_free(&pkt);
        buf_free(&cb);
    }
    buf_u16(&cs, 0xFFD9);
    uint8_t *out = NULL; int w = 0, h = 0, c = 0;
    AEstado st = jpx_decodificar(cs.p, cs.n, &out, &w, &h, &c);
    buf_free(&cs);
    EXIGIR(st == A_OK && w == 8 && h == 8 && c == 1, "multitesela ok");
    EXIGIR(out[0 * 8 + 0] == 20 && out[0 * 8 + 4] == 90 &&
           out[4 * 8 + 0] == 160 && out[4 * 8 + 4] == 230,
           "cuadrantes multitesela exactos");
    free(out);
}

static void test_paralelo_cblks(void) {
    // 16x16 RGB con bloques de código 4x4 y precintos 4x4 -> 4x4x3 = 48 bloques
    // en una sola tesela (>= 16): ejercita el reparto paralelo de Tier-1 y IDWT.
    const int w = 16, h = 16, nc = 3;
    uint8_t img[16 * 16 * 3];
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            size_t i = ((size_t)y * (size_t)w + (size_t)x) * 3u;
            img[i + 0] = (uint8_t)((x * 13 + y * 7 + 11) & 0xFF);
            img[i + 1] = (uint8_t)((x * 5 + y * 19 + 43) & 0xFF);
            img[i + 2] = (uint8_t)((x * 23 ^ y * 17) & 0xFF);
        }
    }
    Buf cs = {0};
    buf_u16(&cs, 0xFF4F);
    emit_siz(&cs, (uint32_t)w, (uint32_t)h, 0, 0, (uint32_t)w, (uint32_t)h, (uint16_t)nc,
             NULL, NULL, 8);
    // COD: SCOD=0x01 (precintos), prog=LRCP, 1 capa, sin MCT, 0 niveles, cb 4x4 (0,0), 5-3.
    buf_u16(&cs, 0xFF52);
    buf_u16(&cs, 13);
    buf_u8(&cs, 0x01);  // precintos explícitos
    buf_u8(&cs, 0);     // LRCP
    buf_u16(&cs, 1);    // nlayers
    buf_u8(&cs, 0);     // mct
    buf_u8(&cs, 0);     // nlevels
    buf_u8(&cs, 0);     // cbw_exp = 0 -> 4
    buf_u8(&cs, 0);     // cbh_exp = 0 -> 4
    buf_u8(&cs, 0);     // cbsty
    buf_u8(&cs, 1);     // 5-3
    buf_u8(&cs, 0x22);  // ppx=2, ppy=2 -> precinto 4x4
    emit_qcd_none(&cs, 2, 8);

    Buf body = {0};
    for (int c = 0; c < nc; c++) {
        for (int py = 0; py < 4; py++) {
            for (int px = 0; px < 4; px++) {
                int32_t blk[16];
                for (int y = 0; y < 4; y++) {
                    for (int x = 0; x < 4; x++) {
                        int gx = px * 4 + x;
                        int gy = py * 4 + y;
                        blk[y * 4 + x] = (int32_t)img[(gy * w + gx) * 3 + c] - 128;
                    }
                }
                int zbp = 0, passes = 0;
                Buf cb = encode_ll_cblk(blk, 4, 4, 9, 0, &zbp, &passes);
                Buf pkt = build_single_cblk_pkt(&cb, zbp, passes, 0);
                buf_bytes(&body, pkt.p, pkt.n);
                buf_free(&pkt);
                buf_free(&cb);
            }
        }
    }
    emit_sot_sod(&cs, 0, 0, 1, body.p, body.n);
    buf_u16(&cs, 0xFFD9);
    buf_free(&body);

    uint8_t *out = NULL;
    int ow = 0, oh = 0, oc = 0;
    AEstado st = jpx_decodificar(cs.p, cs.n, &out, &ow, &oh, &oc);
    buf_free(&cs);
    EXIGIR(st == A_OK && ow == w && oh == h && oc == nc, "paralelo 48 cblks ok");
    EXIGIR(memcmp(out, img, sizeof img) == 0, "paralelo 48 cblks exacto bit a bit");
    free(out);
}

int main(void) {
    test_entradas_invalidas();
    test_hostiles();
    test_gris_y_flags();
    test_rgb_y_submuestreo();
    test_paleta_pclr_cmap();
    test_cmyk_y_cdef();
    test_multitesela();
    test_paralelo_cblks();
    if (fallos == 0) {
        printf("test_jpx: OK (8 grupos)\n");
        return 0;
    }
    fprintf(stderr, "test_jpx: %d fallo(s)\n", fallos);
    return 1;
}
