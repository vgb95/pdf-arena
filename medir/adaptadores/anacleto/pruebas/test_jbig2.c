// Pruebas autónomas del decodificador JBIG2 (src/jbig2.c).
// No depende de ficheros externos: construye flujos JBIG2 mínimos y hostiles en memoria.

#include "jbig2.h"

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

static void buf_libre(Buf *b) {
    free(b->p);
    memset(b, 0, sizeof *b);
}

static void buf_push(Buf *b, uint8_t v) {
    if (b->n == b->cap) {
        size_t nc = b->cap ? b->cap * 2 : 128;
        b->p = realloc(b->p, nc);
        b->cap = nc;
    }
    b->p[b->n++] = v;
}

static void buf_bytes(Buf *b, const void *src, size_t len) {
    for (size_t i = 0; i < len; i++) buf_push(b, ((const uint8_t *)src)[i]);
}

static void buf_u16(Buf *b, uint16_t v) {
    buf_push(b, (uint8_t)(v >> 8));
    buf_push(b, (uint8_t)v);
}

static void buf_u32(Buf *b, uint32_t v) {
    buf_push(b, (uint8_t)(v >> 24));
    buf_push(b, (uint8_t)(v >> 16));
    buf_push(b, (uint8_t)(v >> 8));
    buf_push(b, (uint8_t)v);
}

static void emit_seg(Buf *dst, uint32_t num, uint8_t type,
                     const uint32_t *refs, uint32_t nrefs,
                     uint8_t page, const uint8_t *payload, size_t plen) {
    buf_u32(dst, num);
    buf_push(dst, type & 0x3Fu);
    buf_push(dst, (uint8_t)(nrefs << 5));
    for (uint32_t i = 0; i < nrefs; i++) {
        if (num <= 256u) buf_push(dst, (uint8_t)refs[i]);
        else if (num <= 65536u) buf_u16(dst, (uint16_t)refs[i]);
        else buf_u32(dst, refs[i]);
    }
    buf_push(dst, page);
    buf_u32(dst, (uint32_t)plen);
    buf_bytes(dst, payload, plen);
}

static void emit_page_info(Buf *dst, uint32_t seg, uint32_t w, uint32_t h, uint8_t flags) {
    Buf p = {0};
    buf_u32(&p, w);
    buf_u32(&p, h);
    buf_u32(&p, 0);
    buf_u32(&p, 0);
    buf_push(&p, flags);
    buf_u16(&p, 0);
    emit_seg(dst, seg, 48, NULL, 0, 1, p.p, p.n);
    buf_libre(&p);
}

// Escritor de bits MSB-first para generar flujos MMR y Huffman mínimos.
typedef struct {
    Buf b;
    uint8_t cur;
    int nb;
} BitW;

static void bw_bit(BitW *w, int bit) {
    w->cur = (uint8_t)((w->cur << 1) | (bit & 1));
    w->nb++;
    if (w->nb == 8) {
        buf_push(&w->b, w->cur);
        w->cur = 0;
        w->nb = 0;
    }
}

static void bw_bits(BitW *w, uint32_t val, int n) {
    for (int i = n - 1; i >= 0; i--) bw_bit(w, (int)((val >> i) & 1u));
}

static void bw_str(BitW *w, const char *s) {
    for (; *s; s++) bw_bit(w, *s == '1');
}

static void bw_flush(BitW *w) {
    if (w->nb > 0) {
        w->cur = (uint8_t)(w->cur << (8 - w->nb));
        buf_push(&w->b, w->cur);
        w->cur = 0;
        w->nb = 0;
    }
}

static void emit_mmr_region(Buf *dst, uint32_t seg, uint32_t w, uint32_t h,
                            uint32_t x, uint32_t y, uint8_t comb,
                            const uint8_t *mmr, size_t mmr_n) {
    Buf p = {0};
    buf_u32(&p, w);
    buf_u32(&p, h);
    buf_u32(&p, x);
    buf_u32(&p, y);
    buf_push(&p, comb);
    buf_push(&p, 0x01);  // MMR = 1
    buf_bytes(&p, mmr, mmr_n);
    emit_seg(dst, seg, 39, NULL, 0, 1, p.p, p.n);
    buf_libre(&p);
}

