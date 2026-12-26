// Pruebas de trans.c: casos conocidos de la especificación y comparación con
// una implementación ingenua escrita aparte, en doble precisión.
//
// Compilar y ejecutar (en integración continua, nunca en la máquina de trabajo):
//   cc -std=c11 -Wall -Wextra -O2 -I include -I src \
//      pruebas/test_trans.c src/trans.c -o /tmp/test_trans -lm
//   /tmp/test_trans
// Añadiendo -DTRANS_PRUEBAS (también al compilar trans.c) se compara además la
// ruta NEON con la escalar.
#include "trans.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// La API de trans.h llama LienzoTrans al lienzo de 8 bits; estas pruebas, más
// antiguas, lo llaman Lienzo.
typedef LienzoTrans Lienzo;

// ------------------------------------------------------------------ recuento

static int fallos;
static int total;

static void anota(int bien, const char *que, double a, double b) {
    total++;
    if (!bien) {
        fallos++;
        if (fallos <= 20) printf("FALLO %s: %.9g frente a %.9g\n", que, a, b);
    }
}

static void casi_igual(double a, double b, double tolerancia, const char *que) {
    anota(fabs(a - b) <= tolerancia, que, a, b);
}

static void comprueba(int condicion, const char *que) {
    anota(condicion != 0, que, 0.0, 0.0);
}

// Igualdad de enteros con los dos valores a la vista: `comprueba` imprime dos
// ceros cuando falla y no dice qué valor se salió.
static void igual_entero(int valor, int esperado, const char *que) {
    anota(valor == esperado, que, valor, esperado);
}

// ------------------------------------------------------------------ referencia ingenua

// Las fórmulas de la especificación, escritas aparte y en doble precisión,
// para no compartir código con la implementación que se prueba.

static double lum_ref(const double c[3]) {
    return 0.3 * c[0] + 0.59 * c[1] + 0.11 * c[2];
}

static double sat_ref(const double c[3]) {
    double maximo = fmax(c[0], fmax(c[1], c[2]));
    double minimo = fmin(c[0], fmin(c[1], c[2]));
    return maximo - minimo;
}

static void clip_ref(double c[3]) {
    double l = lum_ref(c);
    double n = fmin(c[0], fmin(c[1], c[2]));
    double x = fmax(c[0], fmax(c[1], c[2]));
    if (n < 0.0 && l > n) {
        for (int i = 0; i < 3; i++) c[i] = l + (c[i] - l) * l / (l - n);
    }
    if (x > 1.0 && x > l) {
        for (int i = 0; i < 3; i++) c[i] = l + (c[i] - l) * (1.0 - l) / (x - l);
    }
}

static void set_lum_ref(double c[3], double l) {
    double d = l - lum_ref(c);
    for (int i = 0; i < 3; i++) c[i] += d;
    clip_ref(c);
}

static void set_sat_ref(double c[3], double s) {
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
    double minimo = c[mn];
    double maximo = c[mx];
    if (maximo > minimo) {
        c[md] = (c[md] - minimo) * s / (maximo - minimo);
        c[mx] = s;
    } else {
        c[md] = 0.0;
        c[mx] = 0.0;
    }
    c[mn] = 0.0;
}

static double canal_ref(ModoFusion modo, double cb, double cs) {
    switch (modo) {
        case TRANS_NORMAL:
            return cs;
        case TRANS_MULTIPLICAR:
            return cb * cs;
        case TRANS_TRAMA:
            return cb + cs - cb * cs;
        case TRANS_SUPERPONER:
            return canal_ref(TRANS_LUZ_INTENSA, cs, cb);
        case TRANS_OSCURECER:
            return fmin(cb, cs);
        case TRANS_ACLARAR:
            return fmax(cb, cs);
        case TRANS_SOBREEXPOSICION:
            if (cb <= 0.0) return 0.0;
            if (cs >= 1.0) return 1.0;
            return fmin(1.0, cb / (1.0 - cs));
        case TRANS_SUBEXPOSICION:
            if (cb >= 1.0) return 1.0;
            if (cs <= 0.0) return 0.0;
            return 1.0 - fmin(1.0, (1.0 - cb) / cs);
        case TRANS_LUZ_INTENSA:
            if (cs <= 0.5) return canal_ref(TRANS_MULTIPLICAR, cb, 2.0 * cs);
            return canal_ref(TRANS_TRAMA, cb, 2.0 * cs - 1.0);
        case TRANS_LUZ_SUAVE: {
            if (cs <= 0.5) return cb - (1.0 - 2.0 * cs) * cb * (1.0 - cb);
            double d = cb <= 0.25 ? ((16.0 * cb - 12.0) * cb + 4.0) * cb : sqrt(cb);
            return cb + (2.0 * cs - 1.0) * (d - cb);
        }
        case TRANS_DIFERENCIA:
            return fabs(cb - cs);
        case TRANS_EXCLUSION:
            return cb + cs - 2.0 * cb * cs;
        default:
            return cs;
    }
}

static void color_ref(ModoFusion modo, const double cb[3], const double cs[3],
                      double sal[3]) {
    if (modo < TRANS_TONO) {
        for (int i = 0; i < 3; i++) sal[i] = canal_ref(modo, cb[i], cs[i]);
        return;
    }
    double t[3];
    switch (modo) {
        case TRANS_TONO:
            memcpy(t, cs, sizeof t);
            set_sat_ref(t, sat_ref(cb));
            set_lum_ref(t, lum_ref(cb));
            break;
        case TRANS_SATURACION:
            memcpy(t, cb, sizeof t);
            set_sat_ref(t, sat_ref(cs));
            set_lum_ref(t, lum_ref(cb));
            break;
        case TRANS_COLOR:
            memcpy(t, cs, sizeof t);
            set_lum_ref(t, lum_ref(cb));
            break;
        case TRANS_LUMINOSIDAD:
            memcpy(t, cb, sizeof t);
            set_lum_ref(t, lum_ref(cs));
            break;
        default:
            memcpy(t, cs, sizeof t);
            break;
    }
    memcpy(sal, t, sizeof t);
}

// Composición general (11.4.6) sobre píxeles premultiplicados 0..1.
static void compone_ref(const float fondo[4], const float fuente[4], ModoFusion modo,
                        double salida[4]) {
    double ab = fondo[3];
    double as = fuente[3];
    double cb[3], cs[3], b[3];
    for (int i = 0; i < 3; i++) {
        cb[i] = ab > 0.0 ? fondo[i] / ab : 0.0;
        cs[i] = as > 0.0 ? fuente[i] / as : 0.0;
    }
    color_ref(modo, cb, cs, b);
    for (int i = 0; i < 3; i++) {
        salida[i] = (double)fuente[i] * (1.0 - ab) + (double)fondo[i] * (1.0 - as) +
                    as * ab * b[i];
    }
    salida[3] = as + ab * (1.0 - as);
}

