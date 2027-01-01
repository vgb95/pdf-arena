// Pruebas del decodificador JPEG de Anacleto.
//
// No dependen de herramientas externas: el propio test construye JPEGs
// válidos en memoria (bloques 8x8 constantes y coeficientes AC conocidos)
// para cubrir cabecera, Huffman, predicción DC, reinicios, submuestreo de
// croma, progresivo, RGB directo, CMYK/YCCK y el API de filas.
//
// Con ANACLETO_PRUEBAS (lo que define ejecutar.sh) se compara además la ruta
// NEON del decodificador con la escalar, byte a byte, y se contrastan bloques
// aleatorios de IDCT.

#include "jpeg.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CAP_MAX 16384

static int fallos;

#define COMPRUEBA(cond, ...)                     \
    do {                                         \
        if (!(cond)) {                           \
            printf("FALLO línea %d: ", __LINE__); \
            printf(__VA_ARGS__);                 \
            printf("\n");                        \
            fallos++;                            \
        }                                        \
    } while (0)

// JPEG real para CI: rellenar con un fichero conocido (progresivo, 4:2:2,
// CMYK de Adobe) cuando haya herramienta para generarlo. En local no la hay.
static const uint8_t jpeg_real[] = {0};

// ------------------------------------------------------------------ escritor de bytes

typedef struct {
    uint8_t *d;
    size_t n, cap;
} Buf;

static void pone_byte(Buf *b, int v) {
    if (b->n < b->cap) b->d[b->n++] = (uint8_t)v;
}

static void pone_be16(Buf *b, int v) {
    pone_byte(b, v >> 8);
    pone_byte(b, v & 0xFF);
}

// ------------------------------------------------------------------ escritor de bits

typedef struct {
    Buf *b;
    uint32_t acc;
    int nbits;
} BitEsc;

static void bits_escribe(BitEsc *e, int valor, int n) {
    int i;
    for (i = n - 1; i >= 0; i--) {
        e->acc = (e->acc << 1) | (uint32_t)((valor >> i) & 1);
        e->nbits++;
        if (e->nbits == 8) {
            pone_byte(e->b, (int)e->acc);
            if (e->acc == 0xFF) pone_byte(e->b, 0);  // desescape
            e->acc = 0;
            e->nbits = 0;
        }
    }
}

static void bits_rellena(BitEsc *e) {
    while (e->nbits) bits_escribe(e, 1, 1);  // relleno de 1s
}

// ------------------------------------------------------------------ caso de prueba

typedef struct {
    int ancho, alto;
    int ncomp;
    int h[4], v[4];
    int valor[4];      // muestra constante por componente
    int progresivo;
    int dri;
    int adobe;         // -1 sin APP14; si no, transformación de Adobe
    int ac_comp;       // componente con AC no nulos (-1 ninguno)
    int ac_bloque;     // índice de bloque dentro del componente
    int ac_n;          // AC en las posiciones espectrales 1..ac_n (racha 0)
    int ac_val[8];     // valor de cada uno
} Caso;

static Caso caso_nuevo(int ancho, int alto, int ncomp) {
    Caso c;
    int i;
    memset(&c, 0, sizeof c);
    c.ancho = ancho;
    c.alto = alto;
    c.ncomp = ncomp;
    c.adobe = -1;
    c.ac_comp = -1;
    for (i = 0; i < ncomp; i++) {
        c.h[i] = 1;
        c.v[i] = 1;
    }
    return c;
}

static int hmax_de(const Caso *c) {
    int i, m = 1;
    for (i = 0; i < c->ncomp; i++)
        if (c->h[i] > m) m = c->h[i];
    return m;
}

static int vmax_de(const Caso *c) {
    int i, m = 1;
    for (i = 0; i < c->ncomp; i++)
        if (c->v[i] > m) m = c->v[i];
    return m;
}

static int mcu_x_de(const Caso *c) {
    int h = 8 * hmax_de(c);
    return (c->ancho + h - 1) / h;
}

static int mcu_y_de(const Caso *c) {
    int v = 8 * vmax_de(c);
    return (c->alto + v - 1) / v;
}

static int bloques_x_de(const Caso *c, int comp) {
    return mcu_x_de(c) * c->h[comp];
}

static int bloques_y_de(const Caso *c, int comp) {
    return mcu_y_de(c) * c->v[comp];
}

// ------------------------------------------------------------------ codificador mínimo

static int categoria(int v) {
    int s = 0;
    if (v < 0) v = -v;
    while (v) {
        s++;
        v >>= 1;
    }
    return s;
}

static int bits_valor(int v, int s) {
    return v < 0 ? v + (1 << s) - 1 : v;
}

// Escribe un AC no nulo con la tabla del test. (0,s) para s < 6 tiene código de
// s+1 bits (s unos y un 0); (0,6) es el código largo de 12 bits. Después va el
// valor. Solo hasta categoría 6, lo que da la tabla.
static void bits_ac(BitEsc *e, int v) {
    int s = categoria(v);
    if (s == 0) return;
    if (s > 6) {
        v = v < 0 ? -63 : 63;
        s = 6;
    }
    if (s == 6)
        bits_escribe(e, 4032, 12);  // (0,6): 111111000000
    else
        bits_escribe(e, (1 << (s + 1)) - 2, s + 1);
    bits_escribe(e, bits_valor(v, s), s);
}