static int get_px(const uint8_t *bm, int stride, int x, int y) {
    return (bm[(size_t)y * (size_t)stride + (size_t)(x >> 3)] >> (7 - (x & 7))) & 1;
}

static void probar_entradas_invalidas(void) {
    uint8_t *out = NULL;
    int w = 0, h = 0, s = 0;
    uint8_t dummy[1] = {0};
    EXIGIR(jbig2_decodificar(NULL, 0, NULL, 0, &out, &w, &h, &s) != A_OK, "NULL debe fallar");
    EXIGIR(jbig2_decodificar(dummy, 0, NULL, 0, &out, &w, &h, &s) != A_OK, "len=0 debe fallar");
    EXIGIR(jbig2_decodificar(dummy, 1, NULL, 0, NULL, &w, &h, &s) != A_OK, "out NULL debe fallar");
    EXIGIR(jbig2_decodificar(dummy, 1, NULL, 0, &out, &w, &h, &s) != A_OK, "cabecera truncada");
}

static void probar_hostil_region_enorme(void) {
    Buf st = {0}, r = {0};
    emit_page_info(&st, 0, 30000, 30000, 0);
    buf_u32(&r, 30000);
    buf_u32(&r, 30000);
    buf_u32(&r, 0);
    buf_u32(&r, 0);
    buf_push(&r, 0);
    buf_push(&r, 0);
    const uint8_t at_tail[] = {3, 0xFF, 0xFD, 0xFF, 2, 0xFE, 0xFE, 0xFE, 0x12, 0x34, 0x56, 0x78};
    buf_bytes(&r, at_tail, sizeof at_tail);
    emit_seg(&st, 1, 38, NULL, 0, 1, r.p, r.n);
    buf_libre(&r);

    uint8_t *out = NULL;
    int w = 0, h = 0, s = 0;
    AEstado e = jbig2_decodificar(st.p, st.n, NULL, 0, &out, &w, &h, &s);
    buf_libre(&st);
    free(out);
    EXIGIR(e == A_ERR_LIMITE, "region 30000x30000 debe devolver A_ERR_LIMITE");
    EXIGIR(out == NULL, "out debe ser NULL al fallar");
}

static void probar_hostil_simbolos_miles(void) {
    Buf st = {0}, d = {0};
    emit_page_info(&st, 0, 64, 64, 0);
    const uint8_t head[] = {0, 0, 3, 0xFF, 0xFD, 0xFF, 2, 0xFE, 0xFE, 0xFE};
    buf_bytes(&d, head, sizeof head);
    buf_u32(&d, 1);
    buf_u32(&d, 2000000000u);
    const uint8_t tail[] = {0x12, 0x34, 0x56, 0x78};
    buf_bytes(&d, tail, sizeof tail);
    emit_seg(&st, 1, 0, NULL, 0, 1, d.p, d.n);
    buf_libre(&d);

    uint8_t *out = NULL;
    int w = 0, h = 0, s = 0;
    AEstado e = jbig2_decodificar(st.p, st.n, NULL, 0, &out, &w, &h, &s);
    buf_libre(&st);
    free(out);
    EXIGIR(e == A_ERR_LIMITE, "2B simbolos debe devolver A_ERR_LIMITE");
    EXIGIR(out == NULL, "out debe ser NULL al fallar");
}

