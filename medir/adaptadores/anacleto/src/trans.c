// Implementación de trans.h: composición con transparencia.
//
// El camino caliente es el modo Normal: enteros de 8 bits sin ramas por píxel,
// con NEON en AArch64. Los demás modos usan tablas de 256x256 (B(Cb, Cs) por
// canal) y, los cuatro de color, la aritmética de tono, saturación y luminancia
// de la especificación.
#if !defined(__APPLE__) && !defined(_POSIX_C_SOURCE)
#define _POSIX_C_SOURCE 200809L
#endif

#include "trans.h"
#include "hilos.h"

#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ARM_NEON) && defined(__aarch64__) && !defined(TRANS_SIN_NEON)
#include <arm_neon.h>
#define TRANS_NEON 1
#else
#define TRANS_NEON 0
#endif

// Interruptor de la ruta NEON, solo para las pruebas.
#if TRANS_NEON
static int neon_activo = 1;
#define NEON_ACTIVO() (neon_activo != 0)
#else
#define NEON_ACTIVO() 0
#endif

#ifdef ANACLETO_PRUEBAS
void trans_ruta_neon(int activo) {
#if TRANS_NEON
    neon_activo = activo ? 1 : 0;
#else
    (void)activo;
#endif
}
#endif

// ------------------------------------------------------------------ divisiones

// x/255 redondeado al entero más cercano, exacto para 0 <= x <= 65535.
static inline unsigned div255(unsigned x) {
    return (x + 128u + ((x + 128u) >> 8)) >> 8;
}

// a*b*c/255 redondeado, exacto para factores de 8 bits.
static inline unsigned mul255_3(unsigned a, unsigned b, unsigned c) {
    return (a * b * c + 127u) / 255u;
}

// ------------------------------------------------------------------ modos de fusión

// B(Cb, Cs) de la tabla 136 de la especificación, para un canal. Los modos de
// color (no separables) devuelven Cs: los resuelve fusion_color.
static float fusion_canal(ModoFusion modo, float cb, float cs) {
    switch (modo) {
        case TRANS_NORMAL:
            return cs;
        case TRANS_MULTIPLICAR:
            return cb * cs;
        case TRANS_TRAMA:
            return cb + cs - cb * cs;
        case TRANS_SUPERPONER:
            return fusion_canal(TRANS_LUZ_INTENSA, cs, cb);
        case TRANS_OSCURECER:
            return fminf(cb, cs);
        case TRANS_ACLARAR:
            return fmaxf(cb, cs);
        case TRANS_SOBREEXPOSICION:
            if (cb <= 0.f) return 0.f;
            if (cs >= 1.f) return 1.f;
            return fminf(1.f, cb / (1.f - cs));
        case TRANS_SUBEXPOSICION:
            if (cb >= 1.f) return 1.f;
            if (cs <= 0.f) return 0.f;
            return 1.f - fminf(1.f, (1.f - cb) / cs);
        case TRANS_LUZ_INTENSA:
            if (cs <= 0.5f) return fusion_canal(TRANS_MULTIPLICAR, cb, 2.f * cs);
            return fusion_canal(TRANS_TRAMA, cb, 2.f * cs - 1.f);
        case TRANS_LUZ_SUAVE: {
            if (cs <= 0.5f) return cb - (1.f - 2.f * cs) * cb * (1.f - cb);
            float d = cb <= 0.25f ? ((16.f * cb - 12.f) * cb + 4.f) * cb : sqrtf(cb);
            return cb + (2.f * cs - 1.f) * (d - cb);
        }
        case TRANS_DIFERENCIA:
            return fabsf(cb - cs);
        case TRANS_EXCLUSION:
            return cb + cs - 2.f * cb * cs;
        default:
            return cs;
    }
}

// Luminancia de un color sin premultiplicar: 0.3 R + 0.59 G + 0.11 B.
static inline float luminancia_color(const float c[3]) {
    return 0.3f * c[0] + 0.59f * c[1] + 0.11f * c[2];
}

static inline float saturacion_color(const float c[3]) {
    float maximo = fmaxf(c[0], fmaxf(c[1], c[2]));
    float minimo = fminf(c[0], fminf(c[1], c[2]));
    return maximo - minimo;
}

// ClipColor: devuelve el color al cubo 0..1 conservando su luminancia.
static void recorta_color(float c[3]) {
    float l = luminancia_color(c);
    float n = fminf(c[0], fminf(c[1], c[2]));
    float x = fmaxf(c[0], fmaxf(c[1], c[2]));
    if (n < 0.f && l > n) {
        for (int i = 0; i < 3; i++) {
            c[i] = l + (c[i] - l) * l / (l - n);
        }
    }
    if (x > 1.f && x > l) {
        for (int i = 0; i < 3; i++) {
            c[i] = l + (c[i] - l) * (1.f - l) / (x - l);
        }
    }
}

// SetLum: cambia la luminancia del color y lo devuelve al cubo.
static void pon_luminancia(float c[3], float l) {
    float d = l - luminancia_color(c);
    for (int i = 0; i < 3; i++) {
        c[i] += d;
    }
    recorta_color(c);
}

// SetSat: cambia la saturación conservando la proporción entre los canales.
static void pon_saturacion(float c[3], float s) {
    int mn = 0, md = 1, mx = 2;
    if (c[0] <= c[1] && c[0] <= c[2]) {
        mn = 0;
        md = c[1] <= c[2] ? 1 : 2;
        mx = c[1] <= c[2] ? 2 : 1;
    } else if (c[1] <= c[0] && c[1] <= c[2]) {
        mn = 1;
        md = c[0] <= c[2] ? 0 : 2;
        mx = c[0] <= c[2] ? 2 : 0;
    } else {
        mn = 2;
        md = c[0] <= c[1] ? 0 : 1;
        mx = c[0] <= c[1] ? 1 : 0;
    }
    float minimo = c[mn];
    float maximo = c[mx];
    if (maximo > minimo) {
        c[md] = (c[md] - minimo) * s / (maximo - minimo);
        c[mx] = s;
    } else {
        c[md] = 0.f;
        c[mx] = 0.f;
    }
    c[mn] = 0.f;
}

// B(Cb, Cs) sobre los tres canales, incluidos los cuatro modos no separables.
static void fusion_color(ModoFusion modo, const float fondo[3], const float fuente[3],
                         float salida[3]) {
    if (modo < TRANS_TONO) {
        for (int i = 0; i < 3; i++) {
            salida[i] = fusion_canal(modo, fondo[i], fuente[i]);
        }
        return;
    }
    float t[3];
    switch (modo) {
        case TRANS_TONO:
            memcpy(t, fuente, sizeof t);
            pon_saturacion(t, saturacion_color(fondo));
            pon_luminancia(t, luminancia_color(fondo));
            break;
        case TRANS_SATURACION:
            memcpy(t, fondo, sizeof t);
            pon_saturacion(t, saturacion_color(fuente));
            pon_luminancia(t, luminancia_color(fondo));
            break;
        case TRANS_COLOR:
            memcpy(t, fuente, sizeof t);
            pon_luminancia(t, luminancia_color(fondo));
            break;
        case TRANS_LUMINOSIDAD:
            memcpy(t, fondo, sizeof t);
            pon_luminancia(t, luminancia_color(fuente));
            break;
        default:
            memcpy(t, fuente, sizeof t);
            break;
    }
    memcpy(salida, t, sizeof t);
}

void trans_fusion_color(ModoFusion modo, const float fondo[3], const float fuente[3],
                        float salida[3]) {
    if (fondo == NULL || fuente == NULL || salida == NULL) return;
    if ((unsigned)modo >= (unsigned)TRANS_MODO_N) modo = TRANS_NORMAL;
    fusion_color(modo, fondo, fuente, salida);
    for (int i = 0; i < 3; i++) {
        if (salida[i] < 0.f) salida[i] = 0.f;
        else if (salida[i] > 1.f) salida[i] = 1.f;
    }
}