// ------------------------------------------------------------------ azar

static uint32_t azar_estado = 20261218u;

static uint32_t azar(void) {
    azar_estado = azar_estado * 1664525u + 1013904223u;
    return azar_estado;
}

static int azar_entre(int n) {
    return (int)(azar() % (uint32_t)n);
}

// ------------------------------------------------------------------ casos conocidos

// Fusiona un gris de fondo con un gris de fuente y devuelve el primer canal.
static void fusion3(ModoFusion modo, float cb, float cs, float *salida) {
    const float fondo[3] = {cb, cb, cb};
    const float fuente[3] = {cs, cs, cs};
    trans_fusion_color(modo, fondo, fuente, salida);
}

static void prueba_casos(void) {
    float o[3];

    fusion3(TRANS_NORMAL, 0.3f, 0.7f, o);
    casi_igual(o[0], 0.7, 1e-6, "Normal(0.3, 0.7) = 0.7");

    fusion3(TRANS_MULTIPLICAR, 0.5f, 0.5f, o);
    casi_igual(o[0], 0.25, 1e-6, "Multiply(0.5, 0.5) = 0.25");

    fusion3(TRANS_MULTIPLICAR, 1.f, 0.4f, o);
    casi_igual(o[0], 0.4, 1e-6, "Multiply(1, x) = x");

    fusion3(TRANS_TRAMA, 0.5f, 0.5f, o);
    casi_igual(o[0], 0.75, 1e-6, "Screen(0.5, 0.5) = 0.75");

    fusion3(TRANS_OSCURECER, 0.3f, 0.7f, o);
    casi_igual(o[0], 0.3, 1e-6, "Darken(0.3, 0.7) = 0.3");

    fusion3(TRANS_ACLARAR, 0.3f, 0.7f, o);
    casi_igual(o[0], 0.7, 1e-6, "Lighten(0.3, 0.7) = 0.7");

    fusion3(TRANS_SOBREEXPOSICION, 0.5f, 0.5f, o);
    casi_igual(o[0], 1.0, 1e-6, "ColorDodge(0.5, 0.5) = 1");

    fusion3(TRANS_SOBREEXPOSICION, 0.f, 0.5f, o);
    casi_igual(o[0], 0.0, 1e-6, "ColorDodge(0, x) = 0");

    fusion3(TRANS_SOBREEXPOSICION, 0.5f, 1.f, o);
    casi_igual(o[0], 1.0, 1e-6, "ColorDodge(x, 1) = 1");

    fusion3(TRANS_SUBEXPOSICION, 0.5f, 0.5f, o);
    casi_igual(o[0], 0.0, 1e-6, "ColorBurn(0.5, 0.5) = 0");

    fusion3(TRANS_SUBEXPOSICION, 1.f, 0.5f, o);
    casi_igual(o[0], 1.0, 1e-6, "ColorBurn(1, x) = 1");

    fusion3(TRANS_SUBEXPOSICION, 0.5f, 0.f, o);
    casi_igual(o[0], 0.0, 1e-6, "ColorBurn(x, 0) = 0");

    fusion3(TRANS_LUZ_INTENSA, 0.5f, 0.25f, o);
    casi_igual(o[0], 0.25, 1e-6, "HardLight(0.5, 0.25) = 0.25");

    fusion3(TRANS_LUZ_INTENSA, 0.5f, 0.75f, o);
    casi_igual(o[0], 0.75, 1e-6, "HardLight(0.5, 0.75) = 0.75");

    fusion3(TRANS_SUPERPONER, 0.5f, 0.25f, o);
    casi_igual(o[0], 0.25, 1e-6, "Overlay(0.5, 0.25) = 0.25");

    fusion3(TRANS_LUZ_SUAVE, 0.25f, 0.75f, o);
    casi_igual(o[0], 0.375, 1e-6, "SoftLight(0.25, 0.75) = 0.375");

    fusion3(TRANS_LUZ_SUAVE, 0.4f, 0.5f, o);
    casi_igual(o[0], 0.4, 1e-6, "SoftLight(x, 0.5) = x");

    fusion3(TRANS_DIFERENCIA, 0.3f, 0.7f, o);
    casi_igual(o[0], 0.4, 1e-6, "Difference(0.3, 0.7) = 0.4");

    fusion3(TRANS_EXCLUSION, 0.5f, 0.5f, o);
    casi_igual(o[0], 0.5, 1e-6, "Exclusion(0.5, 0.5) = 0.5");

    // Tono sobre un fondo gris: la saturación del fondo es 0, así que sale gris
    // con la luminancia del fondo.
    const float gris[3] = {0.5f, 0.5f, 0.5f};
    const float rojo[3] = {1.f, 0.f, 0.f};
    trans_fusion_color(TRANS_TONO, gris, rojo, o);
    casi_igual(o[0], 0.5, 1e-6, "Hue(gris, rojo) = gris (R)");
    casi_igual(o[1], 0.5, 1e-6, "Hue(gris, rojo) = gris (G)");
    casi_igual(o[2], 0.5, 1e-6, "Hue(gris, rojo) = gris (B)");

    // Luminosidad conserva la luminancia de la fuente; Color, la del fondo.
    const float fondo[3] = {0.2f, 0.4f, 0.6f};
    const float fuente[3] = {0.9f, 0.3f, 0.1f};
    double lf[3] = {fondo[0], fondo[1], fondo[2]};
    double ls[3] = {fuente[0], fuente[1], fuente[2]};
    trans_fusion_color(TRANS_LUMINOSIDAD, fondo, fuente, o);
    double lo[3] = {o[0], o[1], o[2]};
    casi_igual(lum_ref(lo), lum_ref(ls), 1e-5, "Luminosity conserva la luminancia");
    trans_fusion_color(TRANS_COLOR, fondo, fuente, o);
    lo[0] = o[0];
    lo[1] = o[1];
    lo[2] = o[2];
    casi_igual(lum_ref(lo), lum_ref(lf), 1e-5, "Color conserva la luminancia");
}

// ------------------------------------------------------------------ rejilla