// Tablas Huffman del test:
//   DC: 12 símbolos (categorías 0..11) de longitud 4 -> código = categoría.
//   AC: (0,0)..(0,5) con longitudes 1..6 y (0,6) con longitud 12: así se
//   ejercita también la subtabla de los códigos largos.
static void escribe_cabecera(Buf *b, const Caso *c) {
    int i,k;
    pone_byte(b, 0xFF);
    pone_byte(b, 0xD8);  // SOI

    pone_byte(b, 0xFF);
    pone_byte(b, 0xDB);  // DQT
    pone_be16(b, 2 + 1 + 64);
    pone_byte(b, 0x00);
    for (i = 0; i < 64; i++) pone_byte(b, 1);

    pone_byte(b, 0xFF);
    pone_byte(b, c->progresivo ? 0xC2 : 0xC0);  // SOF2 progresivo / SOF0 línea base
    pone_be16(b, 8 + 3 * c->ncomp);
    pone_byte(b, 8);
    pone_be16(b, c->alto);
    pone_be16(b, c->ancho);
    pone_byte(b, c->ncomp);
    for (i = 0; i < c->ncomp; i++) {
        pone_byte(b, i + 1);
        pone_byte(b, (c->h[i] << 4) | c->v[i]);
        pone_byte(b, 0);
    }

    pone_byte(b, 0xFF);
    pone_byte(b, 0xC4);  // DHT DC
    pone_be16(b, 2 + 1 + 16 + 12);
    pone_byte(b, 0x00);
    for (i = 0; i < 16; i++) pone_byte(b, i == 3 ? 12 : 0);
    for (i = 0; i < 12; i++) pone_byte(b, i);

    pone_byte(b, 0xFF);
    pone_byte(b, 0xC4);  // DHT AC
    pone_be16(b, 2 + 1 + 16 + 7);
    pone_byte(b, 0x10);
    for (i = 0; i < 16; i++) pone_byte(b, i < 6 || i == 11 ? 1 : 0);
    for (i = 0; i < 7; i++) pone_byte(b, i);

    if (c->dri > 0) {
        pone_byte(b, 0xFF);
        pone_byte(b, 0xDD);  // DRI
        pone_be16(b, 4);
        pone_be16(b, c->dri);
    }

    if (c->adobe >= 0) {
        pone_byte(b, 0xFF);
        pone_byte(b, 0xEE);  // APP14
        pone_be16(b, 2 + 12);
        for (k = 0; k < 5; k++) pone_byte(b, "Adobe"[k]);
        pone_be16(b, 100);
        pone_be16(b, 0);
        pone_be16(b, 0);
        pone_byte(b, c->adobe);
    }
}

static void escribe_sos(Buf *b, int ns, const int *comps, int ss, int se, int ah, int al) {
    int i;
    pone_byte(b, 0xFF);
    pone_byte(b, 0xDA);
    pone_be16(b, 6 + 2 * ns);
    pone_byte(b, ns);
    for (i = 0; i < ns; i++) {
        pone_byte(b, comps[i] + 1);
        pone_byte(b, 0x00);  // DC0/AC0
    }
    pone_byte(b, ss);
    pone_byte(b, se);
    pone_byte(b, (ah << 4) | al);
}

// Entropía de un escaneo DC (progresivo) o de un escaneo secuencial completo
// (con_ac). Los coeficientes son los de bloques constantes: DC = 8*(v-128).
static void entropia_dc(Buf *b, const Caso *c, int con_ac) {
    BitEsc e;
    int pred[4];
    int mcu_x = mcu_x_de(c), mcu_y = mcu_y_de(c);
    int mcu = 0;
    int my, mx, i, by, bx, a;

    e.b = b;
    e.acc = 0;
    e.nbits = 0;
    memset(pred, 0, sizeof pred);

    for (my = 0; my < mcu_y; my++) {
        for (mx = 0; mx < mcu_x; mx++) {
            if (c->dri > 0 && mcu > 0 && mcu % c->dri == 0) {
                bits_rellena(&e);
                pone_byte(b, 0xFF);
                pone_byte(b, 0xD0 + ((mcu / c->dri - 1) & 7));
                memset(pred, 0, sizeof pred);
            }
            mcu++;
            for (i = 0; i < c->ncomp; i++) {
                for (by = 0; by < c->v[i]; by++) {
                    for (bx = 0; bx < c->h[i]; bx++) {
                        int bloque = (my * c->v[i] + by) * bloques_x_de(c, i) +
                                     mx * c->h[i] + bx;
                        int dc = 8 * (c->valor[i] - 128);
                        int diff = dc - pred[i];
                        int s = categoria(diff);
                        pred[i] = dc;
                        bits_escribe(&e, s, 4);
                        if (s) bits_escribe(&e, bits_valor(diff, s), s);
                        if (con_ac) {
                            if (i == c->ac_comp && bloque == c->ac_bloque) {
                                for (a = 0; a < c->ac_n && a < 8; a++)
                                    bits_ac(&e, c->ac_val[a]);
                            }
                            bits_escribe(&e, 0, 1);  // EOB
                        }
                    }
                }
            }
        }
    }
    bits_rellena(&e);
}