static void probar_hostiles_extra(void) {
    uint8_t *out = NULL;
    int w = 0, h = 0, s = 0;

    // 1. dlen = 0xFFFFFFFF en segmento no-38 (tipo 39).
    Buf st = {0};
    buf_u32(&st, 0);
    buf_push(&st, 39);
    buf_push(&st, 0);
    buf_push(&st, 1);
    buf_u32(&st, 0xFFFFFFFFu);
    EXIGIR(jbig2_decodificar(st.p, st.n, NULL, 0, &out, &w, &h, &s) == A_ERR_FORMATO,
           "dlen desconocido en tipo 39 debe fallar");
    buf_libre(&st);

    // 2. ref_count largo excesivo.
    buf_u32(&st, 0);
    buf_push(&st, 6);
    buf_u32(&st, 0xE0010000u);
    EXIGIR(jbig2_decodificar(st.p, st.n, NULL, 0, &out, &w, &h, &s) == A_ERR_LIMITE,
           "ref_count excesivo debe devolver A_ERR_LIMITE");
    buf_libre(&st);

    // 3. gray_max enorme en diccionario de patrones.
    Buf pd = {0};
    buf_push(&pd, 1);
    buf_push(&pd, 4);
    buf_push(&pd, 4);
    buf_u32(&pd, 0xFFFFFFFFu);
    emit_page_info(&st, 0, 16, 16, 0);
    emit_seg(&st, 1, 16, NULL, 0, 1, pd.p, pd.n);
    buf_libre(&pd);
    EXIGIR(jbig2_decodificar(st.p, st.n, NULL, 0, &out, &w, &h, &s) == A_ERR_LIMITE,
           "gray_max enorme debe devolver A_ERR_LIMITE");
    buf_libre(&st);

    // 4. Tabla Huffman personalizada con HTHIGH < HTLOW.
    Buf ht = {0};
    buf_push(&ht, 0);
    buf_u32(&ht, 10);
    buf_u32(&ht, 5);
    emit_seg(&st, 0, 53, NULL, 0, 0, ht.p, ht.n);
    buf_libre(&ht);
    EXIGIR(jbig2_decodificar(st.p, st.n, NULL, 0, &out, &w, &h, &s) == A_ERR_FORMATO,
           "tabla Huffman invertida debe fallar");
    buf_libre(&st);

    // 5. Región de texto con SBNUMINSTANCES enorme.
    Buf tr = {0};
    buf_u32(&tr, 16);
    buf_u32(&tr, 16);
    buf_u32(&tr, 0);
    buf_u32(&tr, 0);
    buf_push(&tr, 0);
    buf_u16(&tr, 0);
    buf_u32(&tr, 0xFFFFFFFFu);
    emit_page_info(&st, 0, 16, 16, 0);
    emit_seg(&st, 1, 6, NULL, 0, 1, tr.p, tr.n);
    buf_libre(&tr);
    EXIGIR(jbig2_decodificar(st.p, st.n, NULL, 0, &out, &w, &h, &s) == A_ERR_LIMITE,
           "num_instances enorme debe devolver A_ERR_LIMITE");
    buf_libre(&st);

    // 6. Bucle con marcador 0xFF 0xAC repetido y num_instances grande no debe colgarse.
    Buf sd = {0}, tx = {0};
    emit_page_info(&st, 0, 16, 16, 0);
    buf_u16(&sd, 0x0001);  // SDHUFF = 1
    buf_u32(&sd, 1);
    buf_u32(&sd, 1);
    BitW sw = {0};
    bw_str(&sw, "0");   // HCDH = 1
    bw_str(&sw, "10");  // DW = 1 -> w=1, h=1
    bw_str(&sw, "111111");  // OOB
    bw_str(&sw, "00000");   // BMSIZE = 0 (sin comprimir)
    bw_flush(&sw);
    buf_push(&sw.b, 0x80);  // 1 pixel negro
    bw_str(&sw, "00000");   // EXRUN = 0 (no export)
    bw_str(&sw, "00001");   // EXRUN = 1 (export)
    bw_flush(&sw);
    buf_bytes(&sd, sw.b.p, sw.b.n);
    buf_libre(&sw.b);
    emit_seg(&st, 1, 0, NULL, 0, 1, sd.p, sd.n);
    buf_libre(&sd);

    buf_u32(&tx, 16);
    buf_u32(&tx, 16);
    buf_u32(&tx, 0);
    buf_u32(&tx, 0);
    buf_push(&tx, 0);
    buf_u16(&tx, 0);  // aritmético
    buf_u32(&tx, 500000u);
    buf_push(&tx, 0xFF);
    buf_push(&tx, 0xAC);
    uint32_t r1 = 1;
    emit_seg(&st, 2, 6, &r1, 1, 1, tx.p, tx.n);
    buf_libre(&tx);
    EXIGIR(jbig2_decodificar(st.p, st.n, NULL, 0, &out, &w, &h, &s) == A_ERR_FORMATO,
           "marcador 0xFF 0xAC repetido debe abortar limpio");
    buf_libre(&st);
}

