// Pruebas de la especificación en trans.c: modos de fusión y composición con
// transparencia (ISO 32000-1, 11.3.5 y 11.4.6).
//
// Solo usa la API pública de trans.h y escribe aparte las fórmulas de la
// especificación: no comparte código con la implementación. Sin marcos de
// prueba: main() cuenta los fallos y devuelve 1 si hay alguno.
//
// Compilar y ejecutar (en integración continua, nunca en la máquina de trabajo):
//   cc -std=c11 -Wall -Wextra -O2 -I include -I src \
//      pruebas/test_trans_especificacion.c src/trans.c -o /tmp/test_trans_especificacion -lm
//   /tmp/test_trans_especificacion
//
// Tolerancias, explícitas y justificadas:
// - trans_fusion_color y trans_mezcla_f calculan en coma flotante de 32 bits:
//   el redondeo por operación es del orden de 1e-7; se admite 1e-5.
// - trans_mezcla calcula en 8 bits: un paso de cuantización es 1/255 ~ 0.0039.
//   Se admite 1/255 con un solo redondeo (la tabla frente a B en opacos) y
//   2/255 cuando se encadenan la escala por alfa y máscara y la composición.
#include "trans.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>

#define TOL_FLOTANTE 1e-5
#define TOL_8BITS (1.0 / 255.0)
#define TOL_8BITS_COMPUESTA (2.0 / 255.0)

// ------------------------------------------------------------------ recuento

static int fallos;
static int total;

// Anota una comprobación; solo se imprimen los veinte primeros fallos.
static void anota(int bien, const char *que, double obtenido, double esperado) {
    total++;
    if (!bien) {
        fallos++;
        if (fallos <= 20) {
            printf("FALLO %s: %.9g frente a %.9g\n", que, obtenido, esperado);
        }
    }
}

static void casi_igual(double obtenido, double esperado, double tolerancia,
                       const char *que) {
    anota(fabs(obtenido - esperado) <= tolerancia, que, obtenido, esperado);
}

static void comprueba(int condicion, const char *que) {
    anota(condicion != 0, que, 0.0, 0.0);
}

// ------------------------------------------------------------------ referencia

// Luminancia y saturación de la especificación (11.4.6):
//   Lum = 0.3 R + 0.59 G + 0.11 B,   Sat = max(R, G, B) - min(R, G, B)
static double luminancia(const float c[3]) {
    return 0.3 * c[0] + 0.59 * c[1] + 0.11 * c[2];
}

static double saturacion(const float c[3]) {
    double maximo = fmax(c[0], fmax(c[1], c[2]));
    double minimo = fmin(c[0], fmin(c[1], c[2]));
    return maximo - minimo;
}

// El tono no cambia si se conservan las diferencias relativas entre canales:
// se comparan los canales normalizados a [0, 1] entre el mínimo y el máximo.
// Un gris no tiene tono: se devuelve (0, 0, 0).
static void patron_tono(const float c[3], double p[3]) {
    double maximo = fmax(c[0], fmax(c[1], c[2]));
    double minimo = fmin(c[0], fmin(c[1], c[2]));
    for (int i = 0; i < 3; i++) {
        p[i] = maximo > minimo ? ((double)c[i] - minimo) / (maximo - minimo) : 0.0;
    }
}

// 1 si no hubo recorte: ClipColor deja el canal mínimo en 0 o el máximo en 1
// exactos, así que un resultado estrictamente interior no se recortó.
static int interior(const float c[3]) {
    for (int i = 0; i < 3; i++) {
        if (!(c[i] > 1e-4f && c[i] < 1.f - 1e-4f)) return 0;
    }
    return 1;
}

// ------------------------------------------------------------------ separables

// Fusiona un gris de fondo con un gris de fuente: B(cb, cs) en los tres canales.
static void fusion3(ModoFusion modo, float cb, float cs, float salida[3]) {
    const float fondo[3] = {cb, cb, cb};
    const float fuente[3] = {cs, cs, cs};
    trans_fusion_color(modo, fondo, fuente, salida);
}

typedef struct {
    ModoFusion modo;
    float fondo;
    float fuente;
    double esperado;
    const char *que;
} CasoCanal;