// Escaneo AC progresivo de una componente: todos los bloques acaban en EOB.
static void entropia_ac_progresiva(Buf *b, const Caso *c, int comp) {
    BitEsc e;
    int total = bloques_x_de(c, comp) * bloques_y_de(c, comp);
    int i;
    e.b = b;
    e.acc = 0;
    e.nbits = 0;
    for (i = 0; i < total; i++) bits_escribe(&e, 0, 1);
    bits_rellena(&e);
}

static size_t construye_jpeg(uint8_t *dst, size_t cap, const Caso *c) {
    Buf b;
    int i;
    b.d = dst;
    b.n = 0;
    b.cap = cap;
    escribe_cabecera(&b, c);
    if (!c->progresivo) {
        int comps[4];
        for (i = 0; i < c->ncomp; i++) comps[i] = i;
        escribe_sos(&b, c->ncomp, comps, 0, 63, 0, 0);
        entropia_dc(&b, c, 1);
    } else {
        int comps[4];
        for (i = 0; i < c->ncomp; i++) comps[i] = i;
        escribe_sos(&b, c->ncomp, comps, 0, 0, 0, 0);  // DC
        entropia_dc(&b, c, 0);
        for (i = 0; i < c->ncomp; i++) {
            int uno = i;
            escribe_sos(&b, 1, &uno, 1, 63, 0, 0);  // AC
            entropia_ac_progresiva(&b, c, i);
        }
    }
    pone_byte(&b, 0xFF);
    pone_byte(&b, 0xD9);  // EOI
    return b.n;
}

// ------------------------------------------------------------------ utilidades de comprobación

typedef struct {
    int ancho, alto;
    uint8_t *rgb;
} Salida;

static int decodifica(const uint8_t *datos, size_t n, Salida *s) {
    Jpeg *j;
    s->rgb = NULL;
    s->ancho = 0;
    s->alto = 0;
    j = jpeg_abrir(datos, n);
    if (!j) return -1;
    if (jpeg_decodificar(j, &s->rgb, &s->ancho, &s->alto) != 0) {
        jpeg_libre(j);
        return -1;
    }
    jpeg_libre(j);
    return 0;
}

static uint8_t pixel(const Salida *s, int x, int y, int canal) {
    return s->rgb[((size_t)y * (size_t)s->ancho + (size_t)x) * 3 + (size_t)canal];
}

static void ycbcr_a_rgb(int y, int cb, int cr, int *r, int *g, int *b) {
    double dcb = cb - 128, dcr = cr - 128;
    int rr = (int)(y + 1.402 * dcr + 0.5);
    int gg = (int)(y - 0.344136 * dcb - 0.714136 * dcr + 0.5);
    int bb = (int)(y + 1.772 * dcb + 0.5);
    // La conversión real acota a 8 bits; el esperado debe hacer lo mismo.
    *r = rr < 0 ? 0 : (rr > 255 ? 255 : rr);
    *g = gg < 0 ? 0 : (gg > 255 ? 255 : gg);
    *b = bb < 0 ? 0 : (bb > 255 ? 255 : bb);
}

static int mul255(int a, int b) {
    int t = a * b + 128;
    return (t + (t >> 8)) >> 8;
}

// Comprueba que toda la imagen es del color pedido (tolerancia por canal).
static void comprueba_color_uniforme(const Salida *s, int r, int g, int b, int tol) {
    int x, y;
    for (y = 0; y < s->alto; y++) {
        for (x = 0; x < s->ancho; x++) {
            int dr = (int)pixel(s, x, y, 0) - r;
            int dg = (int)pixel(s, x, y, 1) - g;
            int db = (int)pixel(s, x, y, 2) - b;
            if (dr < 0) dr = -dr;
            if (dg < 0) dg = -dg;
            if (db < 0) db = -db;
            if (dr > tol || dg > tol || db > tol) {
                COMPRUEBA(0, "color inesperado en (%d,%d): %d,%d,%d; esperado %d,%d,%d",
                          x, y, pixel(s, x, y, 0), pixel(s, x, y, 1), pixel(s, x, y, 2),
                          r, g, b);
                return;
            }
        }
    }
}

// ------------------------------------------------------------------ pruebas

static void prueba_basura(void) {
    uint8_t basura[] = {0xFF, 0xD8, 0x12, 0x34};
    uint8_t vacio[] = {0};
    COMPRUEBA(jpeg_abrir(basura, sizeof basura) == NULL, "cabecera basura aceptada");
    COMPRUEBA(jpeg_abrir(vacio, sizeof vacio) == NULL, "datos vacíos aceptados");
    COMPRUEBA(jpeg_abrir(NULL, 100) == NULL, "NULL aceptado");
}

static void prueba_gris(void) {
    uint8_t datos[CAP_MAX];
    Caso c = caso_nuevo(8, 8, 1);
    Salida s;
    size_t n;
    c.valor[0] = 90;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(n < CAP_MAX, "no cabe");
    COMPRUEBA(decodifica(datos, n, &s) == 0, "gris no decodifica");
    if (s.rgb) {
        COMPRUEBA(s.ancho == 8 && s.alto == 8, "tamaño gris %dx%d", s.ancho, s.alto);
        comprueba_color_uniforme(&s, 90, 90, 90, 0);
        free(s.rgb);
    }
}