// ------------------------------------------------------------------ tablas

// B(Cb, Cs) en 8 bits por modo separable, con el índice cb*256 + cs. Se
// calculan la primera vez que hacen falta.
static uint8_t lut_fusion[TRANS_TONO][256 * 256];

// 255/a en Q16, para desmultiplicar sin dividir por píxel.
static uint32_t reciproco[256];

// Relleno único de las tablas. pthread_once garantiza que lo hace una sola
// hebra y que las demás esperan dormidas, sin espera activa.
static void rellena_tablas(void) {
    for (unsigned a = 1; a < 256; a++) {
        reciproco[a] = (255u * 65536u + a / 2u) / a;
    }
    for (int m = 0; m < TRANS_TONO; m++) {
        uint8_t *tabla = lut_fusion[m];
        for (int cb = 0; cb < 256; cb++) {
            for (int cs = 0; cs < 256; cs++) {
                float v = fusion_canal((ModoFusion)m, (float)cb / 255.f,
                                       (float)cs / 255.f);
                if (v < 0.f) v = 0.f;
                else if (v > 1.f) v = 1.f;
                tabla[cb * 256 + cs] = (uint8_t)(v * 255.f + 0.5f);
            }
        }
    }
}

static pthread_once_t tablas_una = PTHREAD_ONCE_INIT;

static void prepara_tablas(void) {
    (void)pthread_once(&tablas_una, rellena_tablas);
}

// Color 0..255 de un píxel premultiplicado, deshecho el alfa.
static inline unsigned desmultiplica(unsigned c, unsigned a) {
    if (a == 0) return 0;
    if (c >= a) return 255;
    return (c * reciproco[a] + 32768u) >> 16;
}

// ------------------------------------------------------------------ modo Normal

// Una fila de bytes RGBA premultiplicados: d = s + d*(255 - alfa(s))/255.
static void normal_fila_escalar(uint8_t *d, const uint8_t *s, size_t bytes) {
    for (size_t i = 0; i < bytes; i += 4) {
        if ((s[i + 0] | s[i + 1] | s[i + 2] | s[i + 3]) == 0) continue;
        if (s[i + 3] == 255u) {
            memcpy(d + i, s + i, 4);
            continue;
        }
        unsigned inv = 255u - s[i + 3];
        d[i + 0] = (uint8_t)(s[i + 0] + div255(d[i + 0] * inv));
        d[i + 1] = (uint8_t)(s[i + 1] + div255(d[i + 1] * inv));
        d[i + 2] = (uint8_t)(s[i + 2] + div255(d[i + 2] * inv));
        d[i + 3] = (uint8_t)(s[i + 3] + div255(d[i + 3] * inv));
    }
}

#if TRANS_NEON
// Cuatro píxeles por vuelta: el alfa de cada píxel se reparte a sus cuatro
// canales y la división por 255 se hace con el truco exacto de sumar el byte
// alto.
static void normal_fila_neon(uint8_t *d, const uint8_t *s, size_t bytes) {
    static const uint8_t indices[16] = {3, 3, 3, 3, 7, 7, 7, 7,
                                       11, 11, 11, 11, 15, 15, 15, 15};
    uint8x16_t tabla = vld1q_u8(indices);
    uint8x16_t todo255 = vdupq_n_u8(255);
    uint16x8_t c128 = vdupq_n_u16(128);
    size_t i = 0;
    for (; i + 16 <= bytes; i += 16) {
        uint8x16_t fondo = vld1q_u8(d + i);
        uint8x16_t fuente = vld1q_u8(s + i);
        uint8x16_t alfa = vqtbl1q_u8(fuente, tabla);
        uint8x16_t inv = vsubq_u8(todo255, alfa);
        uint16x8_t bajo = vmull_u8(vget_low_u8(fondo), vget_low_u8(inv));
        uint16x8_t alto = vmull_u8(vget_high_u8(fondo), vget_high_u8(inv));
        bajo = vaddq_u16(bajo, c128);
        alto = vaddq_u16(alto, c128);
        bajo = vaddq_u16(bajo, vshrq_n_u16(bajo, 8));
        alto = vaddq_u16(alto, vshrq_n_u16(alto, 8));
        uint8x16_t producto = vcombine_u8(vshrn_n_u16(bajo, 8), vshrn_n_u16(alto, 8));
        vst1q_u8(d + i, vaddq_u8(fuente, producto));
    }
    if (i < bytes) normal_fila_escalar(d + i, s + i, bytes - i);
}
#endif

static void normal_fila(uint8_t *d, const uint8_t *s, size_t bytes) {
#if TRANS_NEON
    if (NEON_ACTIVO()) {
        normal_fila_neon(d, s, bytes);
        return;
    }
#endif
    normal_fila_escalar(d, s, bytes);
}

// Lo mismo en coma flotante, sobre n floats (múltiplo de 4).
static void normal_fila_f_escalar(float *d, const float *s, size_t n) {
    for (size_t i = 0; i < n; i += 4) {
        float inv = 1.f - s[i + 3];
        d[i + 0] = s[i + 0] + d[i + 0] * inv;
        d[i + 1] = s[i + 1] + d[i + 1] * inv;
        d[i + 2] = s[i + 2] + d[i + 2] * inv;
        d[i + 3] = s[i + 3] + d[i + 3] * inv;
    }
}

#if TRANS_NEON
static void normal_fila_f_neon(float *d, const float *s, size_t n) {
    float32x4_t uno = vdupq_n_f32(1.f);
    size_t i = 0;
    for (; i + 16 <= n; i += 16) {
        float32x4x4_t fuente = vld4q_f32(s + i);
        float32x4x4_t fondo = vld4q_f32(d + i);
        float32x4_t inv = vsubq_f32(uno, fuente.val[3]);
        fondo.val[0] = vmlaq_f32(fuente.val[0], fondo.val[0], inv);
        fondo.val[1] = vmlaq_f32(fuente.val[1], fondo.val[1], inv);
        fondo.val[2] = vmlaq_f32(fuente.val[2], fondo.val[2], inv);
        fondo.val[3] = vmlaq_f32(fuente.val[3], fondo.val[3], inv);
        vst4q_f32(d + i, fondo);
    }
    if (i < n) normal_fila_f_escalar(d + i, s + i, n - i);
}
#endif

static void normal_fila_f(float *d, const float *s, size_t n) {
#if TRANS_NEON
    if (NEON_ACTIVO()) {
        normal_fila_f_neon(d, s, n);
        return;
    }
#endif
    normal_fila_f_escalar(d, s, n);
}

// ------------------------------------------------------------------ temporales

// Scratch por hilo de las filas temporales: crece cuando hace falta y no se
// libera hasta que termina el hilo, así que no hay malloc/free por mezcla.
static _Thread_local uint8_t *temporal_8;
static _Thread_local size_t temporal_8_tam;
static _Thread_local float *temporal_f;
static _Thread_local size_t temporal_f_tam;

static uint8_t *pide_temporal_8(size_t bytes) {
    if (bytes > temporal_8_tam) {
        uint8_t *nuevo = a_realloc(temporal_8, bytes);
        if (nuevo == NULL) return NULL;
        temporal_8 = nuevo;
        temporal_8_tam = bytes;
    }
    return temporal_8;
}

static float *pide_temporal_f(size_t celdas) {
    size_t bytes = celdas * sizeof(float);
    if (bytes > temporal_f_tam) {
        float *nuevo = a_realloc(temporal_f, bytes);
        if (nuevo == NULL) return NULL;
        temporal_f = nuevo;
        temporal_f_tam = bytes;
    }
    return temporal_f;
}

// ------------------------------------------------------------------ 8 bits

