// jpeg.c - decodificador JPEG (DCTDecode) de Anacleto.
//
// Ataca a los monstruos de imagen enorme: el gigapixel es una imagen de
// 46.341 x 46.341 píxeles y cualquier PDF puede traer un DCTDecode igual de
// desmedido. El modo secuencial de un solo escaneo decodifica por bandas de
// una fila de MCUs y entrega RGB fila a fila: nunca se guarda la imagen
// entera. El modo progresivo (y el secuencial de varios escaneos) necesita los
// coeficientes completos por definición del formato: ahí sí se reservan todos,
// y ese coste queda documentado.
//
// Soporta línea base y progresivo, Huffman, de 1 a 4 componentes, YCbCr con
// submuestreo (4:4:4, 4:2:2, 4:2:0 y factores generales), APP14 de Adobe con
// CMYK/YCCK, intervalos de reinicio (DRI/RST) y EOF tolerante.

#include "jpeg.h"

#include "anacleto.h"

// NEON en AArch64; en el resto se usa el camino escalar. JPEG_SIN_NEON lo
// desactiva para comparar las dos rutas.
#if defined(__ARM_NEON) && defined(__aarch64__) && !defined(JPEG_SIN_NEON)
#include <arm_neon.h>
#define JPEG_NEON 1
#else
#define JPEG_NEON 0
#endif

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__)) && !defined(JPEG_SIN_SSE2)
#include <emmintrin.h>
#define JPEG_SSE2 1
#else
#define JPEG_SSE2 0
#endif

// Interruptor de la ruta NEON, solo para las pruebas.
#if JPEG_NEON
static int neon_activo = 1;
#define NEON_ACTIVO() (neon_activo != 0)
#else
#define NEON_ACTIVO() 0
#endif

#ifdef ANACLETO_PRUEBAS
void jpeg_ruta_neon(int activo) {
#if JPEG_NEON
    neon_activo = activo ? 1 : 0;
#else
    (void)activo;
#endif
}
#endif

#define MAXC 4     // componentes como mucho
#define MAXQT 4    // tablas de cuantización
#define MAXHT 4    // tablas Huffman de cada clase (DC o AC)
#define MAXESCANEOS 512
#define MAXTABLAS_HUFF 1024
// Tope de memoria para el búfer de coeficientes en JPEG progresivo/multiescaneo.
#define JPEG_MAX_COEF_BYTES ((size_t)256 << 20)

// ------------------------------------------------------------------ tablas fijas

// Orden de zigzag: índice espectral -> índice natural (fila*8 + columna).
static const uint8_t zigzag[64] = {
     0,  1,  8, 16,  9,  2,  3, 10,
    17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34,
    27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36,
    29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46,
    53, 60, 61, 54, 47, 55, 62, 63,
};

// ------------------------------------------------------------------ tipos

// Tabla Huffman de dos niveles: la tabla rápida de 10 bits resuelve los
// códigos cortos de una vez y, para los largos, cada prefijo tiene su
// subtabla con los bits restantes.
#define HUFF_RAPIDA 10
#define HUFF_EXTRA (16 - HUFF_RAPIDA)
#define HUFF_SUBTABLA (256 << HUFF_EXTRA)

typedef struct {
    int valida;
    uint16_t lut[1 << HUFF_RAPIDA];       // (longitud << 8) | valor; 0 = largo
    uint16_t sub_base[1 << HUFF_RAPIDA];  // inicio de la subtabla del prefijo
    uint8_t sub_extra[1 << HUFF_RAPIDA];  // bits de subtabla (0 = no hay)
    uint16_t sublut[HUFF_SUBTABLA];
    uint8_t valores[256];
} TablaHuff;

typedef struct {
    int valida;
    uint16_t v[64];         // en orden natural
} TablaCuant;

typedef struct {
    int id;
    int h, v;               // factores de muestreo
    int tq, td, ta;
    int ancho_muestras;     // ancho visible en muestras
    int alto_muestras;
    int bloques_x, bloques_y;
    int ancho_banda;        // ancho de la banda en muestras (múltiplo de 8)
    int banda_filas;        // filas de la banda (v*8)
    uint8_t *banda;         // muestras decodificadas de la banda actual
    int16_t *coef;          // coeficientes (solo en modo coeficientes)
} Componente;

typedef struct {
    size_t inicio, fin;     // datos entrópicos
    int ncomp;
    int comps[MAXC];        // índice de componente en el SOF
    int td[MAXC], ta[MAXC];  // tablas de esta pasada
    int dc_idx[MAXC], ac_idx[MAXC];  // índices en Jpeg.tablas (-1 = ausente)
    int ss, se, ah, al;
} Escaneo;

// Lector de bits sobre los datos entrópicos, con desescape de 0xFF 0x00 y un
// acumulador de 64 bits que se rellena byte a byte. Al toparse con un marcador
// (o el final) deja de consumir y completa con ceros: así un JPEG truncado
// termina de decodificarse sin desbordar.
typedef struct {
    const uint8_t *datos;
    size_t pos, fin;
    uint64_t acc;   // bits pendientes en los bits altos
    int nbits;
    int marcador;
} BitLector;

struct Jpeg {
    const uint8_t *datos;
    size_t n;
    int ancho, alto;
    int ncomp;
    Componente comp[MAXC];
    int hmax, vmax;
    int mcu_x, mcu_y;
    TablaCuant cuant[MAXQT];
    TablaHuff huff_dc[MAXHT], huff_ac[MAXHT];
    TablaHuff *tablas;
    int ntablas, captablas;
    int dc_idx[MAXHT], ac_idx[MAXHT];
    int dri;
    int progresivo;
    int precision;
    int adobe, transformacion, jfif, ct_override;
    int directo_rgb, ycck;
    Escaneo *escaneos;
    int nescaneos, capescaneos;

    int modo_flujo;         // 1: secuencial de un escaneo, por bandas
    int iniciado, fallo;
    int fila_actual;        // siguiente fila RGB a entregar
    int banda_actual, banda_y, filas_banda;
    int siguiente_banda;    // en modo flujo
    BitLector bits;
    int dc_pred[MAXC];
    int reinicios;

    // Muestreo horizontal precalculado por componente y columna.
    int *mx_e, *mx_e2;
    uint8_t *mx_f;
    uint8_t *fila_up[MAXC]; // filas de componente ya submuestreadas
    uint8_t *fila_rgb;      // fila temporal para el callback
};

// ------------------------------------------------------------------ utilidades

static inline int imin(int a, int b) {
    return a < b ? a : b;
}

static inline uint8_t limita8(int v) {
    return (uint8_t)(v < 0 ? 0 : (v > 255 ? 255 : v));
}

// a*b/255 redondeado, para las mezclas de CMYK.
static inline int multiplica255(int a, int b) {
    int t = a * b + 128;
    return (t + (t >> 8)) >> 8;
}

static int extiende(int v, int s) {
    if (s <= 0) return 0;
    return v < (1 << (s - 1)) ? v - (1 << s) + 1 : v;
}

// ------------------------------------------------------------------ lector de bits

static void bit_rellena(BitLector *b) {
    while (b->nbits <= 56 && !b->marcador) {
        uint8_t c;
        if (b->pos >= b->fin) {
            b->marcador = 1;
            break;
        }
        c = b->datos[b->pos];
        if (c == 0xFF) {
            if (b->pos + 1 >= b->fin) {
                b->marcador = 1;
                break;
            }
            if (b->datos[b->pos + 1] != 0x00) {
                b->marcador = 1;  // RST u otro marcador: no se consume
                break;
            }
            b->pos += 2;  // 0xFF 0x00 es un 0xFF de datos
        } else {
            b->pos++;
        }
        b->acc |= (uint64_t)c << (56 - b->nbits);
        b->nbits += 8;
    }
}

static uint32_t bit_mira(BitLector *b, int n) {
    if (n <= 0) return 0;
    if (b->nbits < n) bit_rellena(b);
    if (b->nbits < n)
        return b->nbits > 0
                   ? (uint32_t)((b->acc >> (64 - b->nbits)) << (n - b->nbits))
                   : 0;
    return (uint32_t)(b->acc >> (64 - n));
}

static void bit_consume(BitLector *b, int n) {
    if (n <= 0) return;
    if (n > b->nbits) {
        b->acc = 0;
        b->nbits = 0;
        return;
    }
    b->acc <<= n;
    b->nbits -= n;
}

static uint32_t bit_lee(BitLector *b, int n) {
    uint32_t r;
    if (n <= 0) return 0;
    if (b->nbits < n) bit_rellena(b);
    if (b->nbits < n) {
        // Marcador o final: se completa con ceros y se consume lo que haya.
        r = b->nbits > 0
                ? (uint32_t)((b->acc >> (64 - b->nbits)) << (n - b->nbits))
                : 0;
        b->acc = 0;
        b->nbits = 0;
        return r;
    }
    r = (uint32_t)(b->acc >> (64 - n));
    b->acc <<= n;
    b->nbits -= n;
    return r;
}

// Alinea al byte y consume el RSTn del intervalo, si está.
static void bit_sincroniza(BitLector *b) {
    size_t p = b->pos;
    b->acc = 0;
    b->nbits = 0;
    b->marcador = 0;
    while (p + 1 < b->fin && b->datos[p] == 0xFF && b->datos[p + 1] == 0xFF) p++;
    if (p + 1 < b->fin && b->datos[p] == 0xFF &&
        b->datos[p + 1] >= 0xD0 && b->datos[p + 1] <= 0xD7)
        b->pos = p + 2;
}

// ------------------------------------------------------------------ Huffman