static void prueba_ycbcr444(void) {
    uint8_t datos[CAP_MAX];
    Caso c = caso_nuevo(16, 16, 3);
    Salida s;
    int r, g, b;
    size_t n;
    c.valor[0] = 100;
    c.valor[1] = 150;
    c.valor[2] = 60;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(n < CAP_MAX, "no cabe");
    COMPRUEBA(decodifica(datos, n, &s) == 0, "4:4:4 no decodifica");
    if (s.rgb) {
        COMPRUEBA(s.ancho == 16 && s.alto == 16, "tamaño 4:4:4");
        ycbcr_a_rgb(100, 150, 60, &r, &g, &b);
        comprueba_color_uniforme(&s, r, g, b, 2);
        free(s.rgb);
    }
}

static void prueba_submuestreo(void) {
    uint8_t datos[CAP_MAX];
    Caso c;
    Salida s;
    int r, g, b;
    size_t n;

    // 4:2:0
    c = caso_nuevo(16, 16, 3);
    c.h[0] = 2;
    c.v[0] = 2;
    c.valor[0] = 120;
    c.valor[1] = 90;
    c.valor[2] = 170;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(decodifica(datos, n, &s) == 0, "4:2:0 no decodifica");
    if (s.rgb) {
        ycbcr_a_rgb(120, 90, 170, &r, &g, &b);
        comprueba_color_uniforme(&s, r, g, b, 2);
        free(s.rgb);
    }

    // 4:2:2
    c = caso_nuevo(16, 8, 3);
    c.h[0] = 2;
    c.valor[0] = 80;
    c.valor[1] = 140;
    c.valor[2] = 100;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(decodifica(datos, n, &s) == 0, "4:2:2 no decodifica");
    if (s.rgb) {
        ycbcr_a_rgb(80, 140, 100, &r, &g, &b);
        comprueba_color_uniforme(&s, r, g, b, 2);
        free(s.rgb);
    }
}

static void prueba_submuestreo_impar(void) {
    uint8_t datos[CAP_MAX];
    Caso c = caso_nuevo(21, 13, 3);
    Salida s;
    int r, g, b;
    size_t n;

    // 4:2:0 con dimensiones impares: los MCU del borde se acolchan y el
    // submuestreo de croma tiene que sujetarse a la fila y columna límite.
    c.h[0] = 2;
    c.v[0] = 2;
    c.valor[0] = 130;
    c.valor[1] = 80;
    c.valor[2] = 180;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(n < CAP_MAX, "no cabe");
    COMPRUEBA(decodifica(datos, n, &s) == 0, "4:2:0 impar no decodifica");
    if (s.rgb) {
        COMPRUEBA(s.ancho == 21 && s.alto == 13, "tamaño 4:2:0 impar %dx%d", s.ancho,
                  s.alto);
        ycbcr_a_rgb(130, 80, 180, &r, &g, &b);
        comprueba_color_uniforme(&s, r, g, b, 2);
        free(s.rgb);
    }
}

static void prueba_reinicios(void) {
    uint8_t datos[CAP_MAX];
    Caso c = caso_nuevo(32, 16, 3);
    Salida s;
    int r, g, b;
    size_t n;
    c.h[0] = 2;
    c.v[0] = 2;
    c.valor[0] = 70;
    c.valor[1] = 180;
    c.valor[2] = 40;
    c.dri = 1;  // un RST por MCU
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(n < CAP_MAX, "no cabe");
    COMPRUEBA(decodifica(datos, n, &s) == 0, "reinicios no decodifica");
    if (s.rgb) {
        COMPRUEBA(s.ancho == 32 && s.alto == 16, "tamaño reinicios");
        ycbcr_a_rgb(70, 180, 40, &r, &g, &b);
        comprueba_color_uniforme(&s, r, g, b, 2);
        free(s.rgb);
    }
}

static void prueba_progresivo(void) {
    uint8_t datos[CAP_MAX];
    uint8_t datos_base[CAP_MAX];
    Caso c = caso_nuevo(16, 16, 3);
    Caso cb = caso_nuevo(16, 16, 3);
    Salida sp, sb;
    size_t n, nb;
    c.valor[0] = 100;
    c.valor[1] = 150;
    c.valor[2] = 60;
    cb.valor[0] = 100;
    cb.valor[1] = 150;
    cb.valor[2] = 60;
    c.progresivo = 1;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(n < CAP_MAX, "no cabe");
    nb = construye_jpeg(datos_base, CAP_MAX, &cb);
    COMPRUEBA(decodifica(datos, n, &sp) == 0, "progresivo no decodifica");
    COMPRUEBA(decodifica(datos_base, nb, &sb) == 0, "base de comparación");
    if (sp.rgb && sb.rgb) {
        COMPRUEBA(sp.ancho == sb.ancho && sp.alto == sb.alto, "tamaño progresivo");
        COMPRUEBA(memcmp(sp.rgb, sb.rgb, (size_t)sp.ancho * (size_t)sp.alto * 3) == 0,
                  "progresivo distinto del secuencial");
    }
    free(sp.rgb);
    free(sb.rgb);
}

static void prueba_rgb_directo(void) {
    uint8_t datos[CAP_MAX];
    Caso c = caso_nuevo(8, 8, 3);
    Salida s;
    size_t n;
    c.adobe = 0;  // APP14 con transformación 0: componentes RGB directos
    c.valor[0] = 10;
    c.valor[1] = 200;
    c.valor[2] = 30;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(decodifica(datos, n, &s) == 0, "RGB directo no decodifica");
    if (s.rgb) {
        comprueba_color_uniforme(&s, 10, 200, 30, 0);
        free(s.rgb);
    }
}