static void prueba_separables(void) {
    // Tabla 136 de la especificación: casos conocidos de cada modo separable.
    static const CasoCanal casos[] = {
        {TRANS_NORMAL, 0.3f, 0.7f, 0.7, "Normal(Cb, Cs) = Cs"},
        {TRANS_NORMAL, 0.9f, 0.2f, 0.2, "Normal(Cb, Cs) = Cs"},

        {TRANS_MULTIPLICAR, 0.f, 0.7f, 0.0, "Multiply(0, Cs) = 0"},
        {TRANS_MULTIPLICAR, 1.f, 0.4f, 0.4, "Multiply(1, Cs) = Cs"},
        {TRANS_MULTIPLICAR, 0.5f, 0.5f, 0.25, "Multiply(0.5, 0.5) = 0.25"},
        {TRANS_MULTIPLICAR, 0.5f, 1.f, 0.5, "Multiply(Cb, 1) = Cb"},
        {TRANS_MULTIPLICAR, 0.25f, 0.8f, 0.2, "Multiply(0.25, 0.8) = 0.2"},

        {TRANS_TRAMA, 0.f, 0.7f, 0.7, "Screen(0, Cs) = Cs"},
        {TRANS_TRAMA, 1.f, 0.3f, 1.0, "Screen(1, Cs) = 1"},
        {TRANS_TRAMA, 0.5f, 0.5f, 0.75, "Screen(0.5, 0.5) = 0.75"},
        {TRANS_TRAMA, 0.25f, 0.75f, 0.8125, "Screen(0.25, 0.75) = 0.8125"},

        {TRANS_SUPERPONER, 0.f, 0.5f, 0.0, "Overlay(0, Cs) = 0"},
        {TRANS_SUPERPONER, 1.f, 0.5f, 1.0, "Overlay(1, Cs) = 1"},
        {TRANS_SUPERPONER, 0.5f, 0.25f, 0.25, "Overlay(0.5, Cs) = Cs"},
        {TRANS_SUPERPONER, 0.5f, 0.75f, 0.75, "Overlay(0.5, Cs) = Cs"},
        {TRANS_SUPERPONER, 0.25f, 0.5f, 0.25, "Overlay(0.25, 0.5) = 0.25"},
        {TRANS_SUPERPONER, 0.75f, 0.5f, 0.75, "Overlay(0.75, 0.5) = 0.75"},

        {TRANS_OSCURECER, 0.3f, 0.7f, 0.3, "Darken(0.3, 0.7) = 0.3"},
        {TRANS_OSCURECER, 0.f, 0.5f, 0.0, "Darken(0, Cs) = 0"},
        {TRANS_OSCURECER, 1.f, 0.5f, 0.5, "Darken(1, Cs) = Cs"},
        {TRANS_OSCURECER, 0.5f, 0.5f, 0.5, "Darken(C, C) = C"},

        {TRANS_ACLARAR, 0.3f, 0.7f, 0.7, "Lighten(0.3, 0.7) = 0.7"},
        {TRANS_ACLARAR, 0.f, 0.5f, 0.5, "Lighten(0, Cs) = Cs"},
        {TRANS_ACLARAR, 1.f, 0.5f, 1.0, "Lighten(1, Cs) = 1"},
        {TRANS_ACLARAR, 0.6f, 0.2f, 0.6, "Lighten(0.6, 0.2) = 0.6"},

        {TRANS_SOBREEXPOSICION, 0.f, 0.5f, 0.0, "ColorDodge(0, Cs) = 0"},
        {TRANS_SOBREEXPOSICION, 0.f, 1.f, 0.0, "ColorDodge(0, 1) = 0 (manda Cb = 0)"},
        {TRANS_SOBREEXPOSICION, 0.5f, 1.f, 1.0, "ColorDodge(Cb, 1) = 1"},
        {TRANS_SOBREEXPOSICION, 0.5f, 0.f, 0.5, "ColorDodge(Cb, 0) = Cb"},
        {TRANS_SOBREEXPOSICION, 0.5f, 0.5f, 1.0, "ColorDodge(0.5, 0.5) = 1"},
        {TRANS_SOBREEXPOSICION, 0.25f, 0.5f, 0.5, "ColorDodge(0.25, 0.5) = 0.5"},
        {TRANS_SOBREEXPOSICION, 0.75f, 0.5f, 1.0, "ColorDodge(0.75, 0.5) = 1"},

        {TRANS_SUBEXPOSICION, 1.f, 0.5f, 1.0, "ColorBurn(1, Cs) = 1"},
        {TRANS_SUBEXPOSICION, 1.f, 0.f, 1.0, "ColorBurn(1, 0) = 1 (manda Cb = 1)"},
        {TRANS_SUBEXPOSICION, 0.5f, 0.f, 0.0, "ColorBurn(Cb, 0) = 0"},
        {TRANS_SUBEXPOSICION, 0.5f, 1.f, 0.5, "ColorBurn(Cb, 1) = Cb"},
        {TRANS_SUBEXPOSICION, 0.5f, 0.5f, 0.0, "ColorBurn(0.5, 0.5) = 0"},
        {TRANS_SUBEXPOSICION, 0.75f, 0.5f, 0.5, "ColorBurn(0.75, 0.5) = 0.5"},
        {TRANS_SUBEXPOSICION, 0.25f, 0.5f, 0.0, "ColorBurn(0.25, 0.5) = 0"},

        {TRANS_LUZ_INTENSA, 0.5f, 0.f, 0.0, "HardLight(Cb, 0) = 0"},
        {TRANS_LUZ_INTENSA, 0.5f, 1.f, 1.0, "HardLight(Cb, 1) = 1"},
        {TRANS_LUZ_INTENSA, 0.5f, 0.5f, 0.5, "HardLight(Cb, 0.5) = Cb"},
        {TRANS_LUZ_INTENSA, 0.3f, 0.2f, 0.12, "HardLight(0.3, 0.2) = 0.12"},
        {TRANS_LUZ_INTENSA, 0.3f, 0.8f, 0.72, "HardLight(0.3, 0.8) = 0.72"},

        {TRANS_LUZ_SUAVE, 0.5f, 0.5f, 0.5, "SoftLight(0.5, 0.5) = 0.5"},
        {TRANS_LUZ_SUAVE, 0.4f, 0.5f, 0.4, "SoftLight(Cb, 0.5) = Cb"},
        {TRANS_LUZ_SUAVE, 0.25f, 0.75f, 0.375, "SoftLight(0.25, 0.75) = 0.375"},
        {TRANS_LUZ_SUAVE, 0.2f, 0.f, 0.04, "SoftLight(Cb, 0) = Cb^2"},
        {TRANS_LUZ_SUAVE, 0.64f, 1.f, 0.8, "SoftLight(0.64, 1) = sqrt(0.64)"},
        {TRANS_LUZ_SUAVE, 0.25f, 1.f, 0.5, "SoftLight(0.25, 1) = 0.5"},
        {TRANS_LUZ_SUAVE, 0.f, 0.25f, 0.0, "SoftLight(0, Cs) = 0"},
        {TRANS_LUZ_SUAVE, 1.f, 0.25f, 1.0, "SoftLight(1, Cs) = 1"},
        {TRANS_LUZ_SUAVE, 0.f, 0.75f, 0.0, "SoftLight(0, Cs) = 0"},
        {TRANS_LUZ_SUAVE, 1.f, 0.75f, 1.0, "SoftLight(1, Cs) = 1"},

        {TRANS_DIFERENCIA, 0.5f, 0.5f, 0.0, "Difference(C, C) = 0"},
        {TRANS_DIFERENCIA, 0.3f, 0.7f, 0.4, "Difference(0.3, 0.7) = 0.4"},
        {TRANS_DIFERENCIA, 0.2f, 0.9f, 0.7, "Difference(0.2, 0.9) = 0.7"},
        {TRANS_DIFERENCIA, 0.f, 0.6f, 0.6, "Difference(0, Cs) = Cs"},
        {TRANS_DIFERENCIA, 0.6f, 0.f, 0.6, "Difference(Cb, 0) = Cb"},

        {TRANS_EXCLUSION, 0.5f, 0.5f, 0.5, "Exclusion(0.5, 0.5) = 0.5"},
        {TRANS_EXCLUSION, 0.5f, 0.f, 0.5, "Exclusion(Cb, 0) = Cb"},
        {TRANS_EXCLUSION, 0.5f, 1.f, 0.5, "Exclusion(0.5, 1) = 0.5"},
        {TRANS_EXCLUSION, 0.25f, 0.75f, 0.625, "Exclusion(0.25, 0.75) = 0.625"},
        {TRANS_EXCLUSION, 0.2f, 0.4f, 0.44, "Exclusion(0.2, 0.4) = 0.44"},
    };

    for (size_t i = 0; i < sizeof casos / sizeof casos[0]; i++) {
        float salida[3];
        fusion3(casos[i].modo, casos[i].fondo, casos[i].fuente, salida);
        for (int c = 0; c < 3; c++) {
            casi_igual(salida[c], casos[i].esperado, TOL_FLOTANTE, casos[i].que);
        }
    }

    // La especificación define Overlay(Cb, Cs) como HardLight(Cs, Cb).
    for (int i = 0; i <= 10; i++) {
        for (int j = 0; j <= 10; j++) {
            float cb = (float)i / 10.f;
            float cs = (float)j / 10.f;
            float superpuesto[3], intensa[3];
            fusion3(TRANS_SUPERPONER, cb, cs, superpuesto);
            fusion3(TRANS_LUZ_INTENSA, cs, cb, intensa);
            for (int c = 0; c < 3; c++) {
                casi_igual(superpuesto[c], intensa[c], TOL_FLOTANTE,
                           "Overlay(Cb, Cs) = HardLight(Cs, Cb)");
            }
        }
    }
}