// Multiplica una fila premultiplicada por k (0..255) y por la máscara, si hay.
static void escala_fila_8(uint8_t *d, const uint8_t *s, int ancho, unsigned k,
                          const uint8_t *m) {
    if (k == 255 && m == NULL) {
        memcpy(d, s, (size_t)ancho * 4);
        return;
    }
    for (int x = 0; x < ancho; x++) {
        unsigned f = m ? div255(k * m[x]) : k;
        size_t i = (size_t)x * 4;
        d[i + 0] = (uint8_t)div255(s[i + 0] * f);
        d[i + 1] = (uint8_t)div255(s[i + 1] * f);
        d[i + 2] = (uint8_t)div255(s[i + 2] * f);
        d[i + 3] = (uint8_t)div255(s[i + 3] * f);
    }
}

// Funde una fila con un modo no Normal. La opacidad y la máscara se aplican a
// la fuente dentro del mismo bucle (escala + mezcla), sin lienzo temporal: se
// ahorra escribir la fila escalada y volver a leerla.
static void mezcla_fila_8(uint8_t *d, const uint8_t *s, int ancho, unsigned k,
                          const uint8_t *m, ModoFusion modo) {
    int separable = modo < TRANS_TONO;
    const uint8_t *tabla = separable ? lut_fusion[modo] : NULL;
    for (int x = 0; x < ancho; x++) {
        if ((s[0] | s[1] | s[2] | s[3]) == 0) {
            d += 4;
            s += 4;
            continue;
        }
        unsigned f = m ? div255(k * m[x]) : k;
        if (f == 0u) {
            d += 4;
            s += 4;
            continue;
        }
        unsigned ss[4];
        if (f == 255) {
            ss[0] = s[0];
            ss[1] = s[1];
            ss[2] = s[2];
            ss[3] = s[3];
        } else {
            for (int c = 0; c < 4; c++) ss[c] = div255(s[c] * f);
        }
        unsigned ab = d[3];
        unsigned as = ss[3];
        if ((ss[0] | ss[1] | ss[2] | as) == 0u) {
            d += 4;
            s += 4;
            continue;
        }
        if ((d[0] | d[1] | d[2] | ab) == 0u) {
            d[0] = (uint8_t)ss[0];
            d[1] = (uint8_t)ss[1];
            d[2] = (uint8_t)ss[2];
            d[3] = (uint8_t)as;
            d += 4;
            s += 4;
            continue;
        }
        unsigned iab = 255u - ab;
        unsigned ias = 255u - as;
        unsigned cr[3];
        if (separable) {
            for (int c = 0; c < 3; c++) {
                unsigned cb = desmultiplica(d[c], ab);
                unsigned cs = desmultiplica(ss[c], as);
                unsigned b = tabla[cb * 256 + cs];
                cr[c] = div255(ss[c] * iab + d[c] * ias + mul255_3(as, ab, b));
            }
        } else {
            float fb[3], fs[3], sal[3];
            for (int c = 0; c < 3; c++) {
                fb[c] = (float)desmultiplica(d[c], ab) * (1.f / 255.f);
                fs[c] = (float)desmultiplica(ss[c], as) * (1.f / 255.f);
            }
            fusion_color(modo, fb, fs, sal);
            for (int c = 0; c < 3; c++) {
                float v = sal[c];
                if (v < 0.f) v = 0.f;
                else if (v > 1.f) v = 1.f;
                unsigned b = (unsigned)(v * 255.f + 0.5f);
                cr[c] = div255(ss[c] * iab + d[c] * ias + mul255_3(as, ab, b));
            }
        }
        d[0] = (uint8_t)cr[0];
        d[1] = (uint8_t)cr[1];
        d[2] = (uint8_t)cr[2];
        d[3] = (uint8_t)(as + div255(ab * ias));
        d += 4;
        s += 4;
    }
}

// Una fila con el modo elegido. En Normal hace falta la fuente escalada aparte
// (tmp); en los demás modos la escala va dentro de mezcla_fila_8.
static void procesa_fila_8(uint8_t *d, const uint8_t *s, int ancho, unsigned k,
                           const uint8_t *m, ModoFusion modo, uint8_t *tmp) {
    if (modo != TRANS_NORMAL) {
        mezcla_fila_8(d, s, ancho, k, m, modo);
        return;
    }
    if (tmp != NULL) {
        escala_fila_8(tmp, s, ancho, k, m);
        s = tmp;
    }
    normal_fila(d, s, (size_t)ancho * 4);
}

// ------------------------------------------------------------------ lienzos

int lienzo_valido(const LienzoTrans *l) {
    return l != NULL && l->datos != NULL && l->ancho > 0 && l->alto > 0 &&
           l->zancada >= (ptrdiff_t)l->ancho * 4;
}

int lienzo_inicia(LienzoTrans *l, int ancho, int alto) {
    if (l == NULL) return 0;
    memset(l, 0, sizeof *l);
    if (ancho <= 0 || alto <= 0) return 0;
    size_t zancada = (size_t)ancho * 4;
    if ((size_t)alto > SIZE_MAX / zancada) return 0;
    uint8_t *datos = a_calloc(zancada * (size_t)alto, 1);
    if (datos == NULL) return 0;
    l->ancho = ancho;
    l->alto = alto;
    l->zancada = (ptrdiff_t)zancada;
    l->datos = datos;
    return 1;
}

void lienzo_libera(LienzoTrans *l) {
    if (l == NULL) return;
    free(l->datos);
    memset(l, 0, sizeof *l);
}

void lienzo_limpia(LienzoTrans *l) {
    if (!lienzo_valido(l)) return;
    memset(l->datos, 0, (size_t)l->zancada * (size_t)l->alto);
}

int lienzof_valido(const LienzoF *l) {
    return l != NULL && l->datos != NULL && l->ancho > 0 && l->alto > 0 &&
           l->zancada >= (ptrdiff_t)l->ancho * 4;
}

int lienzof_inicia(LienzoF *l, int ancho, int alto) {
    if (l == NULL) return 0;
    memset(l, 0, sizeof *l);
    if (ancho <= 0 || alto <= 0) return 0;
    size_t zancada = (size_t)ancho * 4;
    if ((size_t)alto > SIZE_MAX / zancada) return 0;
    size_t celdas = zancada * (size_t)alto;
    if (celdas > SIZE_MAX / sizeof(float)) return 0;
    float *datos = a_calloc(celdas, sizeof(float));
    if (datos == NULL) return 0;
    l->ancho = ancho;
    l->alto = alto;
    l->zancada = (ptrdiff_t)zancada;
    l->datos = datos;
    return 1;
}

void lienzof_libera(LienzoF *l) {
    if (l == NULL) return;
    free(l->datos);
    memset(l, 0, sizeof *l);
}

void lienzof_limpia(LienzoF *l) {
    if (!lienzof_valido(l)) return;
    memset(l->datos, 0, (size_t)l->zancada * (size_t)l->alto * sizeof(float));
}

// ------------------------------------------------------------------ conversiones

// 8 bits -> float de la zona común, en escalar.
static void lienzo_a_f_escalar(const LienzoTrans *origen, LienzoF *destino, int ancho,
                              int alto) {
    for (int y = 0; y < alto; y++) {
        const uint8_t *f = origen->datos + (ptrdiff_t)y * origen->zancada;
        float *g = destino->datos + (ptrdiff_t)y * destino->zancada;
        for (int i = 0; i < ancho * 4; i++) {
            g[i] = (float)f[i] * (1.f / 255.f);
        }
    }
}