static void prueba_cmyk(void) {
    uint8_t datos[CAP_MAX];
    Caso c;
    Salida s;
    size_t n;

    // Blanco: sin tinta (255 en los cuatro).
    c = caso_nuevo(8, 8, 4);
    c.adobe = 0;
    c.valor[0] = c.valor[1] = c.valor[2] = c.valor[3] = 255;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(decodifica(datos, n, &s) == 0, "CMYK blanco no decodifica");
    if (s.rgb) {
        Jpeg *j = jpeg_abrir(datos, n);
        COMPRUEBA(j && jpeg_componentes(j) == 4, "componentes CMYK");
        jpeg_libre(j);
        comprueba_color_uniforme(&s, 255, 255, 255, 0);
        free(s.rgb);
    }

    // Negro: tinta plena.
    c = caso_nuevo(8, 8, 4);
    c.adobe = 0;
    c.valor[0] = c.valor[1] = c.valor[2] = c.valor[3] = 0;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(decodifica(datos, n, &s) == 0, "CMYK negro no decodifica");
    if (s.rgb) {
        comprueba_color_uniforme(&s, 0, 0, 0, 0);
        free(s.rgb);
    }

    // Tono intermedio: la mezcla documentada es el producto con la K.
    c = caso_nuevo(8, 8, 4);
    c.adobe = 0;
    c.valor[0] = 200;
    c.valor[1] = 100;
    c.valor[2] = 50;
    c.valor[3] = 128;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(decodifica(datos, n, &s) == 0, "CMYK medio no decodifica");
    if (s.rgb) {
        comprueba_color_uniforme(&s, mul255(200, 128), mul255(100, 128), mul255(50, 128), 0);
        free(s.rgb);
    }
}

static void prueba_ycck(void) {
    uint8_t datos[CAP_MAX];
    Caso c;
    Salida s;
    size_t n;

    // Blanco: Y=255, Cb=Cr=128, K=255.
    c = caso_nuevo(8, 8, 4);
    c.adobe = 2;
    c.valor[0] = 255;
    c.valor[1] = 128;
    c.valor[2] = 128;
    c.valor[3] = 255;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(decodifica(datos, n, &s) == 0, "YCCK blanco no decodifica");
    if (s.rgb) {
        comprueba_color_uniforme(&s, 255, 255, 255, 0);
        free(s.rgb);
    }

    // Negro: Y=0, Cb=Cr=128, K=0.
    c = caso_nuevo(8, 8, 4);
    c.adobe = 2;
    c.valor[0] = 0;
    c.valor[1] = 128;
    c.valor[2] = 128;
    c.valor[3] = 0;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(decodifica(datos, n, &s) == 0, "YCCK negro no decodifica");
    if (s.rgb) {
        comprueba_color_uniforme(&s, 0, 0, 0, 0);
        free(s.rgb);
    }
}

static void prueba_ac(void) {
    uint8_t datos[CAP_MAX];
    Caso c = caso_nuevo(16, 16, 1);
    Salida s;
    size_t n;
    int x, y, suma = 0, total = 0, minimo = 255, maximo = 0;
    c.valor[0] = 90;
    c.ac_comp = 0;
    c.ac_bloque = 1;
    c.ac_n = 1;
    c.ac_val[0] = 40;
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(decodifica(datos, n, &s) == 0, "AC no decodifica");
    if (s.rgb) {
        for (y = 0; y < s.alto; y++) {
            for (x = 0; x < s.ancho; x++) {
                int v = pixel(&s, x, y, 0);
                suma += v;
                total++;
                if (v < minimo) minimo = v;
                if (v > maximo) maximo = v;
            }
        }
        COMPRUEBA(maximo > minimo, "el AC no se nota (%d..%d)", minimo, maximo);
        COMPRUEBA(suma / total >= 87 && suma / total <= 93, "media con AC %d", suma / total);
        free(s.rgb);
    }
}

static void prueba_filas(void) {
    uint8_t datos[CAP_MAX];
    Caso c = caso_nuevo(24, 17, 3);
    Jpeg *j;
    Salida completa;
    uint8_t por_trozos[24 * 17 * 3];
    size_t n;
    int r;

    c.h[0] = 2;
    c.v[0] = 2;
    c.valor[0] = 200;
    c.valor[1] = 30;
    c.valor[2] = 120;
    n = construye_jpeg(datos, CAP_MAX, &c);

    COMPRUEBA(decodifica(datos, n, &completa) == 0, "filas: completa");
    j = jpeg_abrir(datos, n);
    COMPRUEBA(j != NULL, "filas: abrir");
    if (!j || !completa.rgb) {
        free(completa.rgb);
        jpeg_libre(j);
        return;
    }
    COMPRUEBA(jpeg_ancho(j) == 24 && jpeg_alto(j) == 17, "filas: dimensiones");
    COMPRUEBA(jpeg_componentes(j) == 3, "filas: componentes");

    r = jpeg_filas(j, 0, 5, por_trozos);
    COMPRUEBA(r == 5, "filas: primer trozo %d", r);
    r = jpeg_filas(j, 5, 17, por_trozos + 5 * 24 * 3);
    COMPRUEBA(r == 12, "filas: segundo trozo %d", r);
    COMPRUEBA(memcmp(por_trozos, completa.rgb, sizeof por_trozos) == 0, "filas: trozos distintos");

    // No se puede retroceder.
    COMPRUEBA(jpeg_filas(j, 2, 3, por_trozos) == -1, "filas: retroceso aceptado");
    // Ni pedir más de lo que hay.
    COMPRUEBA(jpeg_filas(j, 17, 18, por_trozos) == -1, "filas: fuera de rango");

    jpeg_libre(j);
    free(completa.rgb);
}