// ------------------------------------------------------------------ no separables

static void espera_color(ModoFusion modo, const float fondo[3], const float fuente[3],
                         const double esperado[3], const char *que) {
    float salida[3];
    trans_fusion_color(modo, fondo, fuente, salida);
    for (int c = 0; c < 3; c++) {
        casi_igual(salida[c], esperado[c], TOL_FLOTANTE, que);
    }
}

static void prueba_no_separables(void) {
    // Casos conocidos: con un gris, el tono y la saturación no aportan nada.
    const float gris_05[3] = {0.5f, 0.5f, 0.5f};
    const float gris_04[3] = {0.4f, 0.4f, 0.4f};
    const float rojo[3] = {1.f, 0.f, 0.f};
    const float negro[3] = {0.f, 0.f, 0.f};
    const float blanco[3] = {1.f, 1.f, 1.f};
    const float fondo[3] = {0.2f, 0.4f, 0.6f};
    // Lum(0.2, 0.4, 0.6) = 0.06 + 0.236 + 0.066 = 0.362.
    const double gris_0362[3] = {0.362, 0.362, 0.362};
    const double gris_0500[3] = {0.5, 0.5, 0.5};
    const double negro3[3] = {0.0, 0.0, 0.0};
    const double blanco3[3] = {1.0, 1.0, 1.0};

    espera_color(TRANS_TONO, gris_05, rojo, gris_0500, "Hue(gris, rojo) = gris");
    espera_color(TRANS_TONO, fondo, gris_04, gris_0362,
                 "Hue(fondo, gris) = gris con la luminancia del fondo");
    espera_color(TRANS_SATURACION, fondo, gris_04, gris_0362,
                 "Saturation(fondo, gris) = gris con la luminancia del fondo");
    espera_color(TRANS_COLOR, fondo, gris_04, gris_0362,
                 "Color(fondo, gris) = gris con la luminancia del fondo");
    espera_color(TRANS_LUMINOSIDAD, negro, blanco, blanco3,
                 "Luminosity(negro, blanco) = blanco");
    espera_color(TRANS_COLOR, blanco, negro, blanco3,
                 "Color(blanco, negro) = blanco");
    espera_color(TRANS_LUMINOSIDAD, blanco, negro, negro3,
                 "Luminosity(blanco, negro) = negro");

    // Invariantes de la especificación, por modo:
    //   Hue:        SetLum(SetSat(Cs, Sat(Cb)), Lum(Cb)) -> saturación y luminancia del fondo
    //   Saturation: SetLum(SetSat(Cb, Sat(Cs)), Lum(Cb)) -> saturación de la fuente, luminancia del fondo
    //   Color:      SetLum(Cs, Lum(Cb))                 -> tono y saturación de la fuente, luminancia del fondo
    //   Luminosity: SetLum(Cb, Lum(Cs))                 -> tono y saturación del fondo, luminancia de la fuente
    // Los pares están elegidos para que ningún modo recorte (si recortara, la
    // saturación y el tono pueden cambiar y solo se comprueba la luminancia).
    static const float pares[][6] = {
        // fondo (3) y fuente (3)
        {0.2f, 0.4f, 0.6f, 0.9f, 0.3f, 0.1f},
        {0.1f, 0.5f, 0.3f, 0.5f, 0.3f, 0.4f},
        {0.7f, 0.2f, 0.4f, 0.3f, 0.8f, 0.6f},
    };
    for (size_t i = 0; i < sizeof pares / sizeof pares[0]; i++) {
        const float *f = pares[i];
        const float *s = pares[i] + 3;
        for (int m = TRANS_TONO; m < TRANS_MODO_N; m++) {
            ModoFusion modo = (ModoFusion)m;
            float salida[3];
            char que[96];
            trans_fusion_color(modo, f, s, salida);

            // La luminancia del resultado es la que fija la especificación en
            // cada modo; ClipColor la conserva también al recortar.
            double lf = luminancia(f);
            double ls = luminancia(s);
            double lo = luminancia(salida);
            snprintf(que, sizeof que, "%s: luminancia", trans_nombre_modo(modo));
            if (modo == TRANS_LUMINOSIDAD) {
                casi_igual(lo, ls, TOL_FLOTANTE, que);
            } else {
                casi_igual(lo, lf, TOL_FLOTANTE, que);
            }

            if (!interior(salida)) continue;
            double ps[3] = {0.0, 0.0, 0.0};
            double pe[3] = {0.0, 0.0, 0.0};
            patron_tono(salida, ps);
            switch (modo) {
                case TRANS_TONO:
                    casi_igual(saturacion(salida), saturacion(f), TOL_FLOTANTE,
                               "Hue: saturación del fondo");
                    patron_tono(s, pe);
                    for (int c = 0; c < 3; c++) {
                        casi_igual(ps[c], pe[c], TOL_FLOTANTE, "Hue: tono de la fuente");
                    }
                    break;
                case TRANS_SATURACION:
                    casi_igual(saturacion(salida), saturacion(s), TOL_FLOTANTE,
                               "Saturation: saturación de la fuente");
                    patron_tono(f, pe);
                    for (int c = 0; c < 3; c++) {
                        casi_igual(ps[c], pe[c], TOL_FLOTANTE,
                                   "Saturation: tono del fondo");
                    }
                    break;
                case TRANS_COLOR:
                    casi_igual(saturacion(salida), saturacion(s), TOL_FLOTANTE,
                               "Color: saturación de la fuente");
                    patron_tono(s, pe);
                    for (int c = 0; c < 3; c++) {
                        casi_igual(ps[c], pe[c], TOL_FLOTANTE, "Color: tono de la fuente");
                    }
                    break;
                case TRANS_LUMINOSIDAD:
                    casi_igual(saturacion(salida), saturacion(f), TOL_FLOTANTE,
                               "Luminosity: saturación del fondo");
                    patron_tono(f, pe);
                    for (int c = 0; c < 3; c++) {
                        casi_igual(ps[c], pe[c], TOL_FLOTANTE,
                                   "Luminosity: tono del fondo");
                    }
                    break;
                default:
                    break;
            }
        }
    }
}