static void construye_huff(TablaHuff *t, const uint8_t *cuentas, const uint8_t *valores) {
    int l, i, k = 0, total = 0;
    uint32_t codigo = 0;
    int pre, offset;

    memset(t, 0, sizeof *t);
    for (l = 0; l < 16; l++) total += cuentas[l];
    for (i = 0; i < total; i++) t->valores[i] = valores[i];
    t->valida = total > 0;

    // Una tabla sobrecargada (más códigos que espacio) desbordaría las
    // tablas rápidas: se rechaza.
    {
        uint64_t suma = 0;
        for (l = 0; l < 16; l++) suma += (uint64_t)cuentas[l] << (15 - l);
        if (suma > ((uint64_t)1 << 16)) {
            t->valida = 0;
            return;
        }
    }

    // Primera pasada: códigos cortos en la tabla rápida y tamaño de la
    // subtabla de cada prefijo largo.
    for (l = 1; l <= 16; l++) {
        for (i = 0; i < cuentas[l - 1]; i++, k++, codigo++) {
            if (l <= HUFF_RAPIDA) {
                int relleno = 1 << (HUFF_RAPIDA - l);
                int base = (int)(codigo << (HUFF_RAPIDA - l));
                uint16_t entrada = (uint16_t)((l << 8) | t->valores[k]);
                int r;
                for (r = 0; r < relleno; r++) t->lut[base + r] = entrada;
            } else {
                pre = (int)(codigo >> (l - HUFF_RAPIDA));
                if (l - HUFF_RAPIDA > t->sub_extra[pre])
                    t->sub_extra[pre] = (uint8_t)(l - HUFF_RAPIDA);
            }
        }
        codigo <<= 1;
    }

    // Las subtablas se reparten seguidas, en orden de prefijo.
    offset = 0;
    for (pre = 0; pre < (1 << HUFF_RAPIDA); pre++) {
        if (t->sub_extra[pre]) {
            t->sub_base[pre] = (uint16_t)offset;
            offset += 1 << t->sub_extra[pre];
        }
    }

    // Segunda pasada: relleno de las subtablas con el resto de bits.
    k = 0;
    codigo = 0;
    for (l = 1; l <= 16; l++) {
        for (i = 0; i < cuentas[l - 1]; i++, k++, codigo++) {
            if (l > HUFF_RAPIDA) {
                int largo = l - HUFF_RAPIDA;
                int extra;
                int sufijo;
                int relleno, base, r;
                uint16_t entrada;
                pre = (int)(codigo >> largo);
                extra = t->sub_extra[pre];
                sufijo = (int)(codigo & ((1u << largo) - 1));
                relleno = 1 << (extra - largo);
                base = t->sub_base[pre] + (sufijo << (extra - largo));
                entrada = (uint16_t)((l << 8) | t->valores[k]);
                for (r = 0; r < relleno; r++) t->sublut[base + r] = entrada;
            }
        }
        codigo <<= 1;
    }
}

static int huff_decodifica(BitLector *b, const TablaHuff *t) {
    uint32_t mira;
    uint16_t e;
    int extra;

    if (!t->valida) return 0;
    mira = bit_mira(b, HUFF_RAPIDA);
    e = t->lut[mira];
    if (e) {
        bit_consume(b, e >> 8);
        return e & 0xFF;
    }
    extra = t->sub_extra[mira];
    if (extra == 0) {  // código inválido
        bit_consume(b, HUFF_RAPIDA);
        return 0;
    }
    mira = bit_mira(b, HUFF_RAPIDA + extra);
    e = t->sublut[t->sub_base[(mira >> extra)] + (mira & ((1u << extra) - 1))];
    if (e) {
        bit_consume(b, e >> 8);
        return e & 0xFF;
    }
    bit_consume(b, HUFF_RAPIDA + extra);
    return 0;
}

// ------------------------------------------------------------------ IDCT

// IDCT separable por descomposición par/impar, con las constantes exactas del
// coseno en coma fija de 13 bits (error de redondeo < 2^-12). Verificado a
// mano: para un bloque constante la salida es exacta y para F(1)=40 y F(4)=40
// coincide con el coseno exacto.
//
//   c1 = cos(  pi/16) = 8035      c5 = cos( 5pi/16) = 4551
//   c2 = cos( 2pi/16) = 7568      c6 = cos( 6pi/16) = 3135
//   c3 = cos( 3pi/16) = 6811      c7 = cos( 7pi/16) = 1598
//   c4 = cos( 4pi/16) = 5793 (también 1/sqrt(2))

static inline void idct_1d(const int32_t in[8], int32_t out[8], int desplaza) {
    // Parte par: transformada de 4 puntos sobre in[0], in[2], in[4], in[6].
    int32_t h = in[0] * 5793;   // C(0) F0
    int32_t a = in[4] * 5793;   // c4 F4
    int32_t x = in[2] * 7568 + in[6] * 3135;  // c2 F2 + c6 F6
    int32_t y = in[2] * 3135 - in[6] * 7568;  // c6 F2 - c2 F6
    int32_t e0 = h + a + x;
    int32_t e3 = h + a - x;
    int32_t e1 = h - a + y;
    int32_t e2 = h - a - y;

    // Parte impar: matriz 4x4 de cosenos sobre in[1], in[3], in[5], in[7].
    int32_t f1 = in[1], f3 = in[3], f5 = in[5], f7 = in[7];
    int32_t o0 = f1 * 8035 + f3 * 6811 + f5 * 4551 + f7 * 1598;
    int32_t o1 = f1 * 6811 - f3 * 1598 - f5 * 8035 - f7 * 4551;
    int32_t o2 = f1 * 4551 - f3 * 8035 + f5 * 1598 + f7 * 6811;
    int32_t o3 = f1 * 1598 - f3 * 4551 + f5 * 6811 - f7 * 8035;

    {
        int32_t redondeo = 1 << (desplaza - 1);
        out[0] = (e0 + o0 + redondeo) >> desplaza;
        out[7] = (e0 - o0 + redondeo) >> desplaza;
        out[1] = (e1 + o1 + redondeo) >> desplaza;
        out[6] = (e1 - o1 + redondeo) >> desplaza;
        out[2] = (e2 + o2 + redondeo) >> desplaza;
        out[5] = (e2 - o2 + redondeo) >> desplaza;
        out[3] = (e3 + o3 + redondeo) >> desplaza;
        out[4] = (e3 - o3 + redondeo) >> desplaza;
    }
}

// Acota para que datos rotos no desborden los enteros de 32 bits. Con JPEG
// válidos los coeficientes descuantizados no pasan de ~2048 y estos topes no
// se tocan nunca.
static inline int32_t acota_coef(int32_t v) {
    return v < -16384 ? -16384 : (v > 16383 ? 16383 : v);
}

static inline int32_t acota_paso(int32_t v) {
    return v < -32768 ? -32768 : (v > 32767 ? 32767 : v);
}

#if JPEG_NEON
// Las mismas cuentas en cuatro carriles de 32 bits: vmlaq_n_s32 multiplica y
// suma sin saturar, igual que el entero de C, y con los rangos acotados no se
// desborda.
static inline void idct_1d_neon(int32x4_t v[8], int desplaza) {
    int32x4_t h = vmulq_n_s32(v[0], 5793);
    int32x4_t a = vmulq_n_s32(v[4], 5793);
    int32x4_t x = vmlaq_n_s32(vmulq_n_s32(v[2], 7568), v[6], 3135);
    int32x4_t y = vmlaq_n_s32(vmulq_n_s32(v[2], 3135), v[6], -7568);
    int32x4_t e0 = vaddq_s32(vaddq_s32(h, a), x);
    int32x4_t e3 = vsubq_s32(vaddq_s32(h, a), x);
    int32x4_t e1 = vaddq_s32(vsubq_s32(h, a), y);
    int32x4_t e2 = vsubq_s32(vsubq_s32(h, a), y);
    int32x4_t o0 = vmlaq_n_s32(
        vmlaq_n_s32(vmlaq_n_s32(vmulq_n_s32(v[1], 8035), v[3], 6811), v[5], 4551),
        v[7], 1598);
    int32x4_t o1 = vmlaq_n_s32(
        vmlaq_n_s32(vmlaq_n_s32(vmulq_n_s32(v[1], 6811), v[3], -1598), v[5], -8035),
        v[7], -4551);
    int32x4_t o2 = vmlaq_n_s32(
        vmlaq_n_s32(vmlaq_n_s32(vmulq_n_s32(v[1], 4551), v[3], -8035), v[5], 1598),
        v[7], 6811);
    int32x4_t o3 = vmlaq_n_s32(
        vmlaq_n_s32(vmlaq_n_s32(vmulq_n_s32(v[1], 1598), v[3], -4551), v[5], 6811),
        v[7], -8035);
    int32x4_t redondeo = vdupq_n_s32(1 << (desplaza - 1));
    int32x4_t desp = vdupq_n_s32(-desplaza);

    v[0] = vshlq_s32(vaddq_s32(vaddq_s32(e0, o0), redondeo), desp);
    v[7] = vshlq_s32(vaddq_s32(vsubq_s32(e0, o0), redondeo), desp);
    v[1] = vshlq_s32(vaddq_s32(vaddq_s32(e1, o1), redondeo), desp);
    v[6] = vshlq_s32(vaddq_s32(vsubq_s32(e1, o1), redondeo), desp);
    v[2] = vshlq_s32(vaddq_s32(vaddq_s32(e2, o2), redondeo), desp);
    v[5] = vshlq_s32(vaddq_s32(vsubq_s32(e2, o2), redondeo), desp);
    v[3] = vshlq_s32(vaddq_s32(vaddq_s32(e3, o3), redondeo), desp);
    v[4] = vshlq_s32(vaddq_s32(vsubq_s32(e3, o3), redondeo), desp);
}

// Equivalentes de acota_coef y acota_paso.
static inline int32x4_t acota_coef_neon(int32x4_t v) {
    return vminq_s32(vmaxq_s32(v, vdupq_n_s32(-16384)), vdupq_n_s32(16383));
}

static inline int32x4_t acota_paso_neon(int32x4_t v) {
    return vminq_s32(vmaxq_s32(v, vdupq_n_s32(-32768)), vdupq_n_s32(32767));
}