typedef struct {
    int filas;
    uint32_t suma;
} Cuenta;

static int consumo(void *contexto, int fila, const uint8_t *rgb) {
    Cuenta *c = contexto;
    (void)fila;
    c->filas++;
    for (int i = 0; i < 24 * 3; i++) c->suma += rgb[i];
    return 0;
}

static void prueba_cmyk_crudo(void) {
    uint8_t datos[CAP_MAX];
    uint8_t cmyk[8 * 8 * 4];
    uint8_t rgb[8 * 8 * 3];
    Caso c;
    Jpeg *j;
    size_t n;

    // CMYK APP14 transformación 0: entrega bytes crudos sin invertir.
    c = caso_nuevo(8, 8, 4);
    c.adobe = 0;
    c.valor[0] = 200;
    c.valor[1] = 100;
    c.valor[2] = 50;
    c.valor[3] = 128;
    n = construye_jpeg(datos, CAP_MAX, &c);
    j = jpeg_abrir(datos, n);
    COMPRUEBA(j != NULL && jpeg_filas_cmyk(j, 0, 8, cmyk) == 8, "CMYK crudo no decodifica");
    if (j) {
        for (int i = 0; i < 64; i++) {
            COMPRUEBA(cmyk[4 * i] == 200 && cmyk[4 * i + 1] == 100 &&
                          cmyk[4 * i + 2] == 50 && cmyk[4 * i + 3] == 128,
                      "CMYK crudo pixel %d", i);
        }
        jpeg_libre(j);
    }

    // YCCK APP14 transformación 2: (Y=255,Cb=128,Cr=128,K=0) -> R=G=B=255 -> CMYK (0,0,0,0).
    c = caso_nuevo(8, 8, 4);
    c.adobe = 2;
    c.valor[0] = 255;
    c.valor[1] = 128;
    c.valor[2] = 128;
    c.valor[3] = 0;
    n = construye_jpeg(datos, CAP_MAX, &c);
    j = jpeg_abrir(datos, n);
    COMPRUEBA(j != NULL && jpeg_filas_cmyk(j, 0, 8, cmyk) == 8, "YCCK crudo no decodifica");
    if (j) {
        COMPRUEBA(cmyk[0] == 0 && cmyk[1] == 0 && cmyk[2] == 0 && cmyk[3] == 0,
                  "YCCK crudo negro invertido (%u,%u,%u,%u)", cmyk[0], cmyk[1], cmyk[2], cmyk[3]);
        jpeg_libre(j);
    }

    // JPEG de 3 componentes debe rechazar jpeg_filas_cmyk.
    c = caso_nuevo(8, 8, 3);
    c.valor[0] = 100;
    c.valor[1] = 128;
    c.valor[2] = 128;
    n = construye_jpeg(datos, CAP_MAX, &c);
    j = jpeg_abrir(datos, n);
    COMPRUEBA(j != NULL && jpeg_filas_cmyk(j, 0, 8, cmyk) == -1,
              "jpeg_filas_cmyk aceptó 3 componentes");
    if (j) {
        COMPRUEBA(jpeg_filas(j, 0, 8, rgb) == 8, "jpeg_filas tras rechazo");
        jpeg_libre(j);
    }
}

static void prueba_progresivo_enorme(void) {
    // Igual que hostil.py jpeg_progresivo_enorme(32767): 4 componentes CMYK, casi sin datos.
    uint8_t jpg[256];
    size_t p = 0;
    jpg[p++] = 0xFF; jpg[p++] = 0xD8;
    // DQT
    jpg[p++] = 0xFF; jpg[p++] = 0xDB; jpg[p++] = 0x00; jpg[p++] = 67; jpg[p++] = 0;
    memset(jpg + p, 16, 64); p += 64;
    // SOF2 32767x32767, 4 componentes
    jpg[p++] = 0xFF; jpg[p++] = 0xC2; jpg[p++] = 0x00; jpg[p++] = 20;
    jpg[p++] = 8; jpg[p++] = 0x7F; jpg[p++] = 0xFF; jpg[p++] = 0x7F; jpg[p++] = 0xFF; jpg[p++] = 4;
    for (int k = 1; k <= 4; k++) { jpg[p++] = (uint8_t)k; jpg[p++] = 0x11; jpg[p++] = 0; }
    // DHT mínima DC 0
    jpg[p++] = 0xFF; jpg[p++] = 0xC4; jpg[p++] = 0x00; jpg[p++] = 20; jpg[p++] = 0;
    jpg[p++] = 1; memset(jpg + p, 0, 15); p += 15; jpg[p++] = 0;
    // SOS
    jpg[p++] = 0xFF; jpg[p++] = 0xDA; jpg[p++] = 0x00; jpg[p++] = 14; jpg[p++] = 4;
    for (int k = 1; k <= 4; k++) { jpg[p++] = (uint8_t)k; jpg[p++] = 0; }
    jpg[p++] = 0; jpg[p++] = 0; jpg[p++] = 0;
    memset(jpg + p, 0, 64); p += 64;
    jpg[p++] = 0xFF; jpg[p++] = 0xD9;

    Jpeg *j = jpeg_abrir(jpg, p);
    if (j) {
        uint8_t cmyk[32767 * 4];
        COMPRUEBA(jpeg_filas_cmyk(j, 0, 1, cmyk) == -1,
                  "progresivo enorme debe fallar limpiamente");
        jpeg_libre(j);
    }
}