// ------------------------------------------------------------------ composición

static void pon_8(LienzoTrans *l, int x, int y, int r, int g, int b, int a) {
    uint8_t *p = l->datos + (ptrdiff_t)y * l->zancada + (ptrdiff_t)x * 4;
    p[0] = (uint8_t)r;
    p[1] = (uint8_t)g;
    p[2] = (uint8_t)b;
    p[3] = (uint8_t)a;
}

static const uint8_t *pixel_8(const LienzoTrans *l, int x, int y) {
    return l->datos + (ptrdiff_t)y * l->zancada + (ptrdiff_t)x * 4;
}

static void pon_f(LienzoF *l, int x, int y, float r, float g, float b, float a) {
    float *p = l->datos + (ptrdiff_t)y * l->zancada + (ptrdiff_t)x * 4;
    p[0] = r;
    p[1] = g;
    p[2] = b;
    p[3] = a;
}

static const float *pixel_f(const LienzoF *l, int x, int y) {
    return l->datos + (ptrdiff_t)y * l->zancada + (ptrdiff_t)x * 4;
}

// Fórmula general (11.4.6), con Cs y Cb sin premultiplicar:
//   C = (1 - ab)·as·Cs + ab·as·B(Cb, Cs) + (1 - as)·ab·Cb
//   a = as + ab·(1 - as)
static void prueba_composicion_float(void) {
    LienzoF destino, fuente;
    comprueba(lienzof_inicia(&destino, 1, 1), "composición float: destino");
    comprueba(lienzof_inicia(&fuente, 1, 1), "composición float: fuente");
    if (!lienzof_valido(&destino) || !lienzof_valido(&fuente)) {
        lienzof_libera(&destino);
        lienzof_libera(&fuente);
        return;
    }

    // Caso A: Multiply, ab = as = 0.5, Cb = (0.2, 0.4, 0.6), Cs = (0.8, 0.6, 0.4).
    //   B = (0.16, 0.24, 0.24)
    //   C = 0.25·Cs + 0.25·Cb + 0.25·B = (0.29, 0.31, 0.31),  a = 0.75
    pon_f(&destino, 0, 0, 0.1f, 0.2f, 0.3f, 0.5f);
    pon_f(&fuente, 0, 0, 0.4f, 0.3f, 0.2f, 0.5f);
    trans_mezcla_f(&destino, &fuente, 0, 0, TRANS_MULTIPLICAR, 1.f, NULL);
    const double esperado_a[4] = {0.29, 0.31, 0.31, 0.75};
    for (int c = 0; c < 4; c++) {
        casi_igual(pixel_f(&destino, 0, 0)[c], esperado_a[c], TOL_FLOTANTE,
                   "composición float: Multiply con alfa");
    }

    // Caso B: Normal con alfa 0.5 y máscara 51 (0.2), todo 0.25 premultiplicado
    // (Cb = Cs = 0.5, ab = as = 0.5):
    //   f = 0.5·0.2 = 0.1;  s' = 0.025;  as' = 0.05
    //   C = s' + d·(1 - as') = 0.025 + 0.25·0.95 = 0.2625
    //   a = as' + ab·(1 - as') = 0.05 + 0.5·0.95 = 0.525
    uint8_t gris = 51;
    MascaraSuave mascara = {1, 1, 1, &gris};
    pon_f(&destino, 0, 0, 0.25f, 0.25f, 0.25f, 0.5f);
    pon_f(&fuente, 0, 0, 0.25f, 0.25f, 0.25f, 0.5f);
    trans_mezcla_f(&destino, &fuente, 0, 0, TRANS_NORMAL, 0.5f, &mascara);
    const double esperado_b[4] = {0.2625, 0.2625, 0.2625, 0.525};
    for (int c = 0; c < 4; c++) {
        casi_igual(pixel_f(&destino, 0, 0)[c], esperado_b[c], TOL_FLOTANTE,
                   "composición float: alfa y máscara");
    }

    lienzof_libera(&destino);
    lienzof_libera(&fuente);
}