#if TRANS_NEON
// Dieciséis bytes por vuelta: se ensanchan a 32 bits y se convierten a float.
static void lienzo_a_f_neon(const LienzoTrans *origen, LienzoF *destino, int ancho,
                           int alto) {
    const float32x4_t escala = vdupq_n_f32(1.f / 255.f);
    for (int y = 0; y < alto; y++) {
        const uint8_t *f = origen->datos + (ptrdiff_t)y * origen->zancada;
        float *g = destino->datos + (ptrdiff_t)y * destino->zancada;
        int n = ancho * 4;
        int i = 0;
        for (; i + 16 <= n; i += 16) {
            uint8x16_t v = vld1q_u8(f + i);
            uint16x8_t bajo = vmovl_u8(vget_low_u8(v));
            uint16x8_t alto = vmovl_u8(vget_high_u8(v));
            uint32x4_t b0 = vmovl_u16(vget_low_u16(bajo));
            uint32x4_t b1 = vmovl_u16(vget_high_u16(bajo));
            uint32x4_t a0 = vmovl_u16(vget_low_u16(alto));
            uint32x4_t a1 = vmovl_u16(vget_high_u16(alto));
            vst1q_f32(g + i, vmulq_f32(vcvtq_f32_u32(b0), escala));
            vst1q_f32(g + i + 4, vmulq_f32(vcvtq_f32_u32(b1), escala));
            vst1q_f32(g + i + 8, vmulq_f32(vcvtq_f32_u32(a0), escala));
            vst1q_f32(g + i + 12, vmulq_f32(vcvtq_f32_u32(a1), escala));
        }
        for (; i < n; i++) g[i] = (float)f[i] * (1.f / 255.f);
    }
}
#endif

void lienzo_a_f(const LienzoTrans *origen, LienzoF *destino) {
    if (!lienzo_valido(origen) || !lienzof_valido(destino)) return;
    int ancho = origen->ancho < destino->ancho ? origen->ancho : destino->ancho;
    int alto = origen->alto < destino->alto ? origen->alto : destino->alto;
#if TRANS_NEON
    if (NEON_ACTIVO()) {
        lienzo_a_f_neon(origen, destino, ancho, alto);
        return;
    }
#endif
    lienzo_a_f_escalar(origen, destino, ancho, alto);
}

// float -> 8 bits de la zona común, en escalar: recorta a 0..1 y redondea.
static void lienzof_a_8_escalar(const LienzoF *origen, LienzoTrans *destino, int ancho,
                               int alto) {
    for (int y = 0; y < alto; y++) {
        const float *g = origen->datos + (ptrdiff_t)y * origen->zancada;
        uint8_t *f = destino->datos + (ptrdiff_t)y * destino->zancada;
        for (int i = 0; i < ancho * 4; i++) {
            float v = g[i];
            if (v < 0.f) v = 0.f;
            else if (v > 1.f) v = 1.f;
            f[i] = (uint8_t)(v * 255.f + 0.5f);
        }
    }
}

#if TRANS_NEON
// Dieciséis floats por vuelta: recorte, escala, redondeo y estrechado.
static void lienzof_a_8_neon(const LienzoF *origen, LienzoTrans *destino, int ancho,
                            int alto) {
    const float32x4_t cero = vdupq_n_f32(0.f);
    const float32x4_t uno = vdupq_n_f32(1.f);
    const float32x4_t k255 = vdupq_n_f32(255.f);
    const float32x4_t medio = vdupq_n_f32(0.5f);
    for (int y = 0; y < alto; y++) {
        const float *g = origen->datos + (ptrdiff_t)y * origen->zancada;
        uint8_t *f = destino->datos + (ptrdiff_t)y * destino->zancada;
        int n = ancho * 4;
        int i = 0;
        for (; i + 16 <= n; i += 16) {
            float32x4_t v0 = vld1q_f32(g + i);
            float32x4_t v1 = vld1q_f32(g + i + 4);
            float32x4_t v2 = vld1q_f32(g + i + 8);
            float32x4_t v3 = vld1q_f32(g + i + 12);
            v0 = vminq_f32(vmaxq_f32(v0, cero), uno);
            v1 = vminq_f32(vmaxq_f32(v1, cero), uno);
            v2 = vminq_f32(vmaxq_f32(v2, cero), uno);
            v3 = vminq_f32(vmaxq_f32(v3, cero), uno);
            v0 = vaddq_f32(vmulq_f32(v0, k255), medio);
            v1 = vaddq_f32(vmulq_f32(v1, k255), medio);
            v2 = vaddq_f32(vmulq_f32(v2, k255), medio);
            v3 = vaddq_f32(vmulq_f32(v3, k255), medio);
            uint16x8_t p01 = vcombine_u16(vmovn_u32(vcvtq_u32_f32(v0)),
                                         vmovn_u32(vcvtq_u32_f32(v1)));
            uint16x8_t p23 = vcombine_u16(vmovn_u32(vcvtq_u32_f32(v2)),
                                         vmovn_u32(vcvtq_u32_f32(v3)));
            vst1q_u8(f + i, vcombine_u8(vmovn_u16(p01), vmovn_u16(p23)));
        }
        for (; i < n; i++) {
            float v = g[i];
            if (v < 0.f) v = 0.f;
            else if (v > 1.f) v = 1.f;
            f[i] = (uint8_t)(v * 255.f + 0.5f);
        }
    }
}
#endif

void lienzof_a_8(const LienzoF *origen, LienzoTrans *destino) {
    if (!lienzof_valido(origen) || !lienzo_valido(destino)) return;
    int ancho = origen->ancho < destino->ancho ? origen->ancho : destino->ancho;
    int alto = origen->alto < destino->alto ? origen->alto : destino->alto;
#if TRANS_NEON
    if (NEON_ACTIVO()) {
        lienzof_a_8_neon(origen, destino, ancho, alto);
        return;
    }
#endif
    lienzof_a_8_escalar(origen, destino, ancho, alto);
}

// ------------------------------------------------------------------ opacidad y máscaras

uint8_t trans_luminancia(uint8_t r, uint8_t g, uint8_t b) {
    // Pesos de la especificación (0.3, 0.59 y 0.11) sobre 255:
    // 77 + 150 + 28 = 255, así un gris se queda igual.
    return (uint8_t)(((unsigned)r * 77u + (unsigned)g * 150u + (unsigned)b * 28u +
                      127u) / 255u);
}

void trans_opacidad(LienzoTrans *l, float alfa) {
    if (!lienzo_valido(l)) return;
    if (alfa >= 1.f) return;
    if (!(alfa > 0.f)) {
        lienzo_limpia(l);
        return;
    }
    unsigned k = (unsigned)(alfa * 255.f + 0.5f);
    if (k == 0) {
        lienzo_limpia(l);
        return;
    }
    for (int y = 0; y < l->alto; y++) {
        uint8_t *f = l->datos + (ptrdiff_t)y * l->zancada;
        for (int i = 0; i < l->ancho * 4; i++) {
            f[i] = (uint8_t)div255(f[i] * k);
        }
    }
}

void trans_mascara_suave(LienzoTrans *l, const MascaraSuave *m) {
    if (!lienzo_valido(l)) return;
    if (m == NULL || m->datos == NULL) return;
    int ancho = l->ancho < m->ancho ? l->ancho : m->ancho;
    int alto = l->alto < m->alto ? l->alto : m->alto;
    for (int y = 0; y < l->alto; y++) {
        uint8_t *f = l->datos + (ptrdiff_t)y * l->zancada;
        if (y >= alto || ancho <= 0) {
            memset(f, 0, (size_t)l->ancho * 4);
            continue;
        }
        const uint8_t *mf = m->datos + (ptrdiff_t)y * m->zancada;
        for (int x = 0; x < ancho; x++) {
            unsigned k = mf[x];
            for (int c = 0; c < 4; c++) {
                f[x * 4 + c] = (uint8_t)div255(f[x * 4 + c] * k);
            }
        }
        memset(f + (size_t)ancho * 4, 0, (size_t)(l->ancho - ancho) * 4);
    }
}