static void prueba_consumir(void) {
    uint8_t datos[CAP_MAX];
    Caso c = caso_nuevo(24, 9, 3);
    Jpeg *j;
    Cuenta cuenta;
    size_t n;
    c.valor[0] = 60;
    c.valor[1] = 160;
    c.valor[2] = 90;
    n = construye_jpeg(datos, CAP_MAX, &c);
    j = jpeg_abrir(datos, n);
    COMPRUEBA(j != NULL, "consumir: abrir");
    if (!j) return;
    cuenta.filas = 0;
    cuenta.suma = 0;
    COMPRUEBA(jpeg_consumir(j, consumo, &cuenta) == 9, "consumir: filas");
    COMPRUEBA(cuenta.filas == 9, "consumir: callback");
    COMPRUEBA(cuenta.suma > 0, "consumir: suma");
    jpeg_libre(j);
}

static void prueba_truncado(void) {
    uint8_t datos[CAP_MAX];
    Caso c = caso_nuevo(16, 16, 3);
    size_t n, corte;
    c.valor[0] = 100;
    c.valor[1] = 150;
    c.valor[2] = 60;
    n = construye_jpeg(datos, CAP_MAX, &c);
    for (corte = 2; corte < n; corte += 5) {
        Jpeg *j = jpeg_abrir(datos, corte);
        if (j) {
            uint8_t *rgb = NULL;
            int aw = 0, ah = 0;
            int r = jpeg_decodificar(j, &rgb, &aw, &ah);
            if (r == 0) {
                COMPRUEBA(aw == 16 && ah == 16, "truncado con tamaño raro");
                free(rgb);
            }
            jpeg_libre(j);
        }
    }
}

// ------------------------------------------------------------------ NEON

#ifdef ANACLETO_PRUEBAS

// Decodifica la misma imagen por la ruta escalar y por la NEON y exige el
// mismo resultado byte a byte.
static void compara_neon(int ancho, int alto, int comps, int h0, int v0,
                         int progresivo, int ac_comp) {
    uint8_t datos[CAP_MAX];
    Caso c = caso_nuevo(ancho, alto, comps);
    Salida se, sn;
    size_t n;

    c.h[0] = h0;
    c.v[0] = v0;
    c.valor[0] = 120;
    c.valor[1] = 90;
    c.valor[2] = 170;
    c.valor[3] = 210;
    c.progresivo = progresivo;
    if (ac_comp >= 0) {
        c.ac_comp = ac_comp;
        // El bloque 1 solo existe si la componente tiene más de uno.
        c.ac_bloque = bloques_x_de(&c, ac_comp) * bloques_y_de(&c, ac_comp) > 1 ? 1 : 0;
        c.ac_n = 3;
        c.ac_val[0] = 40;
        c.ac_val[1] = -3;
        c.ac_val[2] = 1;
    }
    n = construye_jpeg(datos, CAP_MAX, &c);
    COMPRUEBA(n < CAP_MAX, "%dx%d: no cabe", ancho, alto);

    jpeg_ruta_neon(0);
    COMPRUEBA(decodifica(datos, n, &se) == 0, "%dx%d: ruta escalar", ancho, alto);
    jpeg_ruta_neon(1);
    COMPRUEBA(decodifica(datos, n, &sn) == 0, "%dx%d: ruta NEON", ancho, alto);

    if (se.rgb && sn.rgb) {
        COMPRUEBA(se.ancho == sn.ancho && se.alto == sn.alto, "%dx%d: tamaño", ancho,
                  alto);
        COMPRUEBA(memcmp(se.rgb, sn.rgb, (size_t)se.ancho * (size_t)se.alto * 3) == 0,
                  "%dx%d: NEON distinto de escalar", ancho, alto);
    }
    free(se.rgb);
    free(sn.rgb);
}

static void prueba_neon_escalar(void) {
    compara_neon(16, 16, 3, 1, 1, 0, 0);  // 4:4:4
    compara_neon(16, 16, 3, 2, 2, 0, 0);  // 4:2:0
    compara_neon(21, 13, 3, 2, 2, 0, 1);  // 4:2:0 impar, AC en el croma
    compara_neon(23, 17, 3, 2, 2, 0, 0);  // 4:2:0 impar, AC en la luminancia
    compara_neon(16, 8, 3, 2, 1, 0, 1);   // 4:2:2
    compara_neon(16, 16, 3, 1, 2, 0, 1);  // 4:4:0: mezcla solo vertical
    compara_neon(15, 9, 1, 1, 1, 0, 0);   // gris
    compara_neon(16, 16, 3, 1, 1, 1, 0);  // progresivo
    compara_neon(8, 8, 4, 1, 1, 0, 0);    // CMYK
}