static void prueba_rejilla(void) {
    static const float valores[] = {0.f, 0.1f, 0.25f, 0.5f, 0.75f, 0.9f, 1.f};
    enum { NV = (int)(sizeof valores / sizeof valores[0]) };
    for (int m = 0; m < TRANS_MODO_N; m++) {
        for (int i = 0; i < NV; i++) {
            for (int j = 0; j < NV; j++) {
                float fondo[3] = {valores[i], valores[j], 0.5f};
                float fuente[3] = {valores[j], valores[i], 0.25f};
                float salida[3];
                double cb[3] = {fondo[0], fondo[1], fondo[2]};
                double cs[3] = {fuente[0], fuente[1], fuente[2]};
                double esperado[3];
                trans_fusion_color((ModoFusion)m, fondo, fuente, salida);
                color_ref((ModoFusion)m, cb, cs, esperado);
                for (int c = 0; c < 3; c++) {
                    double e = esperado[c];
                    if (e < 0.0) e = 0.0;
                    if (e > 1.0) e = 1.0;
                    casi_igual(salida[c], e, 1e-5, "rejilla de fusión");
                }
            }
        }
    }
}

// ------------------------------------------------------------------ Normal exhaustivo

// Para cada alfa, todos los pares (fuente, fondo) válidos (color <= alfa) de un
// canal, comparados con el valor exacto redondeado.
static void prueba_normal_exhaustiva(void) {
    enum { LADO = 65536 };
    Lienzo destino, fuente;
    comprueba(lienzo_inicia(&destino, LADO, 1), "normal: lienzo destino");
    comprueba(lienzo_inicia(&fuente, LADO, 1), "normal: lienzo fuente");
    if (!lienzo_valido(&destino) || !lienzo_valido(&fuente)) {
        lienzo_libera(&destino);
        lienzo_libera(&fuente);
        return;
    }
    for (int a = 0; a <= 255; a++) {
        int n = 0;
        for (int s = 0; s <= a; s++) {
            for (int d = 0; d <= a; d++, n++) {
                uint8_t *pd = destino.datos + (size_t)n * 4;
                uint8_t *ps = fuente.datos + (size_t)n * 4;
                pd[0] = pd[1] = pd[2] = (uint8_t)d;
                pd[3] = (uint8_t)a;
                ps[0] = ps[1] = ps[2] = (uint8_t)s;
                ps[3] = (uint8_t)a;
            }
        }
        Lienzo vista_d = destino;
        Lienzo vista_s = fuente;
        vista_d.ancho = n;
        vista_s.ancho = n;
        trans_mezcla(&vista_d, &vista_s, 0, 0, TRANS_NORMAL, 1.f, NULL);
        int esperado_alfa = a + (int)floor(a * (255.0 - a) / 255.0 + 0.5);
        int i = 0;
        for (int s = 0; s <= a; s++) {
            for (int d = 0; d <= a; d++, i++) {
                const uint8_t *pd = destino.datos + (size_t)i * 4;
                int esperado = s + (int)floor(d * (255.0 - a) / 255.0 + 0.5);
                anota(pd[0] == esperado && pd[1] == esperado && pd[2] == esperado &&
                          pd[3] == esperado_alfa,
                      "normal exhaustivo", pd[0], esperado);
            }
        }
    }
    lienzo_libera(&destino);
    lienzo_libera(&fuente);
}

// ------------------------------------------------------------------ modos en 8 bits

// Con fondo y fuente opacos, el resultado de cada modo separable es el valor de
// la tabla B(Cb, Cs) redondeado a 8 bits.
static void prueba_modos_8bits(void) {
    Lienzo destino, fuente;
    comprueba(lienzo_inicia(&destino, 65536, 1), "modos: lienzo destino");
    comprueba(lienzo_inicia(&fuente, 65536, 1), "modos: lienzo fuente");
    if (!lienzo_valido(&destino) || !lienzo_valido(&fuente)) {
        lienzo_libera(&destino);
        lienzo_libera(&fuente);
        return;
    }
    for (int m = 1; m < TRANS_TONO; m++) {
        for (int i = 0; i < 65536; i++) {
            int cb = i >> 8;
            int cs = i & 255;
            uint8_t *pd = destino.datos + (size_t)i * 4;
            uint8_t *ps = fuente.datos + (size_t)i * 4;
            pd[0] = pd[1] = pd[2] = (uint8_t)cb;
            pd[3] = 255;
            ps[0] = ps[1] = ps[2] = (uint8_t)cs;
            ps[3] = 255;
        }
        trans_mezcla(&destino, &fuente, 0, 0, (ModoFusion)m, 1.f, NULL);
        for (int i = 0; i < 65536; i++) {
            int cb = i >> 8;
            int cs = i & 255;
            const uint8_t *pd = destino.datos + (size_t)i * 4;
            double b = canal_ref((ModoFusion)m, cb / 255.0, cs / 255.0);
            int esperado = (int)floor(b * 255.0 + 0.5);
            if (esperado < 0) esperado = 0;
            if (esperado > 255) esperado = 255;
            anota(abs((int)pd[0] - esperado) <= 1, "modo 8 bits", pd[0], esperado);
            anota(pd[1] == pd[0] && pd[2] == pd[0] && pd[3] == 255,
                  "modo 8 bits: canales", pd[1], pd[0]);
        }
    }
    lienzo_libera(&destino);
    lienzo_libera(&fuente);
}

// ------------------------------------------------------------------ compuesta aleatoria

// x/255 redondeado: el mismo redondeo que hace trans.c (ya probado
// exhaustivamente en el modo Normal). Aquí solo sirve para reproducir el
// escalado de la fuente por la opacidad y la máscara.
static unsigned div255_ref(unsigned x) {
    return (x + 128u + ((x + 128u) >> 8)) >> 8;
}

// Mayor desviación de B al mover Cb (si mueve_fondo) o Cs dentro de su caja de
// error de ±paso por componente, con el otro color fijo: estima cuánto
// amplifica el modo un error de cuantización de sus entradas.
static double amplifica_modo(ModoFusion modo, const double cb[3], const double cs[3],
                             int mueve_fondo, double paso) {
    double b0[3], b1[3], peor = 0.0;
    color_ref(modo, cb, cs, b0);
    for (int esquina = 0; esquina < 8; esquina++) {
        double q[3];
        memcpy(q, mueve_fondo ? cb : cs, sizeof q);
        for (int c = 0; c < 3; c++) {
            q[c] += (esquina & (1 << c)) ? paso : -paso;
            if (q[c] < 0.0) q[c] = 0.0;
            if (q[c] > 1.0) q[c] = 1.0;
        }
        if (mueve_fondo) {
            color_ref(modo, q, cs, b1);
        } else {
            color_ref(modo, cb, q, b1);
        }
        for (int c = 0; c < 3; c++) {
            double diferencia = fabs(b1[c] - b0[c]);
            if (diferencia > peor) peor = diferencia;
        }
    }
    return peor;
}