// Traspone una matriz 4x4 de enteros de 32 bits.
static inline void traspone_4x4(int32x4_t *r0, int32x4_t *r1, int32x4_t *r2,
                                int32x4_t *r3) {
    int32x4x2_t t0 = vtrnq_s32(*r0, *r1);
    int32x4x2_t t1 = vtrnq_s32(*r2, *r3);
    // vtrn1q/vtrn2q en vez de vtrnq_s64: GCC no acepta el inicializador de
    // vtrnq_s64, pero las dos mitades son exactamente el mismo intercambio.
    int64x2_t a0 = vreinterpretq_s64_s32(t0.val[0]), a1 = vreinterpretq_s64_s32(t0.val[1]);
    int64x2_t b0 = vreinterpretq_s64_s32(t1.val[0]), b1 = vreinterpretq_s64_s32(t1.val[1]);
    *r0 = vreinterpretq_s32_s64(vtrn1q_s64(a0, b0));
    *r1 = vreinterpretq_s32_s64(vtrn1q_s64(a1, b1));
    *r2 = vreinterpretq_s32_s64(vtrn2q_s64(a0, b0));
    *r3 = vreinterpretq_s32_s64(vtrn2q_s64(a1, b1));
}

// Pasada de columnas: cuatro columnas a la vez, con la misma aritmética y el
// mismo atajo de solo DC que la escalar.
static void idct_columnas_neon(const int16_t *coef, const TablaCuant *q,
                               int32_t *filas) {
    int g, i;
    for (g = 0; g < 8; g += 4) {
        int32x4_t v[8];
        int32x4_t nz = vdupq_n_s32(0);
        int32x4_t dc;
        uint32x4_t solo_dc;

        for (i = 0; i < 8; i++) {
            int32x4_t c = vmovl_s16(vld1_s16(coef + i * 8 + g));
            int32x4_t cu =
                vreinterpretq_s32_u32(vmovl_u16(vld1_u16(q->v + i * 8 + g)));
            v[i] = acota_coef_neon(vmulq_s32(c, cu));
        }
        for (i = 1; i < 8; i++) nz = vorrq_s32(nz, v[i]);
        solo_dc = vceqq_s32(nz, vdupq_n_s32(0));
        dc = vshrq_n_s32(vaddq_s32(vmulq_n_s32(v[0], 5793), vdupq_n_s32(1024)), 11);

        idct_1d_neon(v, 11);

        for (i = 0; i < 8; i++) {
            v[i] = vbslq_s32(solo_dc, dc, acota_paso_neon(v[i]));
            vst1q_s32(filas + i * 8 + g, v[i]);
        }
    }
}

// Pasada de filas: cuatro filas a la vez. Se traspone cada mitad para
// reutilizar la mariposa de cuatro carriles y se guarda estrechando a bytes.
static void idct_filas_neon(const int32_t *filas, uint8_t *dst, int stride) {
    int r, k;
    for (r = 0; r < 8; r += 4) {
        int32x4_t a0 = vld1q_s32(filas + r * 8);
        int32x4_t a1 = vld1q_s32(filas + r * 8 + 4);
        int32x4_t b0 = vld1q_s32(filas + (r + 1) * 8);
        int32x4_t b1 = vld1q_s32(filas + (r + 1) * 8 + 4);
        int32x4_t c0 = vld1q_s32(filas + (r + 2) * 8);
        int32x4_t c1 = vld1q_s32(filas + (r + 2) * 8 + 4);
        int32x4_t d0 = vld1q_s32(filas + (r + 3) * 8);
        int32x4_t d1 = vld1q_s32(filas + (r + 3) * 8 + 4);
        int32x4_t v[8];

        traspone_4x4(&a0, &b0, &c0, &d0);
        traspone_4x4(&a1, &b1, &c1, &d1);
        v[0] = a0;
        v[1] = b0;
        v[2] = c0;
        v[3] = d0;
        v[4] = a1;
        v[5] = b1;
        v[6] = c1;
        v[7] = d1;

        idct_1d_neon(v, 17);

        traspone_4x4(&v[0], &v[1], &v[2], &v[3]);
        traspone_4x4(&v[4], &v[5], &v[6], &v[7]);

        for (k = 0; k < 4; k++) {
            int32x4_t lo =
                vminq_s32(vmaxq_s32(v[k], vdupq_n_s32(-128)), vdupq_n_s32(127));
            int32x4_t hi =
                vminq_s32(vmaxq_s32(v[4 + k], vdupq_n_s32(-128)), vdupq_n_s32(127));
            lo = vaddq_s32(lo, vdupq_n_s32(128));
            hi = vaddq_s32(hi, vdupq_n_s32(128));
            vst1_u8(dst + (size_t)(r + k) * (size_t)stride,
                    vqmovun_s16(vcombine_s16(vmovn_s32(lo), vmovn_s32(hi))));
        }
    }
}

static void idct_bloque_neon(const int16_t *coef, const TablaCuant *q, uint8_t *dst,
                             int stride) {
    int32_t filas[64];
    idct_columnas_neon(coef, q, filas);
    idct_filas_neon(filas, dst, stride);
}
#endif  // JPEG_NEON

#if !JPEG_SSE2
// Descuantiza, aplica la IDCT y escribe el bloque 8x8 en dst. La
// descuantización se hace al cargar cada columna: no hay copia intermedia del
// bloque.
static void idct_bloque_escalar(const int16_t *coef, const TablaCuant *q, uint8_t *dst,
                                int stride) {
    int32_t filas[64];
    int i, col, fila;

    for (col = 0; col < 8; col++) {
        int32_t in[8], out[8];
        for (i = 0; i < 8; i++)
            in[i] = acota_coef((int32_t)coef[i * 8 + col] * q->v[i * 8 + col]);
        if (in[1] == 0 && in[2] == 0 && in[3] == 0 && in[4] == 0 && in[5] == 0 &&
            in[6] == 0 && in[7] == 0) {
            // Mismo resultado que el camino completo con solo DC.
            int32_t dc = (in[0] * 5793 + 1024) >> 11;
            for (i = 0; i < 8; i++) filas[i * 8 + col] = dc;
            continue;
        }
        idct_1d(in, out, 11);
        for (i = 0; i < 8; i++) filas[i * 8 + col] = acota_paso(out[i]);
    }

    // Filas: normalización final (13 + 2 + 2 = 17) y desplazamiento de nivel.
    for (fila = 0; fila < 8; fila++) {
        int32_t in[8], out[8];
        uint8_t *d = dst + (size_t)fila * (size_t)stride;
        for (i = 0; i < 8; i++) in[i] = filas[fila * 8 + i];
        idct_1d(in, out, 17);
        for (i = 0; i < 8; i++) d[i] = limita8((int)out[i] + 128);
    }
}
#endif  // !JPEG_SSE2

#if JPEG_SSE2
// IDCT 1D de 4 carriles en SSE2 puro (sin SSE4.1): usa _mm_madd_epi16 sobre
// entradas ya acotadas a [-16384, 16383] (columnas) o [-32768, 32767] (filas).
// Cada producto y suma cabe en int32_t sin desbordamiento (máx |sum| <= 1.42e9).
static inline void idct_1d_sse2(const __m128i in[8], __m128i out[8], int desplaza) {
    const __m128i c5793_0 = _mm_set_epi16(0, 5793, 0, 5793, 0, 5793, 0, 5793);
    const __m128i c2_c6 = _mm_set_epi16(3135, 7568, 3135, 7568, 3135, 7568, 3135, 7568);
    const __m128i c6_mc2 = _mm_set_epi16(-7568, 3135, -7568, 3135, -7568, 3135, -7568, 3135);
    const __m128i red = _mm_set1_epi32(1 << (desplaza - 1));

    __m128i h = _mm_madd_epi16(_mm_unpacklo_epi16(in[0], in[0]), c5793_0);
    __m128i a = _mm_madd_epi16(_mm_unpacklo_epi16(in[4], in[4]), c5793_0);
    __m128i ha_pos = _mm_add_epi32(h, a);
    __m128i ha_neg = _mm_sub_epi32(h, a);
    __m128i p26 = _mm_unpacklo_epi16(in[2], in[6]);
    __m128i x = _mm_madd_epi16(p26, c2_c6);
    __m128i y = _mm_madd_epi16(p26, c6_mc2);
    __m128i e0 = _mm_add_epi32(ha_pos, x);
    __m128i e3 = _mm_sub_epi32(ha_pos, x);
    __m128i e1 = _mm_add_epi32(ha_neg, y);
    __m128i e2 = _mm_sub_epi32(ha_neg, y);

    __m128i p13 = _mm_unpacklo_epi16(in[1], in[3]);
    __m128i p57 = _mm_unpacklo_epi16(in[5], in[7]);
    __m128i o0 = _mm_add_epi32(
        _mm_madd_epi16(p13, _mm_set_epi16(6811, 8035, 6811, 8035, 6811, 8035, 6811, 8035)),
        _mm_madd_epi16(p57, _mm_set_epi16(1598, 4551, 1598, 4551, 1598, 4551, 1598, 4551)));
    __m128i o1 = _mm_add_epi32(
        _mm_madd_epi16(p13, _mm_set_epi16(-1598, 6811, -1598, 6811, -1598, 6811, -1598, 6811)),
        _mm_madd_epi16(p57, _mm_set_epi16(-4551, -8035, -4551, -8035, -4551, -8035, -4551, -8035)));
    __m128i o2 = _mm_add_epi32(
        _mm_madd_epi16(p13, _mm_set_epi16(-8035, 4551, -8035, 4551, -8035, 4551, -8035, 4551)),
        _mm_madd_epi16(p57, _mm_set_epi16(6811, 1598, 6811, 1598, 6811, 1598, 6811, 1598)));
    __m128i o3 = _mm_add_epi32(
        _mm_madd_epi16(p13, _mm_set_epi16(-4551, 1598, -4551, 1598, -4551, 1598, -4551, 1598)),
        _mm_madd_epi16(p57, _mm_set_epi16(-8035, 6811, -8035, 6811, -8035, 6811, -8035, 6811)));

    out[0] = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(e0, o0), red), desplaza);
    out[7] = _mm_srai_epi32(_mm_add_epi32(_mm_sub_epi32(e0, o0), red), desplaza);
    out[1] = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(e1, o1), red), desplaza);
    out[6] = _mm_srai_epi32(_mm_add_epi32(_mm_sub_epi32(e1, o1), red), desplaza);
    out[2] = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(e2, o2), red), desplaza);
    out[5] = _mm_srai_epi32(_mm_add_epi32(_mm_sub_epi32(e2, o2), red), desplaza);
    out[3] = _mm_srai_epi32(_mm_add_epi32(_mm_add_epi32(e3, o3), red), desplaza);
    out[4] = _mm_srai_epi32(_mm_add_epi32(_mm_sub_epi32(e3, o3), red), desplaza);
}