// Bloques aleatorios con cuantización aleatoria: la IDCT NEON tiene que dar
// exactamente lo mismo que la escalar, atajo de solo DC incluido.
static void prueba_idct_neon(void) {
    int16_t coef[64];
    uint16_t cuant[64];
    uint8_t escalar[64], neon[64];
    uint32_t azar = 12345;
    int caso, i;

    for (caso = 0; caso < 200; caso++) {
        for (i = 0; i < 64; i++) {
            azar = azar * 1664525u + 1013904223u;
            coef[i] = (int16_t)((int)(azar >> 16) - 32768);
            azar = azar * 1664525u + 1013904223u;
            cuant[i] = (uint16_t)(1u + ((azar >> 16) % 255u));
        }
        // De vez en cuando, solo DC: así se cubre también el atajo.
        if (caso % 10 == 0)
            for (i = 1; i < 64; i++) coef[i] = 0;

        jpeg_ruta_neon(0);
        jpeg_prueba_idct(coef, cuant, escalar, 8);
        jpeg_ruta_neon(1);
        jpeg_prueba_idct(coef, cuant, neon, 8);
        if (memcmp(escalar, neon, sizeof escalar) != 0) {
            COMPRUEBA(0, "IDCT NEON distinta de escalar (caso %d)", caso);
            break;
        }
    }
    COMPRUEBA(caso == 200, "IDCT: solo %d casos comparados", caso);
    jpeg_ruta_neon(1);
}

#endif  // ANACLETO_PRUEBAS

static void prueba_color_transform(void) {
    uint8_t datos[CAP_MAX];
    Caso c = caso_nuevo(8, 8, 3);
    c.valor[0] = 10;
    c.valor[1] = 200;
    c.valor[2] = 30;
    size_t n = construye_jpeg(datos, CAP_MAX, &c);
    // Sin marcador APP14: /ColorTransform 0 fuerza RGB directo.
    Jpeg *j = jpeg_abrir(datos, n);
    COMPRUEBA(j != NULL, "color_transform: jpeg_abrir falló");
    if (j) {
        jpeg_color_transform(j, 0);
        Salida s = {0};
        COMPRUEBA(jpeg_decodificar(j, &s.rgb, &s.ancho, &s.alto) == 0,
                  "color_transform: jpeg_decodificar falló");
        if (s.rgb) {
            comprueba_color_uniforme(&s, 10, 200, 30, 0);
            free(s.rgb);
        }
        jpeg_libre(j);
    }
    // Con marcador APP14 transform=1 (YCbCr), APP14 prevalece sobre /ColorTransform 0.
    c.adobe = 1;
    n = construye_jpeg(datos, CAP_MAX, &c);
    j = jpeg_abrir(datos, n);
    if (j) {
        jpeg_color_transform(j, 0);
        Salida s = {0};
        COMPRUEBA(jpeg_decodificar(j, &s.rgb, &s.ancho, &s.alto) == 0,
                  "color_transform app14: jpeg_decodificar falló");
        if (s.rgb) {
            int er, eg, eb;
            ycbcr_a_rgb(10, 200, 30, &er, &eg, &eb);
            comprueba_color_uniforme(&s, er, eg, eb, 1);
            free(s.rgb);
        }
        jpeg_libre(j);
    }
}

#ifdef ANACLETO_PRUEBAS
static void prueba_idct_dc_solo(void) {
    static const int16_t casos[] = {0, 1, -1, 16, -16, 100, -100, 1024, -1024};
    uint16_t q[64];
    int16_t coef[64];
    uint8_t dst[64];
    memset(coef, 0, sizeof coef);
    for (int i = 0; i < 64; i++) q[i] = 1;
    q[0] = 8;
    for (size_t c = 0; c < sizeof casos / sizeof casos[0]; c++) {
        coef[0] = casos[c];
        int32_t in0 = (int32_t)coef[0] * (int32_t)q[0];
        if (in0 < -16384) in0 = -16384;
        if (in0 > 16383) in0 = 16383;
        int32_t dc_col = (in0 * 5793 + 1024) >> 11;
        int32_t dc = (dc_col * 5793 + 65536) >> 17;
        int exp = (int)dc + 128;
        if (exp < 0) exp = 0;
        if (exp > 255) exp = 255;
        jpeg_prueba_idct(coef, q, dst, 8);
        for (int k = 0; k < 64; k++)
            COMPRUEBA(dst[k] == (uint8_t)exp, "idct dc-solo distinto del esperado");
    }
}
#endif

int main(void) {
    prueba_basura();
    prueba_gris();
    prueba_ycbcr444();
    prueba_submuestreo();
    prueba_submuestreo_impar();
    prueba_reinicios();
    prueba_progresivo();
    prueba_rgb_directo();
    prueba_color_transform();
    prueba_cmyk();
    prueba_ycck();
    prueba_cmyk_crudo();
    prueba_progresivo_enorme();
    prueba_ac();
    prueba_filas();
    prueba_consumir();
    prueba_truncado();
#ifdef ANACLETO_PRUEBAS
    prueba_neon_escalar();
    prueba_idct_neon();
    prueba_idct_dc_solo();
#endif

    // TODO(CI): cuando jpeg_real esté relleno, abrirlo aquí y comparar contra
    // una referencia conocida.
    if (sizeof jpeg_real > 1) {
        Jpeg *j = jpeg_abrir(jpeg_real, sizeof jpeg_real);
        COMPRUEBA(j != NULL, "jpeg_real no abre");
        jpeg_libre(j);
    }

    if (fallos) {
        printf("%d fallos\n", fallos);
        return 1;
    }
    printf("todo bien\n");
    return 0;
}