static void prueba_composicion_8(void) {
    LienzoTrans destino, fuente;
    comprueba(lienzo_inicia(&destino, 1, 1), "composición 8: destino");
    comprueba(lienzo_inicia(&fuente, 1, 1), "composición 8: fuente");
    if (!lienzo_valido(&destino) || !lienzo_valido(&fuente)) {
        lienzo_libera(&destino);
        lienzo_libera(&fuente);
        return;
    }

    // Caso A: destino y fuente con alfa 128 y color 64, máscara 51, alfa 1, Normal.
    //   Exacto: s' = 0.25·0.2 = 0.05, as' = 0.5·0.2 = 0.1
    //           C = s' + d·(1 - as') = 0.275;  a = as' + ab·(1 - as') = 0.55
    uint8_t gris = 51;
    MascaraSuave mascara = {1, 1, 1, &gris};
    pon_8(&destino, 0, 0, 64, 64, 64, 128);
    pon_8(&fuente, 0, 0, 64, 64, 64, 128);
    trans_mezcla(&destino, &fuente, 0, 0, TRANS_NORMAL, 1.f, &mascara);
    const double esperado_a[4] = {0.275, 0.275, 0.275, 0.55};
    for (int c = 0; c < 4; c++) {
        casi_igual(pixel_8(&destino, 0, 0)[c] / 255.0, esperado_a[c],
                   TOL_8BITS_COMPUESTA, "composición 8: máscara");
    }

    // Caso B: lo mismo con alfa 0.5.
    //   Exacto: f = 0.5·0.2 = 0.1;  s' = 0.025;  as' = 0.05
    //           C = s' + d·(1 - as') = 0.2625;  a = as' + ab·(1 - as') = 0.525
    // Encadena la escala por alfa y máscara y la composición: 2/255.
    pon_8(&destino, 0, 0, 64, 64, 64, 128);
    pon_8(&fuente, 0, 0, 64, 64, 64, 128);
    trans_mezcla(&destino, &fuente, 0, 0, TRANS_NORMAL, 0.5f, &mascara);
    const double esperado_b[4] = {0.2625, 0.2625, 0.2625, 0.525};
    for (int c = 0; c < 4; c++) {
        casi_igual(pixel_8(&destino, 0, 0)[c] / 255.0, esperado_b[c],
                   TOL_8BITS_COMPUESTA, "composición 8: alfa y máscara");
    }

    // Máscara 0: no cambia nada.
    uint8_t cero = 0;
    MascaraSuave nada = {1, 1, 1, &cero};
    pon_8(&destino, 0, 0, 64, 64, 64, 128);
    pon_8(&fuente, 0, 0, 64, 64, 64, 128);
    trans_mezcla(&destino, &fuente, 0, 0, TRANS_MULTIPLICAR, 1.f, &nada);
    const uint8_t *p = pixel_8(&destino, 0, 0);
    comprueba(p[0] == 64 && p[1] == 64 && p[2] == 64 && p[3] == 128,
              "composición 8: máscara 0 no cambia nada");

    // Fuente transparente (alfa 0 y color 0 premultiplicado): el destino no cambia.
    pon_8(&destino, 0, 0, 64, 64, 64, 128);
    pon_8(&fuente, 0, 0, 0, 0, 0, 0);
    trans_mezcla(&destino, &fuente, 0, 0, TRANS_MULTIPLICAR, 1.f, NULL);
    p = pixel_8(&destino, 0, 0);
    comprueba(p[0] == 64 && p[1] == 64 && p[2] == 64 && p[3] == 128,
              "composición 8: fuente transparente no cambia nada");

    // Alfa 0: no cambia nada.
    pon_8(&destino, 0, 0, 64, 64, 64, 128);
    pon_8(&fuente, 0, 0, 255, 0, 0, 255);
    trans_mezcla(&destino, &fuente, 0, 0, TRANS_NORMAL, 0.f, NULL);
    p = pixel_8(&destino, 0, 0);
    comprueba(p[0] == 64 && p[1] == 64 && p[2] == 64 && p[3] == 128,
              "composición 8: alfa 0 no cambia nada");

    // Con fondo y fuente opacos, la fórmula general se reduce a B(Cb, Cs). Los
    // colores son bytes exactos para que la única diferencia con
    // trans_fusion_color sea el redondeo de la tabla (<= 0.5): 1/255 basta.
    const float cb[3] = {51.f / 255.f, 128.f / 255.f, 204.f / 255.f};
    const float cs[3] = {179.f / 255.f, 77.f / 255.f, 26.f / 255.f};
    const int cb8[3] = {51, 128, 204};
    const int cs8[3] = {179, 77, 26};
    for (int m = 0; m < TRANS_MODO_N; m++) {
        pon_8(&destino, 0, 0, cb8[0], cb8[1], cb8[2], 255);
        pon_8(&fuente, 0, 0, cs8[0], cs8[1], cs8[2], 255);
        trans_mezcla(&destino, &fuente, 0, 0, (ModoFusion)m, 1.f, NULL);
        float b[3];
        trans_fusion_color((ModoFusion)m, cb, cs, b);
        p = pixel_8(&destino, 0, 0);
        for (int c = 0; c < 3; c++) {
            casi_igual(p[c] / 255.0, b[c], TOL_8BITS, "opaco: B(Cb, Cs)");
        }
        casi_igual(p[3], 255.0, 0.0, "opaco: alfa");
    }

    lienzo_libera(&destino);
    lienzo_libera(&fuente);
}