static void probar_mmr_y_padding(void) {
    // Imagen 13x4: fila 0 = blanco(3), negro(5), blanco(5);
    // fila 1..3 = idénticas con modo V(0).
    BitW bw = {0};
    // Fila 0 (ref blanca): modo H -> w3 ("1000"), b5 ("0011"), luego V(0) ("1") hasta fin.
    bw_str(&bw, "001");   // H
    bw_str(&bw, "1000");  // blanco 3
    bw_str(&bw, "0011");  // negro 5
    bw_str(&bw, "1");     // V(0) a1=b1=13 (color blanco)
    // Filas 1, 2, 3: 3 transiciones (3, 8, 13), cada una V(0) ("1").
    for (int y = 1; y < 4; y++) bw_str(&bw, "111");
    // EOFB
    bw_str(&bw, "000000000001000000000001");
    bw_flush(&bw);

    Buf st = {0};
    emit_page_info(&st, 0, 13, 4, 0);
    emit_mmr_region(&st, 1, 13, 4, 0, 0, 0, bw.b.p, bw.b.n);
    buf_libre(&bw.b);

    uint8_t *out = NULL;
    int w = 0, h = 0, stride = 0;
    AEstado e = jbig2_decodificar(st.p, st.n, NULL, 0, &out, &w, &h, &stride);
    EXIGIR(e == A_OK, "MMR basico debe decodificar");
    EXIGIR(w == 13 && h == 4 && stride == 2, "dimensiones/stride incorrectos");
    for (int y = 0; y < 4; y++) {
        for (int x = 0; x < 13; x++) {
            int esp = (x >= 3 && x < 8) ? 1 : 0;
            EXIGIR(get_px(out, stride, x, y) == esp, "polaridad/pixel MMR incorrecto");
        }
        // Bits de relleno (3 bits bajos) deben estar a 0.
        EXIGIR((out[y * stride + 1] & 0x07u) == 0, "bits de padding no son 0");
    }
    free(out);

    // Prefijos truncados: nunca crash ni fuga.
    for (size_t k = 0; k < st.n; k++) {
        uint8_t *t = NULL;
        int tw = 0, th = 0, ts = 0;
        (void)jbig2_decodificar(st.p, k, NULL, 0, &t, &tw, &th, &ts);
        free(t);
    }
    buf_libre(&st);
}