static void idct_bloque_sse2(const int16_t *coef, const TablaCuant *q, uint8_t *dst,
                             int stride) {
    int16_t filas[64];
    int16_t tmp[64];
    int i, col;

    // Descuantiza y acota de forma segura (soporta uint16_t arbitrario en q).
    for (i = 0; i < 64; i++)
        tmp[i] = (int16_t)acota_coef((int32_t)coef[i] * (int32_t)q->v[i]);

    // Paso 1: 8 columnas en dos lotes de 4.
    for (col = 0; col < 8; col += 4) {
        __m128i in[8], out[8];
        for (i = 0; i < 8; i++)
            in[i] = _mm_loadl_epi64((const __m128i *)(const void *)(tmp + i * 8 + col));
        idct_1d_sse2(in, out, 11);
        for (i = 0; i < 8; i++) {
            __m128i s16 = _mm_packs_epi32(out[i], out[i]);
            _mm_storel_epi64((__m128i *)(void *)(filas + i * 8 + col), s16);
        }
    }

    // Paso 2: 8 filas en dos lotes de 4 (transpuestas desde filas[]).
    const __m128i c128 = _mm_set1_epi32(128);
    for (int r = 0; r < 8; r += 4) {
        __m128i in[8], out[8];
        for (i = 0; i < 8; i++) {
            in[i] = _mm_set_epi16(0, 0, 0, 0,
                                  filas[(r + 3) * 8 + i],
                                  filas[(r + 2) * 8 + i],
                                  filas[(r + 1) * 8 + i],
                                  filas[(r + 0) * 8 + i]);
        }
        idct_1d_sse2(in, out, 17);
        // Transpone 4x8 (out[0..7] con 4 filas en cada vector) a 4 filas de 8 bytes.
        __m128i t0 = _mm_packs_epi32(_mm_add_epi32(out[0], c128), _mm_add_epi32(out[1], c128));
        __m128i t1 = _mm_packs_epi32(_mm_add_epi32(out[2], c128), _mm_add_epi32(out[3], c128));
        __m128i t2 = _mm_packs_epi32(_mm_add_epi32(out[4], c128), _mm_add_epi32(out[5], c128));
        __m128i t3 = _mm_packs_epi32(_mm_add_epi32(out[6], c128), _mm_add_epi32(out[7], c128));
        // Ahora t0=(r0c0,r1c0,r2c0,r3c0, r0c1,r1c1,r2c1,r3c1), etc.
        __m128i u0 = _mm_unpacklo_epi16(t0, t1);  // c0,c2 interleaved for r0..r3
        __m128i u1 = _mm_unpackhi_epi16(t0, t1);  // c1,c3
        __m128i u2 = _mm_unpacklo_epi16(t2, t3);  // c4,c6
        __m128i u3 = _mm_unpackhi_epi16(t2, t3);  // c5,c7
        __m128i v0 = _mm_unpacklo_epi16(u0, u1);  // c0,c1,c2,c3 for r0,r1
        __m128i v1 = _mm_unpackhi_epi16(u0, u1);  // c0,c1,c2,c3 for r2,r3
        __m128i v2 = _mm_unpacklo_epi16(u2, u3);  // c4,c5,c6,c7 for r0,r1
        __m128i v3 = _mm_unpackhi_epi16(u2, u3);  // c4,c5,c6,c7 for r2,r3
        __m128i r0 = _mm_unpacklo_epi64(v0, v2);
        __m128i r1 = _mm_unpackhi_epi64(v0, v2);
        __m128i r2 = _mm_unpacklo_epi64(v1, v3);
        __m128i r3 = _mm_unpackhi_epi64(v1, v3);
        _mm_storel_epi64((__m128i *)(void *)(dst + (size_t)(r + 0) * (size_t)stride),
                         _mm_packus_epi16(r0, r0));
        _mm_storel_epi64((__m128i *)(void *)(dst + (size_t)(r + 1) * (size_t)stride),
                         _mm_packus_epi16(r1, r1));
        _mm_storel_epi64((__m128i *)(void *)(dst + (size_t)(r + 2) * (size_t)stride),
                         _mm_packus_epi16(r2, r2));
        _mm_storel_epi64((__m128i *)(void *)(dst + (size_t)(r + 3) * (size_t)stride),
                         _mm_packus_epi16(r3, r3));
    }
}
#endif  // JPEG_SSE2

static void idct_bloque(const int16_t *coef, const TablaCuant *q, uint8_t *dst,
                        int stride) {
    // Ruta rápida solo-DC: si los 63 coeficientes AC son cero, todos los píxeles
    // valen exactamente lo mismo que en idct_1d.
    uint16_t ac = 0;
    for (int i = 1; i < 64; i++) ac |= (uint16_t)coef[i];
    if (ac == 0) {
        int32_t in0 = acota_coef((int32_t)coef[0] * (int32_t)q->v[0]);
        int32_t dc_col = (in0 * 5793 + 1024) >> 11;
        int32_t dc = (dc_col * 5793 + 65536) >> 17;
        uint8_t px = limita8((int)dc + 128);
        for (int r = 0; r < 8; r++)
            memset(dst + (size_t)r * (size_t)stride, px, 8);
        return;
    }
#if JPEG_NEON
    if (NEON_ACTIVO()) {
        idct_bloque_neon(coef, q, dst, stride);
        return;
    }
#endif
#if JPEG_SSE2
    idct_bloque_sse2(coef, q, dst, stride);
#else
    idct_bloque_escalar(coef, q, dst, stride);
#endif
}

#ifdef ANACLETO_PRUEBAS
void jpeg_prueba_idct(const int16_t *coef, const uint16_t *cuant, uint8_t *dst,
                      int stride) {
    TablaCuant q;
    int i;
    for (i = 0; i < 64; i++) q.v[i] = cuant[i];
    q.valida = 1;
    idct_bloque(coef, &q, dst, stride);
}
#endif

// ------------------------------------------------------------------ bloques

// Bloque secuencial: DC con predicción y AC por recorrido Huffman.
static void bloque_secuencial(BitLector *b, const TablaHuff *dc, const TablaHuff *ac,
                              int16_t *bloque, int *pred) {
    int k;
    int s = huff_decodifica(b, dc);

    memset(bloque, 0, 64 * sizeof(int16_t));
    if (s > 11) s = 11;  // tolerar datos rotos
    if (s) {
        *pred += extiende((int)bit_lee(b, s), s);
        // Un dato roto no debe desbordar el predictor.
        if (*pred > 32767) *pred = 32767;
        else if (*pred < -32768) *pred = -32768;
    }
    bloque[0] = (int16_t)*pred;

    k = 1;
    while (k < 64) {
        int rs = huff_decodifica(b, ac);
        int r = rs >> 4, sz = rs & 15;
        if (sz == 0) {
            if (r != 15) break;  // EOB
            k += 16;            // ZRL
        } else {
            k += r;
            if (k > 63) break;
            bloque[zigzag[k]] = (int16_t)extiende((int)bit_lee(b, sz), sz);
            k++;
        }
    }
}

// DC de la primera pasada progresiva.
static void bloque_dc_primera(BitLector *b, const TablaHuff *dc, int16_t *bloque,
                             int *pred, int al) {
    int s = huff_decodifica(b, dc);
    if (s > 11) s = 11;
    if (s) {
        *pred += extiende((int)bit_lee(b, s), s);
        if (*pred > 32767) *pred = 32767;
        else if (*pred < -32768) *pred = -32768;
    }
    bloque[0] = (int16_t)(*pred * (1 << al));
}

// Tabla vacía para escaneos sin DHT válida (evita desreferenciar NULL).
static const TablaHuff tabla_huff_vacia;

static const TablaHuff *escaneo_huff_dc(const Jpeg *j, const Escaneo *e, int si) {
    int idx = e->dc_idx[si];
    return (idx >= 0 && idx < j->ntablas) ? &j->tablas[idx] : &tabla_huff_vacia;
}

static const TablaHuff *escaneo_huff_ac(const Jpeg *j, const Escaneo *e, int si) {
    int idx = e->ac_idx[si];
    return (idx >= 0 && idx < j->ntablas) ? &j->tablas[idx] : &tabla_huff_vacia;
}

// DC de refinamiento: un bit por bloque que afina los bits bajos.
static void bloque_dc_refina(BitLector *b, int16_t *bloque, int al) {
    if (bit_lee(b, 1)) bloque[0] = (int16_t)((uint16_t)bloque[0] | (1u << al));
}