static void prueba_compuesta_aleatoria(void) {
    enum { N = 1024 };
    Lienzo destino, fuente;
    uint8_t fondo[N * 4];
    uint8_t original[N * 4];
    uint8_t gris[N];
    comprueba(lienzo_inicia(&destino, N, 1), "compuesta: lienzo destino");
    comprueba(lienzo_inicia(&fuente, N, 1), "compuesta: lienzo fuente");
    if (!lienzo_valido(&destino) || !lienzo_valido(&fuente)) {
        lienzo_libera(&destino);
        lienzo_libera(&fuente);
        return;
    }
    MascaraSuave mascara = {N, 1, N, gris};
    for (int ronda = 0; ronda < 40; ronda++) {
        // Ancho distinto en cada ronda: el temporal por hilo crece y se
        // reutiliza en vez de reservarse y liberarse en cada mezcla.
        int ancho = 1 + azar_entre(N);
        mascara.ancho = ancho;
        mascara.zancada = ancho;
        Lienzo vista_d = destino, vista_s = fuente;
        vista_d.ancho = ancho;
        vista_s.ancho = ancho;
        ModoFusion modo = (ModoFusion)azar_entre(TRANS_MODO_N);
        float alfa = (float)(0.2 + 0.8 * (azar_entre(1000) / 999.0));
        int con_mascara = azar_entre(2);
        for (int i = 0; i < ancho; i++) {
            int ab = azar_entre(256);
            int as = azar_entre(256);
            uint8_t *pd = destino.datos + (size_t)i * 4;
            uint8_t *ps = fuente.datos + (size_t)i * 4;
            for (int c = 0; c < 3; c++) {
                pd[c] = (uint8_t)azar_entre(ab + 1);
                ps[c] = (uint8_t)azar_entre(as + 1);
            }
            pd[3] = (uint8_t)ab;
            ps[3] = (uint8_t)as;
            gris[i] = (uint8_t)azar_entre(256);
        }
        memcpy(fondo, destino.datos, sizeof fondo);
        memcpy(original, fuente.datos, sizeof original);
        trans_mezcla(&vista_d, &vista_s, 0, 0, modo, alfa,
                     con_mascara ? &mascara : NULL);
        // La fuente se escala a 8 bits antes de componer, con la opacidad ya
        // redondeada; la referencia parte de esa misma fuente premultiplicada
        // para juzgar la composición y no el redondeo del escalado (div255 ya
        // se prueba exhaustivamente en el modo Normal).
        unsigned k8 = (unsigned)(alfa * 255.f + 0.5f);
        for (int i = 0; i < ancho; i++) {
            const uint8_t *pd = fondo + (size_t)i * 4;
            const uint8_t *ps = original + (size_t)i * 4;
            unsigned f = con_mascara ? div255_ref(k8 * gris[i]) : k8;
            float ff[4], fs[4];
            for (int c = 0; c < 4; c++) {
                ff[c] = pd[c] / 255.f;
                fs[c] = div255_ref(ps[c] * f) / 255.f;
            }
            double esperado[4];
            compone_ref(ff, fs, modo, esperado);
            const uint8_t *pr = destino.datos + (size_t)i * 4;

            // La implementación desmultiplica el fondo y la fuente a 8 bits:
            // hasta 1/255 por componente. B puede amplificar ese error
            // (SetSat divide por la separación entre canales; ClipColor, por
            // la distancia al borde), así que se mide cuánto cambia B con ese
            // paso, pesado por el alfa, y no se compara donde deja de ser
            // redondeo.
            double ab = pd[3] / 255.0;
            double as = fs[3];
            double cb[3], cs[3];
            for (int c = 0; c < 3; c++) {
                cb[c] = ab > 0.0 ? pd[c] / 255.0 / ab : 0.0;
                cs[c] = as > 0.0 ? fs[c] / as : 0.0;
            }
            double paso = 1.0 / 255.0;
            double amplifica = amplifica_modo(modo, cb, cs, 1, paso) +
                               amplifica_modo(modo, cb, cs, 0, paso);
            if (amplifica * as * ab > paso) continue;

            char que[96];
            for (int c = 0; c < 3; c++) {
                snprintf(que, sizeof que, "compuesta aleatoria (%s, canal %d)",
                         trans_nombre_modo(modo), c);
                // Lo que queda tras la guarda: 1/255 del error de
                // desmultiplica, 1/255 de B redondeada a 8 bits (la tabla se
                // calcula en float), 0,5 de mul255_3 y 0,5 de div255, más
                // 1/255 de margen: 4/255.
                casi_igual(pr[c] / 255.0, esperado[c], 4.0 / 255.0, que);
            }
            snprintf(que, sizeof que, "compuesta aleatoria: alfa (%s)",
                     trans_nombre_modo(modo));
            casi_igual(pr[3] / 255.0, esperado[3], 2.0 / 255.0, que);
        }
    }
    lienzo_libera(&destino);
    lienzo_libera(&fuente);
}

// ------------------------------------------------------------------ compuesta float

static void prueba_compuesta_float(void) {
    enum { N = 256 };
    LienzoF destino, fuente;
    float fondo[N * 4];
    float original[N * 4];
    uint8_t gris[N];
    comprueba(lienzof_inicia(&destino, N, 1), "compuesta float: destino");
    comprueba(lienzof_inicia(&fuente, N, 1), "compuesta float: fuente");
    if (!lienzof_valido(&destino) || !lienzof_valido(&fuente)) {
        lienzof_libera(&destino);
        lienzof_libera(&fuente);
        return;
    }
    MascaraSuave mascara = {N, 1, N, gris};
    for (int ronda = 0; ronda < 40; ronda++) {
        // Igual que en 8 bits: anchos distintos para reutilizar el temporal.
        int ancho = 1 + azar_entre(N);
        mascara.ancho = ancho;
        mascara.zancada = ancho;
        LienzoF vista_d = destino, vista_s = fuente;
        vista_d.ancho = ancho;
        vista_s.ancho = ancho;
        ModoFusion modo = (ModoFusion)azar_entre(TRANS_MODO_N);
        float alfa = (float)(0.2 + 0.8 * (azar_entre(1000) / 999.0));
        int con_mascara = azar_entre(2);
        for (int i = 0; i < ancho; i++) {
            float ab = azar_entre(256) / 255.f;
            float as = azar_entre(256) / 255.f;
            for (int c = 0; c < 3; c++) {
                destino.datos[i * 4 + c] = (float)(azar_entre(256) / 255.0) * ab;
                fuente.datos[i * 4 + c] = (float)(azar_entre(256) / 255.0) * as;
            }
            destino.datos[i * 4 + 3] = ab;
            fuente.datos[i * 4 + 3] = as;
            gris[i] = (uint8_t)azar_entre(256);
        }
        memcpy(fondo, destino.datos, sizeof fondo);
        memcpy(original, fuente.datos, sizeof original);
        trans_mezcla_f(&vista_d, &vista_s, 0, 0, modo, alfa,
                       con_mascara ? &mascara : NULL);
        for (int i = 0; i < ancho; i++) {
            float ff[4], fs[4];
            double k = alfa * (con_mascara ? gris[i] / 255.0 : 1.0);
            for (int c = 0; c < 4; c++) {
                ff[c] = fondo[i * 4 + c];
                fs[c] = (float)(original[i * 4 + c] * k);
            }
            double esperado[4];
            compone_ref(ff, fs, modo, esperado);
            for (int c = 0; c < 4; c++) {
                casi_igual(destino.datos[i * 4 + c], esperado[c], 1e-5,
                           "compuesta float");
            }
        }
    }
    lienzof_libera(&destino);
    lienzof_libera(&fuente);
}