// La máscara suave se alinea con el origen de la fuente (11.6.5.2), no con el
// destino: con la fuente en x = 1, una máscara de 1x1 cubre su píxel 0.
static void prueba_mascara_alineada(void) {
    LienzoTrans destino, fuente;
    comprueba(lienzo_inicia(&destino, 3, 1), "máscara alineada: destino");
    comprueba(lienzo_inicia(&fuente, 2, 1), "máscara alineada: fuente");
    if (!lienzo_valido(&destino) || !lienzo_valido(&fuente)) {
        lienzo_libera(&destino);
        lienzo_libera(&fuente);
        return;
    }
    pon_8(&fuente, 0, 0, 255, 255, 255, 255);
    pon_8(&fuente, 1, 0, 255, 255, 255, 255);
    uint8_t gris = 255;
    MascaraSuave mascara = {1, 1, 1, &gris};
    trans_mezcla(&destino, &fuente, 1, 0, TRANS_NORMAL, 1.f, &mascara);
    const uint8_t *p0 = pixel_8(&destino, 0, 0);
    const uint8_t *p1 = pixel_8(&destino, 1, 0);
    const uint8_t *p2 = pixel_8(&destino, 2, 0);
    comprueba(p1[0] == 255 && p1[1] == 255 && p1[2] == 255 && p1[3] == 255,
              "máscara alineada: cubre el píxel 0 de la fuente, en x = 1");
    comprueba(p2[0] == 0 && p2[3] == 0,
              "máscara alineada: el píxel 1 de la fuente queda fuera de la máscara");
    comprueba(p0[0] == 0 && p0[3] == 0, "máscara alineada: antes de la fuente no hay nada");
    lienzo_libera(&destino);
    lienzo_libera(&fuente);
}