// AC de la primera pasada progresiva, con EOBRUN entre bloques.
static void bloque_ac_primera(BitLector *b, const TablaHuff *ac, int16_t *bloque,
                              int ss, int se, int al, int *eobrun) {
    int k = ss;
    if (*eobrun > 0) {
        (*eobrun)--;
        return;
    }
    while (k <= se) {
        int rs = huff_decodifica(b, ac);
        int r = rs >> 4, s = rs & 15;
        if (s == 0) {
            if (r == 15) {
                k += 16;
                continue;
            }
            // EOBn: el valor leído cuenta también el bloque actual; el resto
            // de la tirada se descuenta al empezar cada uno de los siguientes.
            *eobrun = (1 << r) + (r ? (int)bit_lee(b, r) : 0) - 1;
            break;
        }
        k += r;
        if (k > se) break;
        bloque[zigzag[k]] = (int16_t)(extiende((int)bit_lee(b, s), s) * (1 << al));
        k++;
    }
}

// AC de refinamiento: los coeficientes ya no nulos reciben un bit de
// corrección y se insertan los nuevos de magnitud 1 << al.
static void bloque_ac_refina(BitLector *b, const TablaHuff *ac, int16_t *bloque,
                             int ss, int se, int al, int *eobrun) {
    int p1 = 1 << al;
    int k = ss;

    if (*eobrun > 0) {
        for (; k <= se; k++) {
            int16_t *c = &bloque[zigzag[k]];
            if (*c != 0 && bit_lee(b, 1) && (((*c < 0 ? -*c : *c) & p1) == 0))
                *c = (int16_t)(*c + (*c > 0 ? p1 : -p1));
        }
        (*eobrun)--;
        return;
    }

    while (k <= se) {
        int rs = huff_decodifica(b, ac);
        int r = rs >> 4, s = rs & 15;
        int nuevo = 0;

        if (s == 0) {
            if (r < 15) {
                // Igual que en la primera pasada: el bloque actual ya cuenta.
                *eobrun = (1 << r) + (r ? (int)bit_lee(b, r) : 0) - 1;
                for (; k <= se; k++) {
                    int16_t *c = &bloque[zigzag[k]];
                    if (*c != 0 && bit_lee(b, 1) && (((*c < 0 ? -*c : *c) & p1) == 0))
                        *c = (int16_t)(*c + (*c > 0 ? p1 : -p1));
                }
                return;
            }
            r = 15;  // ZRL: 16 ceros (para en el 16.º y luego k++)
        } else {
            if (s != 1) return;  // corrupto: se abandona el bloque
            nuevo = bit_lee(b, 1) ? p1 : -p1;
        }

        // Avanza r ceros refinando los coeficientes no nulos que haya.
        while (k <= se) {
            int16_t *c = &bloque[zigzag[k]];
            if (*c != 0) {
                if (bit_lee(b, 1) && (((*c < 0 ? -*c : *c) & p1) == 0))
                    *c = (int16_t)(*c + (*c > 0 ? p1 : -p1));
            } else {
                if (r == 0) break;
                r--;
            }
            k++;
        }
        if (k <= se) {
            if (s != 0) bloque[zigzag[k]] = (int16_t)nuevo;
            k++;
        }
    }
}

static void bloque_escaneo(Jpeg *j, BitLector *b, const Escaneo *e, int si, int ci,
                           int16_t *blq, int *pred, int *eobrun) {
    if (!j->progresivo) {
        bloque_secuencial(b, escaneo_huff_dc(j, e, si), escaneo_huff_ac(j, e, si), blq,
                          &pred[ci]);
        return;
    }
    if (e->ss == 0) {
        if (e->ah == 0) bloque_dc_primera(b, escaneo_huff_dc(j, e, si), blq, &pred[ci], e->al);
        else bloque_dc_refina(b, blq, e->al);
    } else {
        if (e->ah == 0)
            bloque_ac_primera(b, escaneo_huff_ac(j, e, si), blq, e->ss, e->se, e->al, eobrun);
        else
            bloque_ac_refina(b, escaneo_huff_ac(j, e, si), blq, e->ss, e->se, e->al, eobrun);
    }
}

// ------------------------------------------------------------------ escaneos (modo coeficientes)

static void decodifica_escaneo(Jpeg *j, const Escaneo *e) {
    BitLector b;
    int pred[MAXC] = {0};
    int eobrun = 0;
    int reinicios = 0;
    int ns = e->ncomp;
    int mx_total, my_total, my, mx;

    b.datos = j->datos;
    b.pos = e->inicio;
    b.fin = e->fin;
    b.acc = 0;
    b.nbits = 0;
    b.marcador = 0;

    if (ns == 1) {
        // En un escaneo no intercalado el MCU es un bloque y la rejilla es la
        // del componente, ceil(X_i/8) x ceil(Y_i/8), que puede ser menor que
        // la acolchada de los escaneos intercalados si la imagen no es
        // múltiplo del MCU. El índice usa el paso de la rejilla acolchada.
        const Componente *co = &j->comp[e->comps[0]];
        mx_total = (co->ancho_muestras + 7) / 8;
        my_total = (co->alto_muestras + 7) / 8;
    } else {
        mx_total = j->mcu_x;
        my_total = j->mcu_y;
    }

    for (my = 0; my < my_total; my++) {
        for (mx = 0; mx < mx_total; mx++) {
            if (j->dri > 0) {
                if (reinicios == 0) {
                    bit_sincroniza(&b);
                    memset(pred, 0, sizeof pred);
                    eobrun = 0;
                    reinicios = j->dri;
                }
                reinicios--;
            }
            if (ns == 1) {
                Componente *co = &j->comp[e->comps[0]];
                int16_t *blq = co->coef + ((size_t)my * (size_t)co->bloques_x + (size_t)mx) * 64;
                bloque_escaneo(j, &b, e, 0, e->comps[0], blq, pred, &eobrun);
            } else {
                int i;
                for (i = 0; i < ns; i++) {
                    int ci = e->comps[i];
                    Componente *co = &j->comp[ci];
                    int by, bx;
                    for (by = 0; by < co->v; by++) {
                        for (bx = 0; bx < co->h; bx++) {
                            size_t fila = (size_t)(my * co->v + by);
                            size_t col = (size_t)(mx * co->h + bx);
                            int16_t *blq = co->coef + (fila * (size_t)co->bloques_x + col) * 64;
                            bloque_escaneo(j, &b, e, i, ci, blq, pred, &eobrun);
                        }
                    }
                }
            }
        }
    }
}

// ------------------------------------------------------------------ bandas

// Decodifica la siguiente banda en modo flujo (secuencial intercalado).
static int decodifica_banda_flujo(Jpeg *j) {
    int banda = j->siguiente_banda;
    int mx, i;

    if (banda >= j->mcu_y) return -1;

    for (mx = 0; mx < j->mcu_x; mx++) {
        if (j->dri > 0) {
            if (j->reinicios == 0) {
                bit_sincroniza(&j->bits);
                memset(j->dc_pred, 0, sizeof j->dc_pred);
                j->reinicios = j->dri;
            }
            j->reinicios--;
        }
        // El orden de bloques dentro del MCU es el de la cabecera SOS, que
        // no tiene por qué coincidir con el del SOF.
        for (i = 0; i < j->ncomp; i++) {
            int c = j->escaneos[0].comps[i];
            int td = j->escaneos[0].td[i];
            int ta = j->escaneos[0].ta[i];
            Componente *co = &j->comp[c];
            int by, bx;
            if (td < 0 || td >= MAXHT || ta < 0 || ta >= MAXHT) return -1;
            co->td = td;
            co->ta = ta;
            for (by = 0; by < co->v; by++) {
                for (bx = 0; bx < co->h; bx++) {
                    int16_t bloque[64];
                    uint8_t *dst = co->banda + (size_t)(by * 8) * (size_t)co->ancho_banda +
                                   (size_t)(mx * co->h + bx) * 8;
                    bloque_secuencial(&j->bits, escaneo_huff_dc(j, &j->escaneos[0], i),
                                      escaneo_huff_ac(j, &j->escaneos[0], i),
                                      bloque, &j->dc_pred[c]);
                    idct_bloque(bloque, &j->cuant[co->tq], dst, co->ancho_banda);
                }
            }
        }
    }

    j->banda_actual = banda;
    j->banda_y = banda * 8 * j->vmax;
    j->siguiente_banda = banda + 1;
    j->filas_banda = imin(8 * j->vmax, j->alto - j->banda_y);
    return 0;
}

// Prepara una banda concreta a partir de los coeficientes ya decodificados.
static int prepara_banda_coef(Jpeg *j, int banda) {
    int c;

    if (j->banda_actual == banda) return 0;
    if (banda < 0 || banda >= j->mcu_y) return -1;

    for (c = 0; c < j->ncomp; c++) {
        Componente *co = &j->comp[c];
        int by, col;
        for (by = 0; by < co->v; by++) {
            int fila_bloque = banda * co->v + by;
            for (col = 0; col < co->bloques_x; col++) {
                const int16_t *blq = co->coef +
                    ((size_t)fila_bloque * (size_t)co->bloques_x + (size_t)col) * 64;
                idct_bloque(blq, &j->cuant[co->tq],
                            co->banda + (size_t)(by * 8) * (size_t)co->ancho_banda + (size_t)col * 8,
                            co->ancho_banda);
            }
        }
    }

    j->banda_actual = banda;
    j->banda_y = banda * 8 * j->vmax;
    j->filas_banda = imin(8 * j->vmax, j->alto - j->banda_y);
    return 0;
}

static int asegura_fila(Jpeg *j, int y) {
    int banda;
    if (j->banda_actual >= 0 && y >= j->banda_y && y < j->banda_y + j->filas_banda) return 0;
    banda = y / (8 * j->vmax);
    if (j->modo_flujo) {
        while (j->banda_actual < banda) {
            if (decodifica_banda_flujo(j) != 0) return -1;
        }
    } else {
        if (prepara_banda_coef(j, banda) != 0) return -1;
    }
    return 0;
}

// ------------------------------------------------------------------ filas RGB