static void probar_pagina_franjas_y_operadores(void) {
    // Altura desconocida (0xFFFFFFFF), píxel por defecto = 1 (bit 2 = 0x04).
    // Región 0: 8x2 blanca en (0,0) con REPLACE (4).
    // Fin de franja y=1 (altura pasa a 2).
    // Región 1: 8x2 negra en (0,2) con XOR (2) sobre default 1 -> debe quedar 0.
    // Región 2: 4x2 negra en (2,2) con OR (0) -> bits 2..5 = 1 en y=2..3.
    BitW bw_w = {0}, bw_b = {0};
    // 8x2 todo blanco: V(0) por fila.
    bw_str(&bw_w, "11000000000001000000000001");
    bw_flush(&bw_w);
    // 8x2 todo negro: fila 0 H(w0, b8), fila 1 V(0) V(0).
    bw_str(&bw_b, "0010011010100010111000000000001000000000001");
    bw_flush(&bw_b);
    // 4x2 todo negro: fila 0 H(w0, b4), fila 1 V(0) V(0).
    BitW bw_b4 = {0};
    bw_str(&bw_b4, "0010011010101111000000000001000000000001");
    bw_flush(&bw_b4);

    Buf st = {0}, eos = {0};
    emit_page_info(&st, 0, 8, 0xFFFFFFFFu, 0x04);  // default_pixel = 1
    emit_mmr_region(&st, 1, 8, 2, 0, 0, 4, bw_w.b.p, bw_w.b.n);
    buf_u32(&eos, 1);
    emit_seg(&st, 2, 50, NULL, 0, 1, eos.p, eos.n);
    buf_libre(&eos);
    emit_mmr_region(&st, 3, 8, 2, 0, 2, 2, bw_b.b.p, bw_b.b.n);   // 1 XOR 1 = 0
    emit_mmr_region(&st, 4, 4, 2, 2, 2, 0, bw_b4.b.p, bw_b4.b.n); // OR bits 2..5
    emit_seg(&st, 5, 49, NULL, 0, 1, NULL, 0);  // End of Page
    buf_libre(&bw_w.b);
    buf_libre(&bw_b.b);
    buf_libre(&bw_b4.b);

    uint8_t *out = NULL;
    int w = 0, h = 0, stride = 0;
    AEstado e = jbig2_decodificar(st.p, st.n, NULL, 0, &out, &w, &h, &stride);
    buf_libre(&st);
    EXIGIR(e == A_OK && w == 8 && h == 4 && stride == 1, "franjas/altura desconocida fallo");
    EXIGIR(out[0] == 0x00 && out[1] == 0x00, "filas 0..1 deben ser 0x00");
    EXIGIR(out[2] == 0x3C && out[3] == 0x3C, "filas 2..3 deben ser 0x3C (XOR+OR)");
    free(out);
}