// ------------------------------------------------------------------ main

int main(void) {
    prueba_separables();
    prueba_no_separables();
    prueba_composicion_float();
    prueba_composicion_8();
    prueba_mascara_alineada();
    printf("%d comprobaciones, %d fallos\n", total, fallos);
    return fallos == 0 ? 0 : 1;
}

// ------------------------------------------------------------------ cobertura
//
// Casos cubiertos:
// - Los doce modos separables de la tabla 136 con sus casos conocidos:
//   Multiply con 0 y 1, Screen con 0 y 1, Difference con iguales, HardLight
//   con 0, 1 y 0.5, ColorDodge con fondo 0 y fuente 1, ColorBurn con fondo 1 y
//   fuente 0, SoftLight con fuente 0.5, 0 y 1, Overlay, Darken, Lighten,
//   Exclusion y Normal.
// - Overlay(Cb, Cs) = HardLight(Cs, Cb) en una rejilla 11x11.
// - Los cuatro modos no separables: casos conocidos con grises y las
//   invariantes de la especificación (Hue: saturación y luminancia del fondo y
//   tono de la fuente; Saturation: saturación de la fuente, luminancia y tono
//   del fondo; Color: saturación y tono de la fuente y luminancia del fondo;
//   Luminosity: saturación y tono del fondo y luminancia de la fuente) sobre
//   tres pares de colores que no se recortan.
// - La fórmula general 11.4.6 con alfa de fuente y fondo, en coma flotante y
//   en 8 bits, y con máscara suave, con los valores calculados a mano.
// - La máscara se alinea con el origen de la fuente.
// - Con fondo y fuente opacos, los 8 bits de los dieciséis modos coinciden con
//   trans_fusion_color.
//
// Queda sin verificar:
// - La ruta NEON (necesita AArch64 y -DTRANS_PRUEBAS).
// - Los modos no separables cuando ClipColor recorta: ahí la saturación y el
//   tono de la especificación no se conservan tal cual.
// - El redondeo exacto de las tablas de 256x256 más allá de los casos conocidos
//   y de la comparación con la ruta float.
// - Grupos de transparencia (EntrePaso), /AIS, /ca y /CA (trans_opacidad) y
//   trans_mascara_suave: los cubre test_trans.c.
// - Máscaras de más de un píxel o desalineadas en y (en x sí se comprueba la
//   alineación con el origen de la fuente).
// - Rendimiento.