#if JPEG_NEON
// Mezcla vertical con h == hmax: cambia de fila pero no de columna. Es la
// misma cuenta que el bucle general (h0 = muestra * hmax) con
// den = 2^desplaza.
static void fila_vertical_neon(uint8_t *dst, const uint8_t *f0, const uint8_t *f1,
                               int ancho, int hmax, int wv, int fy, int mitad,
                               int desplaza) {
    uint16x8_t vwv = vdupq_n_u16((uint16_t)(hmax * wv));
    uint16x8_t vfy = vdupq_n_u16((uint16_t)(hmax * fy));
    uint16x8_t vmitad = vdupq_n_u16((uint16_t)mitad);
    int16x8_t vdesp = vdupq_n_s16((int16_t)-desplaza);
    int x = 0;

    for (; x + 16 <= ancho; x += 16) {
        uint16x8_t a = vmovl_u8(vld1_u8(f0 + x));
        uint16x8_t b = vmovl_u8(vld1_u8(f0 + x + 8));
        uint16x8_t c = vmovl_u8(vld1_u8(f1 + x));
        uint16x8_t d = vmovl_u8(vld1_u8(f1 + x + 8));
        uint16x8_t na =
            vaddq_u16(vaddq_u16(vmulq_u16(a, vwv), vmulq_u16(c, vfy)), vmitad);
        uint16x8_t nb =
            vaddq_u16(vaddq_u16(vmulq_u16(b, vwv), vmulq_u16(d, vfy)), vmitad);
        vst1_u8(dst + x, vmovn_u16(vshlq_u16(na, vdesp)));
        vst1_u8(dst + x + 8, vmovn_u16(vshlq_u16(nb, vdesp)));
    }
    for (; x < ancho; x++) {
        int h0 = f0[x] * hmax, h1 = f1[x] * hmax;
        dst[x] = (uint8_t)((h0 * wv + h1 * fy + mitad) >> desplaza);
    }
}

// Ratio horizontal 2:1 (hmax == 2 y h == 1): cada par de salida sale de una
// muestra y su vecina, con las mismas ponderaciones que el bucle general.
static void fila_h2_neon(uint8_t *dst, const uint8_t *f0, const uint8_t *f1,
                         int ancho, int am, int wv, int fy, int mitad,
                         int desplaza) {
    uint16x8_t vwv = vdupq_n_u16((uint16_t)wv);
    uint16x8_t vfy = vdupq_n_u16((uint16_t)fy);
    uint16x8_t vmitad = vdupq_n_u16((uint16_t)mitad);
    int16x8_t vdesp = vdupq_n_s16((int16_t)-desplaza);
    int parejas = (ancho + 1) / 2;
    int k = 0;

    // Con k + 8 < am, la muestra vecina de todos los carriles existe y no hay
    // que sujetarla al borde.
    for (; k + 8 <= ancho / 2 && k + 8 < am; k += 8) {
        uint16x8_t a = vmovl_u8(vld1_u8(f0 + k));
        uint16x8_t b = vmovl_u8(vld1_u8(f0 + k + 1));
        uint16x8_t c = vmovl_u8(vld1_u8(f1 + k));
        uint16x8_t d = vmovl_u8(vld1_u8(f1 + k + 1));
        uint16x8_t he = vshlq_n_u16(a, 1);
        uint16x8_t ho = vaddq_u16(a, b);
        uint16x8_t ve = vshlq_n_u16(c, 1);
        uint16x8_t vo = vaddq_u16(c, d);
        uint16x8_t ne =
            vaddq_u16(vaddq_u16(vmulq_u16(he, vwv), vmulq_u16(ve, vfy)), vmitad);
        uint16x8_t no =
            vaddq_u16(vaddq_u16(vmulq_u16(ho, vwv), vmulq_u16(vo, vfy)), vmitad);
        uint8x8x2_t z;
        z.val[0] = vmovn_u16(vshlq_u16(ne, vdesp));
        z.val[1] = vmovn_u16(vshlq_u16(no, vdesp));
        vst2_u8(dst + 2 * k, z);
    }
    for (; k < parejas; k++) {
        int b = k + 1 < am ? k + 1 : am - 1;
        int h0e = f0[k] * 2, h0o = f0[k] + f0[b];
        int h1e = f1[k] * 2, h1o = f1[k] + f1[b];
        dst[2 * k] = (uint8_t)((h0e * wv + h1e * fy + mitad) >> desplaza);
        if (2 * k + 1 < ancho)
            dst[2 * k + 1] = (uint8_t)((h0o * wv + h1o * fy + mitad) >> desplaza);
    }
}
#endif  // JPEG_NEON

// Submuestrea una componente para la fila y de la imagen en fila_up[c].
// Interpolación bilineal; en los bordes de banda se sujeta a la fila límite.
static void fila_componente(Jpeg *j, int c, int y) {
    const Componente *co = &j->comp[c];
    int local = y - j->banda_y;
    int py = local * co->v;
    int ey = py / j->vmax;
    int fy = py % j->vmax;
    int fila_max = co->banda_filas - 1;
    int tope = co->alto_muestras - 1 - j->banda_actual * 8 * co->v;
    int ey2;
    const uint8_t *pl = co->banda;
    int ab = co->ancho_banda;
    uint8_t *dst = j->fila_up[c];
    const uint8_t *f0, *f1;
    int den, mitad, wv;

    if (tope < fila_max) fila_max = tope;
    if (fila_max < 0) fila_max = 0;
    if (ey > fila_max) ey = fila_max;
    ey2 = ey + 1 < fila_max ? ey + 1 : fila_max;

    if (co->h == j->hmax && co->v == j->vmax) {
        memcpy(dst, pl + (size_t)ey * (size_t)ab, (size_t)j->ancho);
        return;
    }

    f0 = pl + (size_t)ey * (size_t)ab;
    f1 = pl + (size_t)ey2 * (size_t)ab;
    den = j->hmax * j->vmax;
    mitad = den / 2;
    wv = j->vmax - fy;

#if JPEG_NEON
    if (NEON_ACTIVO()) {
        int d = den, desplaza = 0;
        while (d > 1 && (d & 1) == 0) {
            d >>= 1;
            desplaza++;
        }
        // La división solo se puede hacer con un desplazamiento si den es
        // potencia de dos; si no, se queda el bucle escalar.
        if (d == 1) {
            if (co->h == j->hmax) {
                fila_vertical_neon(dst, f0, f1, j->ancho, j->hmax, wv, fy, mitad,
                                   desplaza);
                return;
            }
            if (j->hmax == 2 && co->h == 1) {
                fila_h2_neon(dst, f0, f1, j->ancho, co->ancho_muestras, wv, fy,
                             mitad, desplaza);
                return;
            }
        }
    }
#endif

    {
        const int *me = j->mx_e + (size_t)c * (size_t)j->ancho;
        const int *me2 = j->mx_e2 + (size_t)c * (size_t)j->ancho;
        const uint8_t *mf = j->mx_f + (size_t)c * (size_t)j->ancho;
        int x;
        for (x = 0; x < j->ancho; x++) {
            int e = me[x], e2 = me2[x], f = mf[x];
            int h0 = f0[e] * (j->hmax - f) + f0[e2] * f;
            int h1 = f1[e] * (j->hmax - f) + f1[e2] * f;
            dst[x] = (uint8_t)((h0 * wv + h1 * fy + mitad) / den);
        }
    }
}

// Convierte una fila de componentes a RGB de 8 bits o, con cmyk_crudo=1 y 4
// componentes, a CMYK crudo de 4 canales sin invertir la convención de Adobe.
static void fila_salida(Jpeg *j, int y, uint8_t *dst, int cmyk_crudo) {
    int c, x;
    const uint8_t *f0, *f1, *f2, *f3;

    for (c = 0; c < j->ncomp; c++) fila_componente(j, c, y);
    f0 = j->fila_up[0];
    f1 = j->ncomp > 1 ? j->fila_up[1] : f0;
    f2 = j->ncomp > 2 ? j->fila_up[2] : f0;
    f3 = j->ncomp > 3 ? j->fila_up[3] : f0;

    if (cmyk_crudo) {
        if (j->ycck) {
            for (x = 0; x < j->ancho; x++) {
                int yy = f0[x];
                int cb = (int)f1[x] - 128;
                int cr = (int)f2[x] - 128;
                int r = limita8(yy + ((91881 * cr) >> 16));
                int g = limita8(yy - ((22554 * cb + 46802 * cr) >> 16));
                int b = limita8(yy + ((116130 * cb) >> 16));
                dst[4 * x] = (uint8_t)(255 - r);
                dst[4 * x + 1] = (uint8_t)(255 - g);
                dst[4 * x + 2] = (uint8_t)(255 - b);
                dst[4 * x + 3] = f3[x];
            }
        } else {
            for (x = 0; x < j->ancho; x++) {
                dst[4 * x] = f0[x];
                dst[4 * x + 1] = f1[x];
                dst[4 * x + 2] = f2[x];
                dst[4 * x + 3] = f3[x];
            }
        }
        return;
    }

    if (j->ncomp <= 2) {  // gris (con 2 componentes se usa el primero)
        for (x = 0; x < j->ancho; x++) {
            uint8_t v = f0[x];
            dst[3 * x] = v;
            dst[3 * x + 1] = v;
            dst[3 * x + 2] = v;
        }
        return;
    }

    if (j->ncomp == 3) {
        if (j->directo_rgb) {
            for (x = 0; x < j->ancho; x++) {
                dst[3 * x] = f0[x];
                dst[3 * x + 1] = f1[x];
                dst[3 * x + 2] = f2[x];
            }
        } else {
            for (x = 0; x < j->ancho; x++) {
                int yy = f0[x];
                int cb = (int)f1[x] - 128;
                int cr = (int)f2[x] - 128;
                dst[3 * x] = limita8(yy + ((91881 * cr) >> 16));
                dst[3 * x + 1] = limita8(yy - ((22554 * cb + 46802 * cr) >> 16));
                dst[3 * x + 2] = limita8(yy + ((116130 * cb) >> 16));
            }
        }
        return;
    }

    // 4 componentes: CMYK (transformación 0) o YCCK (transformación 2).
    // Los valores guardados por Adobe van invertidos (255 = sin tinta), así
    // que la mezcla con la K es un producto directo.
    if (j->ycck) {
        for (x = 0; x < j->ancho; x++) {
            int yy = f0[x];
            int cb = (int)f1[x] - 128;
            int cr = (int)f2[x] - 128;
            int k = f3[x];
            int r = limita8(yy + ((91881 * cr) >> 16));
            int g = limita8(yy - ((22554 * cb + 46802 * cr) >> 16));
            int b = limita8(yy + ((116130 * cb) >> 16));
            dst[3 * x] = (uint8_t)multiplica255(r, k);
            dst[3 * x + 1] = (uint8_t)multiplica255(g, k);
            dst[3 * x + 2] = (uint8_t)multiplica255(b, k);
        }
    } else {
        for (x = 0; x < j->ancho; x++) {
            int k = f3[x];
            dst[3 * x] = (uint8_t)multiplica255(f0[x], k);
            dst[3 * x + 1] = (uint8_t)multiplica255(f1[x], k);
            dst[3 * x + 2] = (uint8_t)multiplica255(f2[x], k);
        }
    }
}