// ------------------------------------------------------------------ grupos

static void fondo_azul(Lienzo *l) {
    for (int y = 0; y < l->alto; y++) {
        uint8_t *f = l->datos + (ptrdiff_t)y * l->zancada;
        for (int x = 0; x < l->ancho; x++) {
            f[x * 4 + 0] = 0;
            f[x * 4 + 1] = 0;
            f[x * 4 + 2] = 255;
            f[x * 4 + 3] = 255;
        }
    }
}

static void pinta_grupo(EntrePaso *paso, int r, int g, int b, int a) {
    for (int y = 0; y < paso->lienzo.alto; y++) {
        for (int x = 0; x < paso->lienzo.ancho; x++) {
            uint8_t *p = paso->lienzo.datos + (ptrdiff_t)y * paso->lienzo.zancada + x * 4;
            p[0] = (uint8_t)r;
            p[1] = (uint8_t)g;
            p[2] = (uint8_t)b;
            p[3] = (uint8_t)a;
        }
    }
}

static const uint8_t *pixel(const Lienzo *l, int x, int y) {
    return l->datos + (ptrdiff_t)y * l->zancada + (ptrdiff_t)x * 4;
}

static void prueba_grupos(void) {
    Lienzo destino;
    comprueba(lienzo_inicia(&destino, 4, 4), "grupo: lienzo");
    if (!lienzo_valido(&destino)) return;

    // Grupo aislado con Multiply: azul por rojo da negro.
    fondo_azul(&destino);
    EntrePaso *paso = trans_nuevo(2, 2, TRANS_MULTIPLICAR, 1.f);
    comprueba(paso != NULL, "grupo: trans_nuevo");
    if (paso == NULL) {
        lienzo_libera(&destino);
        return;
    }
    comprueba(lienzo_valido(&paso->lienzo) && paso->lienzo.ancho == 2 &&
                  paso->lienzo.alto == 2,
              "grupo: lienzo propio");
    pinta_grupo(paso, 255, 0, 0, 255);
    trans_componer(&destino, paso, 1, 2);
    for (int y = 2; y < 4; y++) {
        for (int x = 1; x < 3; x++) {
            const uint8_t *p = pixel(&destino, x, y);
            comprueba(p[0] == 0 && p[1] == 0 && p[2] == 0 && p[3] == 255,
                      "grupo: Multiply");
        }
    }
    const uint8_t *p = pixel(&destino, 0, 0);
    comprueba(p[0] == 0 && p[1] == 0 && p[2] == 255 && p[3] == 255,
              "grupo: fuera intacto");
    trans_libre(paso);

    // Alfa del grupo a la mitad en Normal sobre azul: mitad rojo, mitad azul.
    fondo_azul(&destino);
    paso = trans_nuevo(2, 2, TRANS_NORMAL, 0.5f);
    if (paso == NULL) {
        lienzo_libera(&destino);
        return;
    }
    pinta_grupo(paso, 255, 0, 0, 255);
    trans_componer(&destino, paso, 1, 2);
    p = pixel(&destino, 1, 2);
    casi_igual(p[0], 128, 2, "grupo: alfa 0.5 R");
    casi_igual(p[1], 0, 2, "grupo: alfa 0.5 G");
    casi_igual(p[2], 128, 2, "grupo: alfa 0.5 B");
    casi_igual(p[3], 255, 2, "grupo: alfa 0.5 A");
    trans_libre(paso);

    // Máscara suave del grupo: solo se ve donde la máscara no es cero.
    fondo_azul(&destino);
    paso = trans_nuevo(2, 2, TRANS_NORMAL, 1.f);
    if (paso == NULL) {
        lienzo_libera(&destino);
        return;
    }
    pinta_grupo(paso, 255, 0, 0, 255);
    uint8_t gris[4] = {255, 0, 0, 255};
    MascaraSuave ma = {2, 2, 2, gris};
    trans_pon_mascara(paso, &ma);
    trans_componer(&destino, paso, 1, 1);
    p = pixel(&destino, 1, 1);
    comprueba(p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255,
              "grupo: máscara visible");
    p = pixel(&destino, 2, 1);
    comprueba(p[0] == 0 && p[1] == 0 && p[2] == 255 && p[3] == 255,
              "grupo: máscara oculta");
    trans_libre(paso);

    // Recorte por el borde: el píxel (1,1) del grupo cae en (0,0).
    fondo_azul(&destino);
    paso = trans_nuevo(2, 2, TRANS_NORMAL, 1.f);
    if (paso == NULL) {
        lienzo_libera(&destino);
        return;
    }
    pinta_grupo(paso, 255, 0, 0, 255);
    trans_componer(&destino, paso, -1, -1);
    p = pixel(&destino, 0, 0);
    comprueba(p[0] == 255 && p[1] == 0 && p[2] == 0 && p[3] == 255,
              "grupo: recorte");
    trans_libre(paso);

    // La ruta float da lo mismo que la de 8 bits.
    fondo_azul(&destino);
    LienzoF destinof;
    comprueba(lienzof_inicia(&destinof, 4, 4), "grupo: lienzo float");
    lienzo_a_f(&destino, &destinof);
    paso = trans_nuevo(2, 2, TRANS_TRAMA, 0.7f);
    if (paso == NULL) {
        lienzof_libera(&destinof);
        lienzo_libera(&destino);
        return;
    }
    pinta_grupo(paso, 255, 0, 0, 255);
    trans_componer(&destino, paso, 1, 1);
    trans_componer_f(&destinof, paso, 1, 1);
    Lienzo vuelta;
    comprueba(lienzo_inicia(&vuelta, 4, 4), "grupo: vuelta");
    lienzof_a_8(&destinof, &vuelta);
    for (int i = 0; i < 4 * 4 * 4; i++) {
        anota(abs((int)destino.datos[i] - (int)vuelta.datos[i]) <= 1,
              "grupo: 8 bits frente a float", destino.datos[i], vuelta.datos[i]);
    }
    lienzo_libera(&vuelta);
    lienzof_libera(&destinof);
    trans_libre(paso);

    // Recorte de trans_mezcla a una esquina.
    Lienzo recorte, parche;
    comprueba(lienzo_inicia(&recorte, 3, 3), "recorte: lienzo");
    comprueba(lienzo_inicia(&parche, 2, 2), "recorte: parche");
    for (int i = 0; i < 2 * 2; i++) {
        parche.datos[i * 4 + 0] = 255;
        parche.datos[i * 4 + 3] = 255;
    }
    trans_mezcla(&recorte, &parche, 2, 2, TRANS_NORMAL, 1.f, NULL);
    p = pixel(&recorte, 2, 2);
    comprueba(p[0] == 255 && p[3] == 255, "recorte: dentro");
    int fuera = 1;
    for (int y = 0; y < 3; y++) {
        for (int x = 0; x < 3; x++) {
            if (y == 2 && x == 2) continue;
            if (pixel(&recorte, x, y)[3] != 0) fuera = 0;
        }
    }
    comprueba(fuera, "recorte: fuera");
    lienzo_libera(&parche);
    lienzo_libera(&recorte);

    // trans_cerrar compone y libera.
    fondo_azul(&destino);
    paso = trans_nuevo(1, 1, TRANS_NORMAL, 1.f);
    if (paso != NULL) {
        paso->lienzo.datos[0] = 255;
        paso->lienzo.datos[1] = 0;
        paso->lienzo.datos[2] = 0;
        paso->lienzo.datos[3] = 255;
        trans_cerrar(&destino, paso, 0, 0);
        p = pixel(&destino, 0, 0);
        comprueba(p[0] == 255 && p[1] == 0, "grupo: trans_cerrar");
    }
    lienzo_libera(&destino);
}