MascaraSuave trans_mascara_de_lienzo(LienzoTrans *l, int ancho, int alto, int luminancia) {
    MascaraSuave m = {0, 0, 0, NULL};
    if (!lienzo_valido(l)) return m;
    if (ancho > l->ancho) ancho = l->ancho;
    if (alto > l->alto) alto = l->alto;
    if (ancho <= 0 || alto <= 0) return m;
    if (luminancia) {
        for (int y = 0; y < alto; y++) {
            uint8_t *f = l->datos + (ptrdiff_t)y * l->zancada;
            // El valor se escribe en el primer byte del píxel x, que ya se leyó:
            // x <= 4x, así que nunca pisa un píxel que falte por leer.
            for (int x = 0; x < ancho; x++) {
                const uint8_t *p = f + (size_t)x * 4;
                f[x] = trans_luminancia(p[0], p[1], p[2]);
            }
        }
    } else {
        for (int y = 0; y < alto; y++) {
            uint8_t *f = l->datos + (ptrdiff_t)y * l->zancada;
            // El valor se escribe en el primer byte del píxel x, que ya se leyó:
            // x <= 4x, así que nunca pisa un píxel que falte por leer.
            for (int x = 0; x < ancho; x++) {
                const uint8_t *p = f + (size_t)x * 4;
                f[x] = p[3];
            }
        }
    }
    m.ancho = ancho;
    m.alto = alto;
    m.zancada = l->zancada;
    m.datos = l->datos;
    return m;
}

// ------------------------------------------------------------------ ventanas

// Tramo [inicio, fin) de una fila que cubre la máscara, y puntero a su primer
// valor. Sin máscara, la fila entera y mascara = NULL.
static void tramo_mascara(const MascaraSuave *m, ptrdiff_t mx, ptrdiff_t my, int ancho,
                          int *inicio, int *fin, const uint8_t **mascara) {
    *inicio = 0;
    *fin = ancho;
    *mascara = NULL;
    if (m == NULL || m->datos == NULL) return;
    if (my < 0 || my >= m->alto) {
        *inicio = 0;
        *fin = 0;
        return;
    }
    ptrdiff_t i0 = 0;
    ptrdiff_t i1 = ancho;
    if (mx < 0) i0 = -mx;
    if (mx + ancho > m->ancho) i1 = (ptrdiff_t)m->ancho - mx;
    if (i0 >= i1 || i0 >= ancho) {
        *inicio = 0;
        *fin = 0;
        return;
    }
    *inicio = (int)i0;
    *fin = (int)i1;
    *mascara = m->datos + my * m->zancada + mx + i0;
}

// ------------------------------------------------------------------ composición 8 bits

typedef struct {
    LienzoTrans *destino;
    const LienzoTrans *fuente;
    const MascaraSuave *mascara;
    int x, y;
    int x0, y0, ancho_fila, alto_fila;
    unsigned k;
    ModoFusion modo;
    int necesita_tmp;
} TareaMezcla8;

static void mezcla8_franja(void *vctx, int idx, int partes) {
    TareaMezcla8 *t = vctx;
    Franja fr = franja_de(idx, partes, t->alto_fila);
    int r_ini = t->y0 + (int)fr.inicio;
    int r_fin = t->y0 + (int)fr.fin;
    if (r_ini >= r_fin) return;

    uint8_t stack_tmp[4096];
    uint8_t *tmp = NULL;
    if (t->necesita_tmp) {
        size_t bytes = (size_t)t->ancho_fila * 4u;
        tmp = (bytes <= sizeof stack_tmp) ? stack_tmp : a_malloc(bytes);
        if (!tmp) return;
    }

    for (int fy = r_ini; fy < r_fin; fy++) {
        uint8_t *df = t->destino->datos + (ptrdiff_t)fy * t->destino->zancada +
                      (ptrdiff_t)t->x0 * 4;
        const uint8_t *sf = t->fuente->datos + ((ptrdiff_t)fy - t->y) * t->fuente->zancada +
                            ((ptrdiff_t)t->x0 - t->x) * 4;
        int i0, i1;
        const uint8_t *mf;
        tramo_mascara(t->mascara, (ptrdiff_t)t->x0 - t->x, (ptrdiff_t)fy - t->y,
                      t->ancho_fila, &i0, &i1, &mf);
        if (i0 >= i1) continue;
        procesa_fila_8(df + (size_t)i0 * 4, sf + (size_t)i0 * 4, i1 - i0, t->k, mf,
                       t->modo, tmp);
    }
    if (tmp && tmp != stack_tmp) free(tmp);
}

void trans_mezcla(LienzoTrans *destino, const LienzoTrans *fuente, int x, int y,
                  ModoFusion modo, float alfa, const MascaraSuave *mascara) {
    if (!lienzo_valido(destino) || !lienzo_valido(fuente)) return;
    if ((unsigned)modo >= (unsigned)TRANS_MODO_N) modo = TRANS_NORMAL;
    if (!(alfa > 0.f)) return;
    if (alfa > 1.f) alfa = 1.f;

    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    long long x1ll = (long long)x + fuente->ancho;
    long long y1ll = (long long)y + fuente->alto;
    int x1 = x1ll > destino->ancho ? destino->ancho : (int)x1ll;
    int y1 = y1ll > destino->alto ? destino->alto : (int)y1ll;
    if (x0 >= x1 || y0 >= y1) return;

    if (modo != TRANS_NORMAL) prepara_tablas();

    unsigned k = (unsigned)(alfa * 255.f + 0.5f);
    if (k == 0) return;

    int ancho_fila = x1 - x0;
    int alto_fila = y1 - y0;
    int hay_mascara = mascara != NULL && mascara->datos != NULL;
    int necesita_tmp = (modo == TRANS_NORMAL && (k != 255 || hay_mascara));

    // Pool compartido persistente (sin crear ni destruir hilos por composición).
    int n_nucleos = hilos_nucleos_entorno(0);
    if ((int64_t)ancho_fila * (int64_t)alto_fila >= 524288 && alto_fila >= 64 &&
        n_nucleos >= 2) {
        int n_franjas = n_nucleos * 2;
        if (alto_fila / 16 < n_franjas) n_franjas = alto_fila / 16;
        if (n_franjas > 32) n_franjas = 32;
        if (n_franjas >= 2) {
            TareaMezcla8 tm = {destino, fuente, mascara, x, y, x0, y0,
                               ancho_fila, alto_fila, k, modo, necesita_tmp};
            pool_compartido_paralelo(mezcla8_franja, &tm, n_franjas);
            return;
        }
    }

    uint8_t *tmp = NULL;
    if (necesita_tmp) {
        tmp = pide_temporal_8((size_t)ancho_fila * 4);
        if (tmp == NULL) return;
    }

    for (int fy = y0; fy < y1; fy++) {
        uint8_t *df = destino->datos + (ptrdiff_t)fy * destino->zancada +
                      (ptrdiff_t)x0 * 4;
        const uint8_t *sf = fuente->datos + ((ptrdiff_t)fy - y) * fuente->zancada +
                            ((ptrdiff_t)x0 - x) * 4;
        int i0, i1;
        const uint8_t *mf;
        tramo_mascara(mascara, (ptrdiff_t)x0 - x, (ptrdiff_t)fy - y, ancho_fila,
                      &i0, &i1, &mf);
        if (i0 >= i1) continue;
        procesa_fila_8(df + (size_t)i0 * 4, sf + (size_t)i0 * 4, i1 - i0, k, mf,
                       modo, tmp);
    }
}