// ------------------------------------------------------------------ análisis de marcadores

static size_t fin_de_escaneo(const Jpeg *j, size_t desde) {
    size_t p = desde;
    while (p + 1 < j->n) {
        if (j->datos[p] != 0xFF) {
            p++;
            continue;
        }
        {
            size_t q = p;
            uint8_t b;
            while (q < j->n && j->datos[q] == 0xFF) q++;
            if (q >= j->n) return j->n;
            b = j->datos[q];
            if (b == 0x00) {  // relleno de datos
                p = q + 1;
                continue;
            }
            if (b >= 0xD0 && b <= 0xD7) {  // reinicio
                p = q + 1;
                continue;
            }
            return p;  // marcador real
        }
    }
    return j->n;
}

static int lee_dqt(Jpeg *j, const uint8_t *seg, size_t n) {
    while (n >= 1) {
        int pq = seg[0] >> 4, tq = seg[0] & 15;
        int bytes = pq ? 2 : 1;
        int i;
        if (tq >= MAXQT) return -1;
        seg++;
        n--;
        if (n < (size_t)(64 * bytes)) return -1;
        for (i = 0; i < 64; i++) {
            int v = bytes == 2 ? (seg[0] << 8) | seg[1] : seg[0];
            j->cuant[tq].v[zigzag[i]] = (uint16_t)v;
            seg += bytes;
            n -= (size_t)bytes;
        }
        j->cuant[tq].valida = 1;
    }
    return 0;
}

static int lee_dht(Jpeg *j, const uint8_t *seg, size_t n) {
    while (n >= 17) {
        int tc = seg[0] >> 4, th = seg[0] & 15;
        int total = 0, i;
        const uint8_t *cuentas = seg + 1;
        const uint8_t *valores = seg + 17;
        if (tc > 1 || th >= MAXHT) return -1;
        for (i = 0; i < 16; i++) total += cuentas[i];
        if (total > 256 || n < (size_t)(17 + total)) return -1;
        construye_huff(tc == 0 ? &j->huff_dc[th] : &j->huff_ac[th], cuentas, valores);
        if (tc == 0) j->dc_idx[th] = -1;
        else j->ac_idx[th] = -1;
        seg += 17 + total;
        n -= (size_t)(17 + total);
    }
    return 0;
}

static int lee_sof(Jpeg *j, const uint8_t *seg, size_t n, int progresivo) {
    int i;
    if (n < 6) return -1;
    j->precision = seg[0];
    j->alto = (seg[1] << 8) | seg[2];
    j->ancho = (seg[3] << 8) | seg[4];
    j->ncomp = seg[5];
    if (j->precision != 8 || j->ancho <= 0 || j->alto <= 0 ||
        j->ncomp < 1 || j->ncomp > MAXC)
        return -1;
    if (n < (size_t)(6 + 3 * j->ncomp)) return -1;
    j->progresivo = progresivo;
    for (i = 0; i < j->ncomp; i++) {
        Componente *c = &j->comp[i];
        int hv = seg[7 + 3 * i];
        c->id = seg[6 + 3 * i];
        c->h = hv >> 4;
        c->v = hv & 15;
        c->tq = seg[8 + 3 * i];
        if (c->h < 1 || c->h > 4 || c->v < 1 || c->v > 4 || c->h * c->v > 10) return -1;
        if (c->tq >= MAXQT) return -1;
    }
    return 0;
}

static int snapshot_huff(Jpeg *j, int es_ac, int th, int *fallo) {
    int *cache = es_ac ? j->ac_idx : j->dc_idx;
    const TablaHuff *t = es_ac ? &j->huff_ac[th] : &j->huff_dc[th];
    if (!t->valida) return -1;
    if (cache[th] >= 0) return cache[th];
    if (j->ntablas >= MAXTABLAS_HUFF) {
        *fallo = 1;
        return -1;
    }
    if (j->ntablas == j->captablas) {
        int nueva = j->captablas ? j->captablas * 2 : 8;
        if (nueva > MAXTABLAS_HUFF) nueva = MAXTABLAS_HUFF;
        TablaHuff *p = a_realloc(j->tablas, (size_t)nueva * sizeof(TablaHuff));
        if (!p) {
            *fallo = 1;
            return -1;
        }
        j->tablas = p;
        j->captablas = nueva;
    }
    j->tablas[j->ntablas] = *t;
    cache[th] = j->ntablas++;
    return cache[th];
}

static int lee_sos(Jpeg *j, const uint8_t *seg, size_t n, size_t inicio) {
    Escaneo e;
    int ns, i, k;

    if (n < 1) return -1;
    ns = seg[0];
    if (ns < 1 || ns > j->ncomp || n < (size_t)(1 + 2 * ns + 3)) return -1;
    memset(&e, 0, sizeof e);
    for (i = 0; i < MAXC; i++) {
        e.dc_idx[i] = -1;
        e.ac_idx[i] = -1;
    }
    e.ncomp = ns;
    for (i = 0; i < ns; i++) {
        int cs = seg[1 + 2 * i];
        int tdta = seg[2 + 2 * i];
        int idx = -1;
        for (k = 0; k < j->ncomp; k++)
            if (j->comp[k].id == cs) { idx = k; break; }
        if (idx < 0) return -1;
        e.comps[i] = idx;
        e.td[i] = tdta >> 4;
        e.ta[i] = tdta & 15;
        if (e.td[i] >= MAXHT || e.ta[i] >= MAXHT) return -1;
    }
    e.ss = seg[1 + 2 * ns];
    e.se = seg[2 + 2 * ns];
    e.ah = seg[3 + 2 * ns] >> 4;
    e.al = seg[3 + 2 * ns] & 15;
    if (e.ss > e.se || e.se > 63) return -1;
    if (j->progresivo && e.ss > 0 && ns != 1) return -1;
    if (e.ah > 13 || e.al > 13) return -1;
    {
        int usa_dc = !j->progresivo || (e.ss == 0 && e.ah == 0);
        int usa_ac = !j->progresivo || e.ss > 0;
        int fallo = 0;
        for (i = 0; i < ns; i++) {
            if (usa_dc) e.dc_idx[i] = snapshot_huff(j, 0, e.td[i], &fallo);
            if (usa_ac && !fallo) e.ac_idx[i] = snapshot_huff(j, 1, e.ta[i], &fallo);
            if (fallo) return -1;
        }
    }
    e.inicio = inicio;
    e.fin = fin_de_escaneo(j, inicio);

    if (j->nescaneos >= MAXESCANEOS) return -1;
    if (j->nescaneos == j->capescaneos) {
        int nueva = j->capescaneos ? j->capescaneos * 2 : 8;
        Escaneo *p = a_realloc(j->escaneos, (size_t)nueva * sizeof(Escaneo));
        if (!p) return -1;
        j->escaneos = p;
        j->capescaneos = nueva;
    }
    j->escaneos[j->nescaneos++] = e;
    return 0;
}

static int analiza(Jpeg *j) {
    size_t pos;
    int vistos_sof = 0, vistos_sos = 0;

    if (j->n < 4 || j->datos[0] != 0xFF || j->datos[1] != 0xD8) return -1;
    pos = 2;
    while (pos + 1 < j->n) {
        size_t p;
        int m, l;
        const uint8_t *seg;
        size_t segn;

        if (j->datos[pos] != 0xFF) {
            pos++;
            continue;
        }
        p = pos;
        while (p < j->n && j->datos[p] == 0xFF) p++;
        if (p >= j->n) break;
        m = j->datos[p++];
        if (m == 0x00) {  // relleno suelto
            pos = p;
            continue;
        }
        if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) {
            pos = p;
            continue;
        }
        if (m == 0xD9) break;
        if (p + 1 >= j->n) break;
        l = (j->datos[p] << 8) | j->datos[p + 1];
        if (l < 2 || p + (size_t)l > j->n) break;
        seg = j->datos + p + 2;
        segn = (size_t)l - 2;

        switch (m) {
            case 0xDB:
                if (lee_dqt(j, seg, segn) != 0) return -1;
                break;
            case 0xC4:
                if (lee_dht(j, seg, segn) != 0) return -1;
                break;
            case 0xDD:
                if (segn < 2) return -1;
                j->dri = (seg[0] << 8) | seg[1];
                break;
            case 0xC0:
            case 0xC1:
            case 0xC2:
                if (vistos_sof) return -1;
                if (lee_sof(j, seg, segn, m == 0xC2) != 0) return -1;
                vistos_sof = 1;
                break;
            case 0xE0:
                if (segn >= 5 && memcmp(seg, "JFIF", 4) == 0) j->jfif = 1;
                break;
            case 0xEE:
                if (segn >= 12 && memcmp(seg, "Adobe", 5) == 0) {
                    j->adobe = 1;
                    j->transformacion = seg[11];
                }
                break;
            case 0xDA:
                if (!vistos_sof) return -1;
                if (lee_sos(j, seg, segn, p + (size_t)l) != 0) return -1;
                vistos_sos = 1;
                pos = j->escaneos[j->nescaneos - 1].fin;
                continue;
            default:
                break;
        }
        pos = p + (size_t)l;
    }
    return vistos_sof && vistos_sos ? 0 : -1;
}