// ------------------------------------------------------------------ reutilización

// Pinta solo los píxeles de una paridad de (x + y): la otra mitad queda
// transparente y, si el lienzo no llega limpio, se ve lo de la ronda anterior.
static void pinta_parcial(LienzoTrans *l, int r, int g, int b, int a, int paridad) {
    for (int y = 0; y < l->alto; y++) {
        for (int x = 0; x < l->ancho; x++) {
            if (((x + y) & 1) != paridad) continue;
            uint8_t *p = l->datos + (ptrdiff_t)y * l->zancada + x * 4;
            p[0] = (uint8_t)r;
            p[1] = (uint8_t)g;
            p[2] = (uint8_t)b;
            p[3] = (uint8_t)a;
        }
    }
}

// Dos grupos seguidos del mismo tamaño: el segundo recibe el lienzo del primero
// de la lista libre del hilo, ya limpio, y el resultado debe ser el mismo que
// componiendo con lienzos nuevos.
static void prueba_reutilizacion(void) {
    enum { W = 5, H = 3 };
    Lienzo con_cache, sin_cache;
    comprueba(lienzo_inicia(&con_cache, W, H), "reutilización: destino");
    comprueba(lienzo_inicia(&sin_cache, W, H), "reutilización: referencia");
    if (!lienzo_valido(&con_cache) || !lienzo_valido(&sin_cache)) {
        lienzo_libera(&con_cache);
        lienzo_libera(&sin_cache);
        return;
    }
    for (int y = 0; y < H; y++) {
        uint8_t *f = con_cache.datos + (ptrdiff_t)y * con_cache.zancada;
        for (int x = 0; x < W; x++) {
            f[x * 4 + 0] = (uint8_t)(20 + x * 30);
            f[x * 4 + 1] = (uint8_t)(40 + y * 50);
            f[x * 4 + 2] = (uint8_t)(60 + x * 10 + y);
            f[x * 4 + 3] = (uint8_t)(200 + x);
        }
    }
    memcpy(sin_cache.datos, con_cache.datos, (size_t)W * H * 4);

    // Dos rondas: la segunda reutiliza el lienzo que aparcó la primera.
    static const uint8_t colores[2][4] = {{200, 30, 90, 255}, {10, 180, 240, 255}};
    for (int ronda = 0; ronda < 2; ronda++) {
        const uint8_t *c = colores[ronda];
        EntrePaso *paso = trans_nuevo(W, H, TRANS_MULTIPLICAR, 0.75f);
        comprueba(paso != NULL, "reutilización: trans_nuevo");
        if (paso == NULL) break;
        if (!lienzo_valido(&paso->lienzo)) {
            comprueba(0, "reutilización: lienzo del grupo");
            trans_libre(paso);
            break;
        }
        int limpio = 1;
        for (int i = 0; i < W * H * 4; i++) {
            if (paso->lienzo.datos[i] != 0) limpio = 0;
        }
        comprueba(limpio, "reutilización: lienzo limpio");
        pinta_parcial(&paso->lienzo, c[0], c[1], c[2], c[3], ronda);
        trans_componer(&con_cache, paso, 0, 0);
        trans_libre(paso);

        // Referencia: lienzo nuevo, la misma pintura y la misma composición.
        Lienzo fuente;
        if (lienzo_inicia(&fuente, W, H)) {
            pinta_parcial(&fuente, c[0], c[1], c[2], c[3], ronda);
            trans_mezcla(&sin_cache, &fuente, 0, 0, TRANS_MULTIPLICAR, 0.75f, NULL);
            lienzo_libera(&fuente);
        }
    }
    for (int i = 0; i < W * H * 4; i++) {
        anota(sin_cache.datos[i] == con_cache.datos[i], "reutilización: resultado",
              con_cache.datos[i], sin_cache.datos[i]);
    }
    lienzo_libera(&con_cache);
    lienzo_libera(&sin_cache);
}

// ------------------------------------------------------------------ utilidades