void trans_knockout_mezcla(LienzoTrans *destino, const LienzoTrans *fondo_inicial,
                           const LienzoTrans *elemento, const MascaraSuave *forma,
                           int x, int y, ModoFusion modo, float opacidad,
                           const MascaraSuave *mascara) {
    if (!lienzo_valido(destino) || !lienzo_valido(elemento)) return;
    if (fondo_inicial && !lienzo_valido(fondo_inicial)) return;
    if ((unsigned)modo >= (unsigned)TRANS_MODO_N) modo = TRANS_NORMAL;
    if (!(opacidad >= 0.f)) opacidad = 0.f;
    if (opacidad > 1.f) opacidad = 1.f;

    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    long long x1ll = (long long)x + elemento->ancho;
    long long y1ll = (long long)y + elemento->alto;
    int x1 = x1ll > destino->ancho ? destino->ancho : (int)x1ll;
    int y1 = y1ll > destino->alto ? destino->alto : (int)y1ll;
    if (fondo_inicial) {
        if (x1 > fondo_inicial->ancho) x1 = fondo_inicial->ancho;
        if (y1 > fondo_inicial->alto) y1 = fondo_inicial->alto;
    }
    if (x0 >= x1 || y0 >= y1) return;

    if (modo != TRANS_NORMAL) prepara_tablas();
    int separable = modo < TRANS_TONO;
    const uint8_t *tabla = (modo != TRANS_NORMAL && separable) ? lut_fusion[modo] : NULL;
    float q = opacidad;
    int ancho_fila = x1 - x0;

    for (int fy = y0; fy < y1; fy++) {
        uint8_t *df = destino->datos + (ptrdiff_t)fy * destino->zancada +
                      (ptrdiff_t)x0 * 4;
        const uint8_t *b0f = fondo_inicial
                                 ? fondo_inicial->datos +
                                       (ptrdiff_t)fy * fondo_inicial->zancada +
                                       (ptrdiff_t)x0 * 4
                                 : NULL;
        const uint8_t *sf = elemento->datos + ((ptrdiff_t)fy - y) * elemento->zancada +
                            ((ptrdiff_t)x0 - x) * 4;
        int i0, i1;
        const uint8_t *mf;
        tramo_mascara(mascara, (ptrdiff_t)x0 - x, (ptrdiff_t)fy - y, ancho_fila,
                      &i0, &i1, &mf);
        if (i0 >= i1) continue;
        const uint8_t *ff = NULL;
        if (forma && forma->datos) {
            ptrdiff_t my = (ptrdiff_t)fy - y;
            if (my < 0 || my >= forma->alto) continue;
            ptrdiff_t mx = (ptrdiff_t)x0 - x + i0;
            if (mx < 0 || mx + (i1 - i0) > forma->ancho) continue;
            ff = forma->datos + my * forma->zancada + mx;
        }
        uint8_t *d = df + (size_t)i0 * 4;
        const uint8_t *b0 = b0f ? b0f + (size_t)i0 * 4 : NULL;
        const uint8_t *s = sf + (size_t)i0 * 4;
        for (int i = 0; i < i1 - i0; i++, d += 4, s += 4) {
            unsigned fb = ff ? ff[i] : s[3];
            if (mf) fb = div255(fb * mf[i]);
            if (fb == 0u) {
                if (b0) b0 += 4;
                continue;
            }
            unsigned sa = s[3];
            float q_px = q;
            if (ff) {
                if (ff[i] > 0u) {
                    float r_sf = (float)sa / (float)ff[i];
                    if (r_sf > 1.f) r_sf = 1.f;
                    q_px = q * r_sf;
                } else {
                    q_px = 0.f;
                }
            }
            float iq_px = 1.f - q_px;
            float cs[3] = {0.f, 0.f, 0.f};
            if (sa > 0u) {
                float inv_sa = 1.f / (float)sa;
                cs[0] = (float)s[0] * inv_sa;
                cs[1] = (float)s[1] * inv_sa;
                cs[2] = (float)s[2] * inv_sa;
                for (int c = 0; c < 3; c++) {
                    if (cs[c] > 1.f) cs[c] = 1.f;
                }
            }
            float tpx[4];
            if (!b0 || b0[3] == 0u) {
                tpx[0] = cs[0] * q_px * 255.f;
                tpx[1] = cs[1] * q_px * 255.f;
                tpx[2] = cs[2] * q_px * 255.f;
                tpx[3] = q_px * 255.f;
            } else {
                float a0 = (float)b0[3] * (1.f / 255.f);
                float p0[3] = {(float)b0[0] * (1.f / 255.f),
                               (float)b0[1] * (1.f / 255.f),
                               (float)b0[2] * (1.f / 255.f)};
                float bcol[3];
                if (modo == TRANS_NORMAL) {
                    bcol[0] = cs[0];
                    bcol[1] = cs[1];
                    bcol[2] = cs[2];
                } else if (separable) {
                    for (int c = 0; c < 3; c++) {
                        unsigned cb = desmultiplica(b0[c], b0[3]);
                        unsigned csu = (unsigned)(cs[c] * 255.f + 0.5f);
                        bcol[c] = (float)tabla[cb * 256 + csu] * (1.f / 255.f);
                    }
                } else {
                    float cb[3];
                    for (int c = 0; c < 3; c++) {
                        cb[c] = (float)desmultiplica(b0[c], b0[3]) * (1.f / 255.f);
                    }
                    fusion_color(modo, cb, cs, bcol);
                    for (int c = 0; c < 3; c++) {
                        if (bcol[c] < 0.f) bcol[c] = 0.f;
                        else if (bcol[c] > 1.f) bcol[c] = 1.f;
                    }
                }
                for (int c = 0; c < 3; c++) {
                    float v = q_px * (1.f - a0) * cs[c] + p0[c] * iq_px + q_px * a0 * bcol[c];
                    tpx[c] = v * 255.f;
                }
                tpx[3] = (q_px + a0 * iq_px) * 255.f;
            }
            if (fb == 255u) {
                for (int c = 0; c < 4; c++) {
                    float v = tpx[c] + 0.5f;
                    d[c] = v < 0.f ? 0 : (v > 255.f ? 255 : (uint8_t)v);
                }
            } else {
                float f = (float)fb * (1.f / 255.f);
                float inv_f = 1.f - f;
                for (int c = 0; c < 4; c++) {
                    float v = inv_f * (float)d[c] + f * tpx[c] + 0.5f;
                    d[c] = v < 0.f ? 0 : (v > 255.f ? 255 : (uint8_t)v);
                }
            }
            if (b0) b0 += 4;
        }
    }
}

// ------------------------------------------------------------------ composición float

// Multiplica una fila premultiplicada por k (0..1) y por la máscara, si hay.
static void escala_fila_f(float *d, const float *s, int ancho, float k,
                          const uint8_t *m) {
    for (int x = 0; x < ancho; x++) {
        float f = m ? k * ((float)m[x] * (1.f / 255.f)) : k;
        size_t i = (size_t)x * 4;
        d[i + 0] = s[i + 0] * f;
        d[i + 1] = s[i + 1] * f;
        d[i + 2] = s[i + 2] * f;
        d[i + 3] = s[i + 3] * f;
    }
}

// Funde una fila en coma flotante con un modo no Normal. La opacidad y la
// máscara se aplican a la fuente dentro del mismo bucle (escala + mezcla), sin
// lienzo temporal.
static void mezcla_fila_f(float *d, const float *s, int ancho, float k,
                          const uint8_t *m, ModoFusion modo) {
    for (int x = 0; x < ancho; x++) {
        if (s[0] == 0.f && s[1] == 0.f && s[2] == 0.f && s[3] == 0.f) {
            d += 4;
            s += 4;
            continue;
        }
        float f = m ? k * ((float)m[x] * (1.f / 255.f)) : k;
        if (f == 0.f) {
            d += 4;
            s += 4;
            continue;
        }
        float ss[4];
        for (int c = 0; c < 4; c++) ss[c] = s[c] * f;
        float as = ss[3];
        float ab = d[3];
        if (as > 0.f) {
            if (ab == 0.f && d[0] == 0.f && d[1] == 0.f && d[2] == 0.f) {
                d[0] = ss[0];
                d[1] = ss[1];
                d[2] = ss[2];
                d[3] = as;
            } else {
                float cb[3], cs[3], b[3];
                for (int c = 0; c < 3; c++) {
                    cb[c] = ab > 0.f ? d[c] / ab : 0.f;
                    cs[c] = ss[c] / as;
                }
                fusion_color(modo, cb, cs, b);
                for (int c = 0; c < 3; c++) {
                    float v = b[c];
                    if (v < 0.f) v = 0.f;
                    else if (v > 1.f) v = 1.f;
                    d[c] = ss[c] * (1.f - ab) + d[c] * (1.f - as) + as * ab * v;
                }
                d[3] = as + ab * (1.f - as);
            }
        }
        d += 4;
        s += 4;
    }
}