static void probar_globales_simbolos_y_huffman(void) {
    // Diccionario global (en globales) con 2 símbolos 4x4 sin comprimir:
    //   sym0: cuadrado lleno (0xF0 x 4)
    //   sym1: marco hueco (0xF0, 0x90, 0x90, 0xF0)
    // Región de texto Huffman en el flujo principal que coloca ambos en (0,0) y (6,0).
    Buf glob = {0}, mainb = {0}, sd = {0}, tx = {0};
    buf_u16(&sd, 0x0001);  // SDHUFF = 1, tablas B.4/B.2/B.1
    buf_u32(&sd, 2);       // num_ex = 2
    buf_u32(&sd, 2);       // num_new = 2
    BitW sw = {0};
    bw_str(&sw, "1110000");  // HCDH = 4 (B.4: 1110 + 000 = 4)
    bw_str(&sw, "1110001");  // DW = 4 (B.2: 1110 + 001 = 4)
    bw_str(&sw, "0");        // DW = 0 -> sym1 ancho 4
    bw_str(&sw, "111111");   // OOB
    bw_str(&sw, "00000");    // BMSIZE = 0 (sin comprimir)
    bw_flush(&sw);
    // Colectivo 8x4: [sym0 | sym1]
    buf_push(&sw.b, 0xFF);
    buf_push(&sw.b, 0xF9);
    buf_push(&sw.b, 0xF9);
    buf_push(&sw.b, 0xFF);
    bw_str(&sw, "00000");    // EXRUN = 0 (no export)
    bw_str(&sw, "00010");    // EXRUN = 2 (export ambos)
    bw_flush(&sw);
    buf_bytes(&sd, sw.b.p, sw.b.n);
    buf_libre(&sw.b);
    emit_seg(&glob, 1, 0, NULL, 0, 0, sd.p, sd.n);
    buf_libre(&sd);

    emit_page_info(&mainb, 0, 12, 4, 0);
    buf_u32(&tx, 12);
    buf_u32(&tx, 4);
    buf_u32(&tx, 0);
    buf_u32(&tx, 0);
    buf_push(&tx, 0);        // OR
    buf_u16(&tx, 0x0011);    // SBHUFF=1, REFCORNER=TOPLEFT(1)
    buf_u16(&tx, 0x0000);    // B.6, B.8, B.11, B.14, B.1
    buf_u32(&tx, 2);         // 2 instancias

    BitW tw = {0};
    // 35 runcodes de 4 bits: runcode[1] = 1 (len 1), resto 0 -> 1/2? Necesita Kraft=1:
    // runcode[1] = 1 -> espera: en tabla de runcodes, 0 es sin usar; ponemos rc[1]=1, rc[2]=1 -> Kraft=1.
    for (int i = 0; i < 35; i++) bw_bits(&tw, (i == 1 || i == 2) ? 1u : 0u, 4);
    // Longitudes para sym0, sym1: ambas 1 bit (rc=1 -> código "0").
    bw_str(&tw, "00");
    bw_flush(&tw);
    // Text region stream:
    //   STRIPT inicial (B.11): "0" -> 1 (STRIPT = -1)
    //   DT (B.11): "0" -> 1 (STRIPT = 0)
    //   DFS (B.6): "01" (preflen 2 = 0 + 7b) -> 0: "01" + "0000000"
    //   sym0: "0" (1 bit)
    //   IDS (B.8): code 2 -> pref 3? En B.8: 2 es preflen 5! Ver B.8: -1(4), 0..1(2), OOB(2), 4..19(3), 2(5)...
    //     B.8: 0..1 -> "00"+1b (2b), OOB -> "01" (2b), 4..19 -> "100"+4b (3b).
    //     No usamos IDS=2 sino IDS=3? Wait: curs tras sym0 vale 0+(4-1)=3. Para x=6 necesitamos IDS=3 (o DFS=0, IDS=3 -> curs=6).
    //     Usemos sym1 en x=8: IDS=5 (B.8: 4..19 = 100 + 0001).
    bw_str(&tw, "0");         // initial DT = 1 -> STRIPT = -1
    bw_str(&tw, "0");         // DT = 1 -> STRIPT = 0
    bw_str(&tw, "000000000"); // B.6 DFS = 0 (pref "00" + 7 bits)
    bw_str(&tw, "0");         // SYMID = 0 -> colocado en (0,0), curs = 3
    bw_str(&tw, "1000001");   // B.8 IDS = 5 (4+1) -> curs = 8
    bw_str(&tw, "1");         // SYMID = 1 -> colocado en (8,0), curs = 11
    bw_str(&tw, "01");        // B.8 OOB (fin de franja)
    bw_flush(&tw);

    buf_bytes(&tx, tw.b.p, tw.b.n);
    buf_libre(&tw.b);
    uint32_t r1 = 1;
    emit_seg(&mainb, 2, 6, &r1, 1, 1, tx.p, tx.n);
    buf_libre(&tx);

    uint8_t *out = NULL;
    int w = 0, h = 0, stride = 0;
    AEstado e = jbig2_decodificar(mainb.p, mainb.n, glob.p, glob.n, &out, &w, &h, &stride);
    buf_libre(&glob);
    buf_libre(&mainb);
    EXIGIR(e == A_OK && w == 12 && h == 4 && stride == 2, "Huffman global + texto fallo");
    // x=0..3 sym0 (1111), x=4..7 blanco (0000), x=8..11 sym1 (1111/1001/1001/1111)
    EXIGIR(out[0] == 0xF0 && out[1] == 0xF0, "fila 0 incorrecta");
    EXIGIR(out[2] == 0xF0 && out[3] == 0x90, "fila 1 incorrecta");
    EXIGIR(out[4] == 0xF0 && out[5] == 0x90, "fila 2 incorrecta");
    EXIGIR(out[6] == 0xF0 && out[7] == 0xF0, "fila 3 incorrecta");
    free(out);
}