// ------------------------------------------------------------------ geometría

static int calcula_geometria(Jpeg *j) {
    int c;
    j->hmax = 1;
    j->vmax = 1;
    for (c = 0; c < j->ncomp; c++) {
        if (j->comp[c].h > j->hmax) j->hmax = j->comp[c].h;
        if (j->comp[c].v > j->vmax) j->vmax = j->comp[c].v;
    }
    j->mcu_x = (j->ancho + 8 * j->hmax - 1) / (8 * j->hmax);
    j->mcu_y = (j->alto + 8 * j->vmax - 1) / (8 * j->vmax);
    for (c = 0; c < j->ncomp; c++) {
        Componente *co = &j->comp[c];
        co->ancho_muestras = (j->ancho * co->h + j->hmax - 1) / j->hmax;
        co->alto_muestras = (j->alto * co->v + j->vmax - 1) / j->vmax;
        co->bloques_x = j->mcu_x * co->h;
        co->bloques_y = j->mcu_y * co->v;
        co->ancho_banda = co->bloques_x * 8;
        co->banda_filas = co->v * 8;
    }
    return 0;
}

static void decide_color(Jpeg *j) {
    if (j->ncomp == 3) {
        j->directo_rgb = 0;
        if (j->adobe) {
            j->directo_rgb = j->transformacion == 0;
        } else if (j->ct_override == 0) {
            j->directo_rgb = 1;
        } else if (j->ct_override == 1) {
            j->directo_rgb = 0;
        } else if (j->comp[0].id == 'R' && j->comp[1].id == 'G' && j->comp[2].id == 'B') {
            j->directo_rgb = 1;
        }
    }
    j->ycck = j->ncomp == 4 && j->adobe && j->transformacion == 2;
}

// ------------------------------------------------------------------ arranque

static int inicia(Jpeg *j) {
    int c;
    if (j->iniciado) return j->fallo ? -1 : 0;
    j->iniciado = 1;

    for (c = 0; c < j->ncomp; c++) {
        Componente *co = &j->comp[c];
        size_t tam = (size_t)co->ancho_banda * (size_t)co->banda_filas;
        if (tam / (size_t)co->banda_filas != (size_t)co->ancho_banda) return j->fallo = -1;
        co->banda = a_malloc(tam);
        j->fila_up[c] = a_malloc((size_t)j->ancho);
        if (!co->banda || !j->fila_up[c]) return j->fallo = -1;
    }
    j->fila_rgb = a_malloc((size_t)j->ancho * 3);
    j->mx_e = a_malloc((size_t)MAXC * (size_t)j->ancho * sizeof(int));
    j->mx_e2 = a_malloc((size_t)MAXC * (size_t)j->ancho * sizeof(int));
    j->mx_f = a_malloc((size_t)MAXC * (size_t)j->ancho);
    if (!j->fila_rgb || !j->mx_e || !j->mx_e2 || !j->mx_f) return j->fallo = -1;

    for (c = 0; c < j->ncomp; c++) {
        Componente *co = &j->comp[c];
        int x;
        for (x = 0; x < j->ancho; x++) {
            int px = x * co->h;
            int e = px / j->hmax;
            int f = px % j->hmax;
            int e2 = e + 1 < co->ancho_muestras ? e + 1 : e;
            j->mx_e[(size_t)c * (size_t)j->ancho + x] = e;
            j->mx_e2[(size_t)c * (size_t)j->ancho + x] = e2;
            j->mx_f[(size_t)c * (size_t)j->ancho + x] = (uint8_t)f;
        }
    }

    if (j->modo_flujo) {
        j->bits.datos = j->datos;
        j->bits.pos = j->escaneos[0].inicio;
        j->bits.fin = j->escaneos[0].fin;
        j->bits.acc = 0;
        j->bits.nbits = 0;
        j->bits.marcador = 0;
        j->reinicios = j->dri;
    } else {
        size_t total_coef = 0;
        for (c = 0; c < j->ncomp; c++) {
            Componente *co = &j->comp[c];
            size_t bloques = (size_t)co->bloques_x * (size_t)co->bloques_y;
            size_t bytes;
            if (bloques > SIZE_MAX / 64 / sizeof(int16_t)) return j->fallo = -1;
            bytes = bloques * 64 * sizeof(int16_t);
            if (bytes > JPEG_MAX_COEF_BYTES || total_coef > JPEG_MAX_COEF_BYTES - bytes)
                return j->fallo = -1;
            total_coef += bytes;
        }
        for (c = 0; c < j->ncomp; c++) {
            Componente *co = &j->comp[c];
            size_t bloques = (size_t)co->bloques_x * (size_t)co->bloques_y;
            co->coef = a_calloc(bloques * 64, sizeof(int16_t));
            if (!co->coef) return j->fallo = -1;
        }
        for (c = 0; c < j->nescaneos; c++) decodifica_escaneo(j, &j->escaneos[c]);
    }
    return 0;
}

// ------------------------------------------------------------------ API pública

Jpeg *jpeg_abrir(const uint8_t *datos, size_t n) {
    Jpeg *j;
    if (!datos || n < 4) return NULL;
    j = a_calloc(1, sizeof *j);
    if (!j) return NULL;
    j->datos = datos;
    j->n = n;
    j->transformacion = -1;
    j->ct_override = -1;
    j->banda_actual = -1;
    for (int i = 0; i < MAXHT; i++) {
        j->dc_idx[i] = -1;
        j->ac_idx[i] = -1;
    }
    if (analiza(j) != 0 || calcula_geometria(j) != 0) {
        jpeg_libre(j);
        return NULL;
    }
    decide_color(j);
    j->modo_flujo = !j->progresivo && j->nescaneos == 1 && j->escaneos[0].ncomp == j->ncomp;
    return j;
}

void jpeg_color_transform(Jpeg *j, int ct) {
    if (!j || j->iniciado) return;
    j->ct_override = (ct == 0 || ct == 1) ? ct : -1;
    decide_color(j);
}

int jpeg_ancho(const Jpeg *j) {
    return j ? j->ancho : 0;
}

int jpeg_alto(const Jpeg *j) {
    return j ? j->alto : 0;
}

int jpeg_componentes(const Jpeg *j) {
    return j ? j->ncomp : 0;
}

static int jpeg_filas_modo(Jpeg *j, int y0, int y1, uint8_t *dst, int cmyk_crudo) {
    int y;
    size_t paso;
    if (!j || y0 < 0 || y0 > y1 || y1 > j->alto) return -1;
    if (cmyk_crudo && j->ncomp != 4) return -1;
    if (y1 > y0 && !dst) return -1;
    if (inicia(j) != 0) return -1;
    if (y0 < j->fila_actual) return -1;

    while (j->fila_actual < y0) {
        if (!j->modo_flujo) {  // con coeficientes se puede saltar de golpe
            j->fila_actual = y0;
            break;
        }
        if (asegura_fila(j, j->fila_actual) != 0) return -1;
        j->fila_actual++;
    }
    paso = (size_t)j->ancho * (cmyk_crudo ? 4u : 3u);
    for (y = y0; y < y1; y++) {
        if (asegura_fila(j, y) != 0) return -1;
        fila_salida(j, y, dst + (size_t)(y - y0) * paso, cmyk_crudo);
        j->fila_actual = y + 1;
    }
    return y1 - y0;
}

int jpeg_filas(Jpeg *j, int y0, int y1, uint8_t *rgb) {
    return jpeg_filas_modo(j, y0, y1, rgb, 0);
}

int jpeg_filas_cmyk(Jpeg *j, int y0, int y1, uint8_t *cmyk) {
    return jpeg_filas_modo(j, y0, y1, cmyk, 1);
}

int jpeg_consumir(Jpeg *j, JpegConsumo consumo, void *contexto) {
    int y, total = 0;
    if (!j || !consumo) return -1;
    if (inicia(j) != 0) return -1;
    for (y = j->fila_actual; y < j->alto; y++) {
        if (asegura_fila(j, y) != 0) return -1;
        fila_salida(j, y, j->fila_rgb, 0);
        j->fila_actual = y + 1;
        total++;
        if (consumo(contexto, y, j->fila_rgb)) break;
    }
    return total;
}

int jpeg_decodificar(Jpeg *j, uint8_t **rgb, int *ancho, int *alto) {
    size_t tam;
    uint8_t *buf;
    if (!j || !rgb || !ancho || !alto) return -1;
    if (inicia(j) != 0) return -1;
    if (j->fila_actual != 0) return -1;
    if ((size_t)j->alto > SIZE_MAX / 3 / (size_t)j->ancho) return -1;
    tam = (size_t)j->ancho * (size_t)j->alto * 3;
    buf = a_malloc(tam);
    if (!buf) return -1;
    if (jpeg_filas(j, 0, j->alto, buf) != j->alto) {
        free(buf);
        return -1;
    }
    *rgb = buf;
    *ancho = j->ancho;
    *alto = j->alto;
    return 0;
}

void jpeg_libre(Jpeg *j) {
    int c;
    if (!j) return;
    for (c = 0; c < MAXC; c++) {
        free(j->comp[c].banda);
        free(j->comp[c].coef);
        free(j->fila_up[c]);
    }
    free(j->mx_e);
    free(j->mx_e2);
    free(j->mx_f);
    free(j->fila_rgb);
    free(j->tablas);
    free(j->escaneos);
    free(j);
}