// Una fila con el modo elegido. En Normal hace falta la fuente escalada aparte
// (tmp); en los demás modos la escala va dentro de mezcla_fila_f.
static void procesa_fila_f(float *d, const float *s, int ancho, float alfa,
                           const uint8_t *m, ModoFusion modo, float *tmp) {
    if (modo != TRANS_NORMAL) {
        mezcla_fila_f(d, s, ancho, alfa, m, modo);
        return;
    }
    if (tmp != NULL) {
        escala_fila_f(tmp, s, ancho, alfa, m);
        s = tmp;
    }
    normal_fila_f(d, s, (size_t)ancho * 4);
}

void trans_mezcla_f(LienzoF *destino, const LienzoF *fuente, int x, int y,
                    ModoFusion modo, float alfa, const MascaraSuave *mascara) {
    if (!lienzof_valido(destino) || !lienzof_valido(fuente)) return;
    if ((unsigned)modo >= (unsigned)TRANS_MODO_N) modo = TRANS_NORMAL;
    if (!(alfa > 0.f)) return;
    if (alfa > 1.f) alfa = 1.f;

    int x0 = x < 0 ? 0 : x;
    int y0 = y < 0 ? 0 : y;
    long long x1ll = (long long)x + fuente->ancho;
    long long y1ll = (long long)y + fuente->alto;
    int x1 = x1ll > destino->ancho ? destino->ancho : (int)x1ll;
    int y1 = y1ll > destino->alto ? destino->alto : (int)y1ll;
    if (x0 >= x1 || y0 >= y1) return;

    int ancho_fila = x1 - x0;
    int hay_mascara = mascara != NULL && mascara->datos != NULL;
    float *tmp = NULL;
    if (modo == TRANS_NORMAL && (alfa < 1.f || hay_mascara)) {
        tmp = pide_temporal_f((size_t)ancho_fila * 4);
        if (tmp == NULL) return;
    }

    for (int fy = y0; fy < y1; fy++) {
        float *df = destino->datos + (ptrdiff_t)fy * destino->zancada +
                    (ptrdiff_t)x0 * 4;
        const float *sf = fuente->datos + ((ptrdiff_t)fy - y) * fuente->zancada +
                          ((ptrdiff_t)x0 - x) * 4;
        int i0, i1;
        const uint8_t *mf;
        tramo_mascara(mascara, (ptrdiff_t)x0 - x, (ptrdiff_t)fy - y, ancho_fila,
                      &i0, &i1, &mf);
        if (i0 >= i1) continue;
        procesa_fila_f(df + (size_t)i0 * 4, sf + (size_t)i0 * 4, i1 - i0, alfa, mf,
                       modo, tmp);
    }
}

// ------------------------------------------------------------------ grupos

// Aparcado por hilo de los lienzos de grupo ya usados: al cerrar un grupo su
// lienzo vuelve aquí en vez de liberarse y el siguiente grupo del mismo tamaño
// lo recibe limpio con lienzo_limpia. Se acota para no retener memoria sin
// fin: como mucho APARCADOS_MAX lienzos y APARCADO_BYTES_MAX bytes por hilo,
// con desalojo de los más antiguos.
#define APARCADOS_MAX 8
#define APARCADO_BYTES_MAX ((size_t)64 << 20)

static _Thread_local LienzoTrans aparcados[APARCADOS_MAX];
static _Thread_local int aparcados_n;
static _Thread_local size_t aparcados_bytes;

// Lienzo transparente del tamaño pedido: del aparcado si lo hay, si no nuevo.
static LienzoTrans lienzo_toma(int ancho, int alto) {
    LienzoTrans l;
    memset(&l, 0, sizeof l);
    for (int i = 0; i < aparcados_n; i++) {
        if (aparcados[i].ancho != ancho || aparcados[i].alto != alto) continue;
        l = aparcados[i];
        aparcados_bytes -= (size_t)l.zancada * (size_t)l.alto;
        for (int j = i + 1; j < aparcados_n; j++) aparcados[j - 1] = aparcados[j];
        aparcados_n--;
        lienzo_limpia(&l);
        return l;
    }
    if (!lienzo_inicia(&l, ancho, alto)) memset(&l, 0, sizeof l);
    return l;
}

// Devuelve un lienzo a la lista libre del hilo (o lo libera si no cabe).
static void lienzo_aparca(LienzoTrans *l) {
    if (!lienzo_valido(l)) {
        lienzo_libera(l);
        return;
    }
    size_t bytes = (size_t)l->zancada * (size_t)l->alto;
    if (bytes > APARCADO_BYTES_MAX) {
        lienzo_libera(l);
        return;
    }
    for (int i = 0; i < aparcados_n; i++) {
        if (aparcados[i].ancho == l->ancho && aparcados[i].alto == l->alto) {
            lienzo_libera(l);  // ya hay uno de ese tamaño
            return;
        }
    }
    while (aparcados_n > 0 && (aparcados_n >= APARCADOS_MAX ||
                              aparcados_bytes + bytes > APARCADO_BYTES_MAX)) {
        aparcados_bytes -= (size_t)aparcados[0].zancada * (size_t)aparcados[0].alto;
        lienzo_libera(&aparcados[0]);
        for (int i = 1; i < aparcados_n; i++) aparcados[i - 1] = aparcados[i];
        aparcados_n--;
    }
    aparcados[aparcados_n++] = *l;
    aparcados_bytes += bytes;
    memset(l, 0, sizeof *l);
}

EntrePaso *trans_nuevo(int ancho, int alto, ModoFusion modo, float alfa) {
    if (ancho <= 0 || alto <= 0) return NULL;
    if ((unsigned)modo >= (unsigned)TRANS_MODO_N) modo = TRANS_NORMAL;
    if (!(alfa >= 0.f)) alfa = 0.f;
    if (alfa > 1.f) alfa = 1.f;
    EntrePaso *paso = a_calloc(1, sizeof *paso);
    if (paso == NULL) return NULL;
    paso->lienzo = lienzo_toma(ancho, alto);
    if (!lienzo_valido(&paso->lienzo)) {
        lienzo_libera(&paso->lienzo);
        free(paso);
        return NULL;
    }
    paso->modo = modo;
    paso->alfa = alfa;
    paso->aislado = 1;
    return paso;
}

void trans_pon_mascara(EntrePaso *paso, const MascaraSuave *mascara) {
    if (paso != NULL) paso->mascara = mascara;
}

void trans_componer(LienzoTrans *destino, const EntrePaso *paso, int x, int y) {
    if (paso == NULL) return;
    trans_mezcla(destino, &paso->lienzo, x, y, paso->modo, paso->alfa, paso->mascara);
}

void trans_componer_f(LienzoF *destino, const EntrePaso *paso, int x, int y) {
    if (paso == NULL || !lienzof_valido(destino) || !lienzo_valido(&paso->lienzo)) return;
    LienzoF tmp;
    if (!lienzof_inicia(&tmp, paso->lienzo.ancho, paso->lienzo.alto)) return;
    lienzo_a_f(&paso->lienzo, &tmp);
    trans_mezcla_f(destino, &tmp, x, y, paso->modo, paso->alfa, paso->mascara);
    lienzof_libera(&tmp);
}