static void prueba_utilidades(void) {
    igual_entero(trans_luminancia(0, 0, 0), 0, "luminancia: negro");
    igual_entero(trans_luminancia(255, 255, 255), 255, "luminancia: blanco");
    igual_entero(trans_luminancia(255, 0, 0), 77, "luminancia: rojo");
    igual_entero(trans_luminancia(0, 255, 0), 150, "luminancia: verde");
    igual_entero(trans_luminancia(0, 0, 255), 28, "luminancia: azul");

    comprueba(trans_modo_por_nombre("Multiply") == TRANS_MULTIPLICAR, "nombre: Multiply");
    comprueba(trans_modo_por_nombre("Compatible") == TRANS_NORMAL, "nombre: Compatible");
    comprueba(trans_modo_por_nombre("Hue") == TRANS_TONO, "nombre: Hue");
    comprueba(trans_modo_por_nombre("NoExiste") == TRANS_NORMAL, "nombre: desconocido");
    comprueba(trans_modo_por_nombre(NULL) == TRANS_NORMAL, "nombre: NULL");
    comprueba(strcmp(trans_nombre_modo(TRANS_LUMINOSIDAD), "Luminosity") == 0,
              "nombre: Luminosity");

    Transparencia e = trans_estado();
    comprueba(e.modo == TRANS_NORMAL && e.alfa_relleno == 1.f && e.alfa_trazo == 1.f &&
                  e.mascara == NULL && e.aislado == 0,
              "estado por defecto");

    Lienzo l;
    LienzoF lf;
    comprueba(lienzo_inicia(&l, 4, 2), "lienzo: inicia");
    comprueba(lienzo_valido(&l), "lienzo: válido");
    comprueba(l.zancada == 16, "lienzo: zancada");
    for (int i = 0; i < 4 * 2 * 4; i++) l.datos[i] = (uint8_t)(i * 7);
    comprueba(lienzof_inicia(&lf, 4, 2), "lienzof: inicia");
    lienzo_a_f(&l, &lf);
    Lienzo vuelta;
    comprueba(lienzo_inicia(&vuelta, 4, 2), "lienzo: vuelta");
    lienzof_a_8(&lf, &vuelta);
    int iguales = 1;
    for (int i = 0; i < 4 * 2 * 4; i++) {
        if (vuelta.datos[i] != l.datos[i]) iguales = 0;
    }
    comprueba(iguales, "ida y vuelta 8 -> float -> 8");
    lienzof_libera(&lf);
    lienzo_libera(&vuelta);

    Lienzo ol;
    comprueba(lienzo_inicia(&ol, 1, 1), "opacidad: lienzo");
    ol.datos[0] = 200;
    ol.datos[1] = 100;
    ol.datos[2] = 50;
    ol.datos[3] = 255;
    trans_opacidad(&ol, 0.5f);
    casi_igual(ol.datos[0], 100, 1, "opacidad: R");
    casi_igual(ol.datos[1], 50, 1, "opacidad: G");
    casi_igual(ol.datos[2], 25, 1, "opacidad: B");
    casi_igual(ol.datos[3], 128, 1, "opacidad: A");
    lienzo_libera(&ol);

    Lienzo ml;
    comprueba(lienzo_inicia(&ml, 2, 1), "máscara: lienzo");
    for (int i = 0; i < 2; i++) {
        ml.datos[i * 4 + 0] = 255;
        ml.datos[i * 4 + 1] = 255;
        ml.datos[i * 4 + 2] = 255;
        ml.datos[i * 4 + 3] = 255;
    }
    uint8_t gris[2] = {255, 0};
    MascaraSuave ma = {2, 1, 2, gris};
    trans_mascara_suave(&ml, &ma);
    comprueba(ml.datos[0] == 255 && ml.datos[1] == 255 && ml.datos[2] == 255 &&
                  ml.datos[3] == 255,
              "máscara: visible");
    comprueba(ml.datos[4] == 0 && ml.datos[5] == 0 && ml.datos[6] == 0 &&
                  ml.datos[7] == 0,
              "máscara: oculta");
    lienzo_libera(&ml);
    lienzo_libera(&l);

    comprueba(!lienzo_valido(NULL), "lienzo: NULL no vale");
}

// ------------------------------------------------------------------ NEON

#ifdef ANACLETO_PRUEBAS
static void prueba_neon(void) {
    enum { N = 257 };  // píxeles: bytes que no son múltiplo de 16
    uint8_t escalar[N * 4], neon[N * 4], fuente8[N * 4];
    float fescalar[N * 4], fneon[N * 4], ffuente[N * 4];

    for (int i = 0; i < N; i++) {
        int a = azar_entre(256);
        for (int c = 0; c < 3; c++) {
            escalar[i * 4 + c] = (uint8_t)azar_entre(a + 1);
            fuente8[i * 4 + c] = (uint8_t)azar_entre(a + 1);
        }
        escalar[i * 4 + 3] = (uint8_t)a;
        fuente8[i * 4 + 3] = (uint8_t)a;

        float af = azar_entre(256) / 255.f;
        for (int c = 0; c < 3; c++) {
            fescalar[i * 4 + c] = (float)(azar_entre(256) / 255.0) * af;
            ffuente[i * 4 + c] = (float)(azar_entre(256) / 255.0) * af;
        }
        fescalar[i * 4 + 3] = af;
        ffuente[i * 4 + 3] = af;
    }
    memcpy(neon, escalar, sizeof neon);
    memcpy(fneon, fescalar, sizeof fneon);

    Lienzo de = {N, 1, N * 4, escalar};
    Lienzo dn = {N, 1, N * 4, neon};
    Lienzo s8 = {N, 1, N * 4, fuente8};
    trans_ruta_neon(0);
    trans_mezcla(&de, &s8, 0, 0, TRANS_NORMAL, 1.f, NULL);
    trans_ruta_neon(1);
    trans_mezcla(&dn, &s8, 0, 0, TRANS_NORMAL, 1.f, NULL);
    for (int i = 0; i < N * 4; i++) {
        anota(escalar[i] == neon[i], "NEON frente a escalar", escalar[i], neon[i]);
    }

    LienzoF fde = {N, 1, N * 4, fescalar};
    LienzoF fdn = {N, 1, N * 4, fneon};
    LienzoF fs = {N, 1, N * 4, ffuente};
    trans_ruta_neon(0);
    trans_mezcla_f(&fde, &fs, 0, 0, TRANS_NORMAL, 1.f, NULL);
    trans_ruta_neon(1);
    trans_mezcla_f(&fdn, &fs, 0, 0, TRANS_NORMAL, 1.f, NULL);
    for (int i = 0; i < N * 4; i++) {
        anota(fescalar[i] == fneon[i], "NEON float frente a escalar", fescalar[i],
              fneon[i]);
    }

    // Conversiones de lienzo: la ruta NEON debe coincidir con la escalar.
    LienzoF conv_escalar = {0}, conv_neon = {0};
    if (lienzof_inicia(&conv_escalar, N, 1) && lienzof_inicia(&conv_neon, N, 1)) {
        Lienzo entrada = {N, 1, N * 4, escalar};
        trans_ruta_neon(0);
        lienzo_a_f(&entrada, &conv_escalar);
        trans_ruta_neon(1);
        lienzo_a_f(&entrada, &conv_neon);
        for (int i = 0; i < N * 4; i++) {
            anota(conv_escalar.datos[i] == conv_neon.datos[i], "NEON lienzo_a_f",
                  conv_escalar.datos[i], conv_neon.datos[i]);
        }
    } else {
        comprueba(0, "NEON lienzo_a_f: lienzo");
    }
    lienzof_libera(&conv_escalar);
    lienzof_libera(&conv_neon);

    // Float -> 8 bits con valores fuera de 0..1 para el recorte. Se admite 1 de
    // diferencia: el compilador puede contraer v*255 + 0.5 en una FMA.
    Lienzo sal_escalar = {0}, sal_neon = {0};
    if (lienzo_inicia(&sal_escalar, N, 1) && lienzo_inicia(&sal_neon, N, 1)) {
        for (int i = 0; i < N * 4; i++) {
            fescalar[i] = (float)(azar_entre(3000) / 1000.0) - 0.5f;
        }
        LienzoF entrada_f = {N, 1, N * 4, fescalar};
        trans_ruta_neon(0);
        lienzof_a_8(&entrada_f, &sal_escalar);
        trans_ruta_neon(1);
        lienzof_a_8(&entrada_f, &sal_neon);
        for (int i = 0; i < N * 4; i++) {
            anota(abs((int)sal_escalar.datos[i] - (int)sal_neon.datos[i]) <= 1,
                  "NEON lienzof_a_8", sal_escalar.datos[i], sal_neon.datos[i]);
        }
    } else {
        comprueba(0, "NEON lienzof_a_8: lienzo");
    }
    lienzo_libera(&sal_escalar);
    lienzo_libera(&sal_neon);
    trans_ruta_neon(1);
}
#endif