static void probar_patrones_y_semitonos_mmr(void) {
    // Diccionario de 2 patrones 4x2 (MMR), colectivo 8x2:
    //   pat0 = todo blanco, pat1 = todo negro.
    //   fila 0: w4, b4 -> H(w4, b4); fila 1: V(0) V(0).
    BitW pbw = {0};
    bw_str(&pbw, "001");   // H
    bw_str(&pbw, "1011");  // w4
    bw_str(&pbw, "011");   // b4
    bw_str(&pbw, "11");    // V(0) V(0) -> fila 1
    bw_str(&pbw, "000000000001000000000001");
    bw_flush(&pbw);

    Buf pd = {0}, ht = {0}, st = {0};
    buf_push(&pd, 1);   // HDMMR = 1
    buf_push(&pd, 4);   // HDPW
    buf_push(&pd, 2);   // HDPH
    buf_u32(&pd, 1);    // GRAYMAX = 1 -> 2 patrones (1 bpp)
    buf_bytes(&pd, pbw.b.p, pbw.b.n);
    buf_libre(&pbw.b);

    // Semitono 8x2, rejilla 2x1: (0,0)=pat1, (1,0)=pat0 -> H(w0, b1) + EOFB.
    BitW hbw = {0};
    bw_str(&hbw, "001");        // H
    bw_str(&hbw, "00110101");   // w0
    bw_str(&hbw, "010");        // b1
    bw_str(&hbw, "1");          // V(0) a1=b1=2
    bw_str(&hbw, "000000000001000000000001");
    bw_flush(&hbw);

    emit_page_info(&st, 0, 8, 2, 0);
    emit_seg(&st, 1, 16, NULL, 0, 1, pd.p, pd.n);
    buf_libre(&pd);

    buf_u32(&ht, 8);
    buf_u32(&ht, 2);
    buf_u32(&ht, 0);
    buf_u32(&ht, 0);
    buf_push(&ht, 0);      // region comb OR
    buf_push(&ht, 0x01);   // HMMR=1, HCOMBOP=0
    buf_u32(&ht, 2);       // HGW
    buf_u32(&ht, 1);       // HGH
    buf_u32(&ht, 0);       // HGX
    buf_u32(&ht, 0);       // HGY
    buf_u16(&ht, 4 << 8);  // HRX = 4.0
    buf_u16(&ht, 0);       // HRY = 0
    buf_bytes(&ht, hbw.b.p, hbw.b.n);
    buf_libre(&hbw.b);
    uint32_t r1 = 1;
    emit_seg(&st, 2, 22, &r1, 1, 1, ht.p, ht.n);
    buf_libre(&ht);

    uint8_t *out = NULL;
    int w = 0, h = 0, stride = 0;
    AEstado e = jbig2_decodificar(st.p, st.n, NULL, 0, &out, &w, &h, &stride);
    buf_libre(&st);
    EXIGIR(e == A_OK && w == 8 && h == 2 && stride == 1, "semitono MMR fallo");
    EXIGIR(out[0] == 0xF0 && out[1] == 0xF0, "patron semitono incorrecto");
    free(out);
}

int main(void) {
    probar_entradas_invalidas();
    probar_hostil_region_enorme();
    probar_hostil_simbolos_miles();
    probar_hostiles_extra();
    probar_mmr_y_padding();
    probar_pagina_franjas_y_operadores();
    probar_globales_simbolos_y_huffman();
    probar_patrones_y_semitonos_mmr();
    if (fallos) {
        fprintf(stderr, "test_jbig2: %d fallo(s)\n", fallos);
        return 1;
    }
    printf("test_jbig2: todo correcto\n");
    return 0;
}