void trans_cerrar(LienzoTrans *destino, EntrePaso *paso, int x, int y) {
    if (paso == NULL) return;
    trans_componer(destino, paso, x, y);
    trans_libre(paso);
}

void trans_libre(EntrePaso *paso) {
    if (paso == NULL) return;
    lienzo_aparca(&paso->lienzo);
    free(paso);
}

// ------------------------------------------------------------------ nombres

ModoFusion trans_modo_por_nombre(const char *nombre) {
    static const struct {
        const char *nombre;
        ModoFusion modo;
    } tabla[] = {
        {"Normal", TRANS_NORMAL},           {"Compatible", TRANS_NORMAL},
        {"Multiply", TRANS_MULTIPLICAR},    {"Screen", TRANS_TRAMA},
        {"Overlay", TRANS_SUPERPONER},      {"Darken", TRANS_OSCURECER},
        {"Lighten", TRANS_ACLARAR},         {"ColorDodge", TRANS_SOBREEXPOSICION},
        {"ColorBurn", TRANS_SUBEXPOSICION}, {"HardLight", TRANS_LUZ_INTENSA},
        {"SoftLight", TRANS_LUZ_SUAVE},     {"Difference", TRANS_DIFERENCIA},
        {"Exclusion", TRANS_EXCLUSION},     {"Hue", TRANS_TONO},
        {"Saturation", TRANS_SATURACION},   {"Color", TRANS_COLOR},
        {"Luminosity", TRANS_LUMINOSIDAD},
    };
    if (nombre == NULL) return TRANS_NORMAL;
    for (size_t i = 0; i < sizeof tabla / sizeof tabla[0]; i++) {
        if (strcmp(nombre, tabla[i].nombre) == 0) return tabla[i].modo;
    }
    return TRANS_NORMAL;
}

const char *trans_nombre_modo(ModoFusion modo) {
    switch (modo) {
        case TRANS_NORMAL:
            return "Normal";
        case TRANS_MULTIPLICAR:
            return "Multiply";
        case TRANS_TRAMA:
            return "Screen";
        case TRANS_SUPERPONER:
            return "Overlay";
        case TRANS_OSCURECER:
            return "Darken";
        case TRANS_ACLARAR:
            return "Lighten";
        case TRANS_SOBREEXPOSICION:
            return "ColorDodge";
        case TRANS_SUBEXPOSICION:
            return "ColorBurn";
        case TRANS_LUZ_INTENSA:
            return "HardLight";
        case TRANS_LUZ_SUAVE:
            return "SoftLight";
        case TRANS_DIFERENCIA:
            return "Difference";
        case TRANS_EXCLUSION:
            return "Exclusion";
        case TRANS_TONO:
            return "Hue";
        case TRANS_SATURACION:
            return "Saturation";
        case TRANS_COLOR:
            return "Color";
        case TRANS_LUMINOSIDAD:
            return "Luminosity";
        default:
            return "Normal";
    }
}

Transparencia trans_estado(void) {
    Transparencia t;
    t.modo = TRANS_NORMAL;
    t.alfa_relleno = 1.f;
    t.alfa_trazo = 1.f;
    t.mascara = NULL;
    t.aislado = 0;
    return t;
}

static inline float clamp01_f(float v) {
    return v < 0.f ? 0.f : (v > 1.f ? 1.f : v);
}

void trans_componer_cmyk(uint8_t *dst_cmyka, int dst_w, int dst_h,
                         const LienzoTrans *src_rgba, int x, int y,
                         ModoFusion modo, float alfa,
                         const MascaraSuave *mascara) {
    if (!dst_cmyka || dst_w <= 0 || dst_h <= 0 || !lienzo_valido(src_rgba)) return;
    if (!(alfa > 0.f)) return;
    if (alfa > 1.f) alfa = 1.f;
    if ((unsigned)modo >= (unsigned)TRANS_MODO_N) modo = TRANS_NORMAL;

    int x0 = x < 0 ? -x : 0;
    int y0 = y < 0 ? -y : 0;
    int x1 = x + src_rgba->ancho > dst_w ? dst_w - x : src_rgba->ancho;
    int y1 = y + src_rgba->alto > dst_h ? dst_h - y : src_rgba->alto;
    if (x0 >= x1 || y0 >= y1) return;

    const float inv255 = 1.f / 255.f;
    for (int sy = y0; sy < y1; sy++) {
        const uint8_t *srow = src_rgba->datos + (ptrdiff_t)sy * src_rgba->zancada;
        uint8_t *drow = dst_cmyka + (size_t)(y + sy) * (size_t)dst_w * 5u;
        const uint8_t *mrow = (mascara && mascara->datos && sy < mascara->alto)
                                  ? mascara->datos + (ptrdiff_t)sy * mascara->zancada
                                  : NULL;
        for (int sx = x0; sx < x1; sx++) {
            const uint8_t *sp = srow + (ptrdiff_t)sx * 4;
            unsigned raw_a = sp[3];
            if (raw_a == 0u) continue;
            float ma = 1.f;
            if (mascara && mascara->datos) {
                if (!mrow || sx >= mascara->ancho) continue;
                unsigned mv = mrow[sx];
                if (mv == 0u) continue;
                ma = (float)mv * inv255;
            }
            float as = (float)raw_a * inv255 * alfa * ma;
            if (!(as > 0.f)) continue;
            if (as > 1.f) as = 1.f;

            // Despremultiplicar fuente a sRGB recto.
            float inv_a = 1.f / (float)raw_a;
            float r = clamp01_f((float)sp[0] * inv_a);
            float g = clamp01_f((float)sp[1] * inv_a);
            float b = clamp01_f((float)sp[2] * inv_a);

            // Conversión RGB -> CMYK por UCR exacto.
            float k = 1.f - fmaxf(r, fmaxf(g, b));
            float s[4] = {0.f, 0.f, 0.f, k};
            if (k < 1.f) {
                float inv_k = 1.f / (1.f - k);
                s[0] = clamp01_f((1.f - r - k) * inv_k);
                s[1] = clamp01_f((1.f - g - k) * inv_k);
                s[2] = clamp01_f((1.f - b - k) * inv_k);
            }

            uint8_t *dp = drow + (size_t)(x + sx) * 5u;
            unsigned raw_ab = dp[4];
            if (raw_ab == 0u) {
                for (int i = 0; i < 4; i++)
                    dp[i] = (uint8_t)(s[i] * 255.f + 0.5f);
                dp[4] = (uint8_t)(as * 255.f + 0.5f);
                continue;
            }
            float ab = (float)raw_ab * inv255;
            float ao = as + ab * (1.f - as);
            if (!(ao > 0.f)) {
                dp[0] = dp[1] = dp[2] = dp[3] = dp[4] = 0;
                continue;
            }
            float inv_ao = 1.f / ao;
            float w_b = (1.f - as) * ab;
            float w_s = (1.f - ab) * as;
            float w_bs = ab * as;
            for (int i = 0; i < 4; i++) {
                float bi = (float)dp[i] * inv255;
                float ri;
                if (modo == TRANS_NORMAL) {
                    ri = s[i];
                } else {
                    // ISO 32000-1 §11.3.5.1: mezcla sustractiva para CMYK.
                    ri = clamp01_f(1.f - fusion_canal(modo, 1.f - bi, 1.f - s[i]));
                }
                float co = clamp01_f((w_b * bi + w_s * s[i] + w_bs * ri) * inv_ao);
                dp[i] = (uint8_t)(co * 255.f + 0.5f);
            }
            dp[4] = (uint8_t)(clamp01_f(ao) * 255.f + 0.5f);
        }
    }
}