static void prueba_knockout(void) {
    // Knockout aislado: dos elementos con forma f=1 y opacidad q=0.5.
    // El segundo sustituye al primero sobre el fondo transparente (no compone con él).
    Lienzo g, e1, e2;
    comprueba(lienzo_inicia(&g, 2, 1) && lienzo_inicia(&e1, 2, 1) &&
                  lienzo_inicia(&e2, 2, 1),
              "knockout: lienzos");
    uint8_t p1[4] = {255, 255, 0, 255};
    uint8_t p2[4] = {0, 200, 0, 255};
    memcpy(e1.datos, p1, 4);
    memcpy(e1.datos + 4, p1, 4);
    memcpy(e2.datos, p2, 4);
    memcpy(e2.datos + 4, p2, 4);
    trans_knockout_mezcla(&g, NULL, &e1, NULL, 0, 0, TRANS_NORMAL, 0.5f, NULL);
    trans_knockout_mezcla(&g, NULL, &e2, NULL, 0, 0, TRANS_NORMAL, 0.5f, NULL);
    anota(abs((int)g.datos[0] - 0) <= 1, "knockout aislado r", 0, g.datos[0]);
    anota(abs((int)g.datos[1] - 100) <= 1, "knockout aislado g", 100, g.datos[1]);
    anota(abs((int)g.datos[3] - 128) <= 1, "knockout aislado a", 128, g.datos[3]);

    // Con máscara de forma 128 en x=0, queda mitad p1 y mitad p2.
    Lienzo g2;
    comprueba(lienzo_inicia(&g2, 2, 1), "knockout: g2");
    uint8_t fm[2] = {128, 255};
    MascaraSuave mforma = {2, 1, 2, fm};
    trans_knockout_mezcla(&g2, NULL, &e1, NULL, 0, 0, TRANS_NORMAL, 0.5f, NULL);
    trans_knockout_mezcla(&g2, NULL, &e2, &mforma, 0, 0, TRANS_NORMAL, 0.5f, NULL);
    anota(abs((int)g2.datos[0] - 64) <= 2, "knockout forma r", 64, g2.datos[0]);
    anota(abs((int)g2.datos[1] - 114) <= 2, "knockout forma g", 114, g2.datos[1]);
    anota(abs((int)g2.datos[3] - 128) <= 2, "knockout forma a", 128, g2.datos[3]);
    anota(abs((int)g2.datos[4] - 0) <= 1 && abs((int)g2.datos[5] - 100) <= 1,
          "knockout forma x=1", 100, g2.datos[5]);

    // Knockout no aislado con Multiply contra B_0 (no contra p1).
    Lienzo b0, gn;
    comprueba(lienzo_inicia(&b0, 1, 1) && lienzo_inicia(&gn, 1, 1), "knockout: no aislado");
    uint8_t bg[4] = {200, 100, 50, 255};
    memcpy(b0.datos, bg, 4);
    memcpy(gn.datos, bg, 4);
    trans_knockout_mezcla(&gn, &b0, &e1, NULL, 0, 0, TRANS_NORMAL, 1.0f, NULL);
    uint8_t rojo[4] = {255, 0, 0, 255};
    Lienzo er = {1, 1, 4, rojo};
    trans_knockout_mezcla(&gn, &b0, &er, NULL, 0, 0, TRANS_MULTIPLICAR, 1.0f, NULL);
    anota(abs((int)gn.datos[0] - 200) <= 1, "knockout no aislado r", 200, gn.datos[0]);
    anota(abs((int)gn.datos[1] - 0) <= 1, "knockout no aislado g", 0, gn.datos[1]);
    anota(abs((int)gn.datos[2] - 0) <= 1, "knockout no aislado b", 0, gn.datos[2]);
    lienzo_libera(&gn);
    lienzo_libera(&b0);
    lienzo_libera(&g2);
    lienzo_libera(&g);
    lienzo_libera(&e1);
    lienzo_libera(&e2);
}

// ------------------------------------------------------------------ main

int main(void) {
    prueba_casos();
    prueba_rejilla();
    prueba_normal_exhaustiva();
    prueba_modos_8bits();
    prueba_compuesta_aleatoria();
    prueba_compuesta_float();
    prueba_grupos();
    prueba_reutilizacion();
    prueba_utilidades();
    prueba_knockout();
#ifdef ANACLETO_PRUEBAS
    prueba_neon();
#endif
    printf("%d comprobaciones, %d fallos\n", total, fallos);
    return fallos == 0 ? 0 : 1;
}
