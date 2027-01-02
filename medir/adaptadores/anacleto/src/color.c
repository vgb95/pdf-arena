// Espacios de color de PDF y conversión a RGB.
//
// Ataca al fractal, la malla y el abismo: en esas páginas se convierten
// millones de muestras. Todo lo caro se prepara una vez y queda en tablas de
// 256 entradas como mucho: cada Indexed y cada función de tinte se convierten
// a 8 bits por componente, y después convertir un píxel es multiplicar y
// buscar.
//
// No incluye anacleto.h a propósito: no depende del rasterizador y debe
// compilarse solo, también antes de que pdf.h exista.

#include "color.h"

#include <math.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define COLOR_MAX 64  // componentes que se manejan en la pila
#define CAL_TABLA 256 // entradas de las tablas de CalGray y CalRGB
// Anidamiento máximo de funciones PDF (un tipo 3 dentro de otro): una función
// hostil puede encadenarse o contenerse a sí misma, y la pila no es infinita.
#define FUNCION_PROFUNDIDAD_MAX 16
// Nodos máximos al construir un árbol de funciones: un DAG hostil (la misma
// subfunción referenciada muchas veces por nivel) se expandiría de forma
// exponencial aunque no haya ciclos.
#define FUNCION_NODOS_MAX 1024

// ------------------------------------------------------------------ funciones tipo 4

#ifdef ANA_COLOR_CON_PDF
static ColorFunc4 g_func4;
static void *g_func4_ctx;
#endif

void color_funcion4(ColorFunc4 fn, void *ctx) {
#ifdef ANA_COLOR_CON_PDF
    g_func4 = fn;
    g_func4_ctx = ctx;
#else
    (void)fn;
    (void)ctx;
#endif
}

// ------------------------------------------------------------------ conversión

// XYZ (D65) a sRGB lineal; el recorte a la gama se hace al cuantizar.
static void xyz_a_rgb(const float xyz[3], float *rgb) {
    rgb[0] = 3.2406f * xyz[0] - 1.5372f * xyz[1] - 0.4986f * xyz[2];
    rgb[1] = -0.9689f * xyz[0] + 1.8758f * xyz[1] + 0.0415f * xyz[2];
    rgb[2] = 0.0557f * xyz[0] - 0.2040f * xyz[1] + 1.0570f * xyz[2];
}

// XYZ del blanco del espacio adaptado al D65 que espera la matriz sRGB.
static void xyz_a_rgb_espacio(const ColorEspacio *cs, const float xyz[3], float *rgb) {
    float x[3];
    x[0] = cs->adaptacion[0] * xyz[0] + cs->adaptacion[1] * xyz[1] + cs->adaptacion[2] * xyz[2];
    x[1] = cs->adaptacion[3] * xyz[0] + cs->adaptacion[4] * xyz[1] + cs->adaptacion[5] * xyz[2];
    x[2] = cs->adaptacion[6] * xyz[0] + cs->adaptacion[7] * xyz[1] + cs->adaptacion[8] * xyz[2];
    xyz_a_rgb(x, rgb);
}

// DeviceCMYK a sRGB usando las esquinas U.S. Web Coated (SWOP) v2.
static void cmyk_a_rgb(const float *e, float *rgb) {
    color_cmyk_a_rgb(e[0], e[1], e[2], e[3], rgb);
}

// Componentes de la entrada que convertir() puede llegar a leer de e: los del
// espacio y, en ICCBased, los de su alternativo, que recorre la misma entrada.
// Sirve para limpiar solo esa cola en vez de los COLOR_MAX de la pila.
static int componentes_leidos(const ColorEspacio *cs) {
    int leidos = 0;
    int profundidad = 0;
    while (cs && profundidad++ <= 16) {
        int lee;
        if (cs->tipo == CE_ICCBASED && cs->base) {
            cs = cs->base;
            continue;
        }
        switch (cs->tipo) {
        case CE_RGB:
        case CE_CALRGB:
        case CE_LAB:
            lee = 3;
            break;
        case CE_CMYK:
            lee = 4;
            break;
        case CE_ICCBASED:
            // Sin alternativo, /N decide entre gris, RGB y CMYK; con 2 o 3
            // componentes se leen los tres primeros.
            lee = cs->n == 1 ? 1 : cs->n >= 4 ? 4 : 3;
            break;
        default:
            lee = cs->n;
            break;
        }
        if (lee > leidos) leidos = lee;
        break;
    }
    return leidos > COLOR_MAX ? COLOR_MAX : leidos;
}

// Tabla de 256 valores de CalGray/CalRGB evaluada en x, interpolando entre
// entradas. Fuera de 0..1 devuelve los extremos.
static float cal_evalua(const float *tabla, float x) {
    float p, f;
    int k;
    if (!(x > 0.0f)) return tabla[0];
    if (x >= 1.0f) return tabla[CAL_TABLA - 1];
    p = x * (float)(CAL_TABLA - 1);
    k = (int)p;
    if (k >= CAL_TABLA - 1) return tabla[CAL_TABLA - 1];
    f = p - (float)k;
    return tabla[k] + f * (tabla[k + 1] - tabla[k]);
}

// Transferencia OETF de sRGB lineal a sRGB (IEC 61966-2-1).
static void lineal_a_srgb(float *rgb) {
    int i;
    for (i = 0; i < 3; i++) {
        float c = rgb[i];
        if (!(c > 0.0f)) rgb[i] = 0.0f;
        else if (c <= 0.0031308f) rgb[i] = 12.92f * c;
        else rgb[i] = 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
    }
}

// Convierte un color a componentes RGB 0..1, recorriendo el espacio base si lo
// hay. `profundidad` corta cadenas cíclicas construidas a mano.
static void convertir(const ColorEspacio *cs, const float *e, float *rgb, int profundidad) {
    int i, j;
    rgb[0] = rgb[1] = rgb[2] = 0.0f;
    if (!cs || profundidad > 16) return;
    switch (cs->tipo) {
    case CE_GRAY:
        rgb[0] = rgb[1] = rgb[2] = e[0];
        break;
    case CE_RGB:
        rgb[0] = e[0];
        rgb[1] = e[1];
        rgb[2] = e[2];
        break;
    case CE_CMYK:
        cmyk_a_rgb(e, rgb);
        break;
    case CE_CALGRAY: {
        float a = e[0];
        float xyz[3];
        if (cs->tabla_cal && a <= 1.0f) {
            a = cal_evalua(cs->tabla_cal, a);
        } else {
            float n = cs->negro[0];
            if (a < n) a = 0.0f;
            else if (n < 1.0f) a = (a - n) / (1.0f - n);
            a = a > 0.0f ? powf(a, cs->gamma[0]) : 0.0f;
        }
        xyz[0] = cs->blanco[0] * a;
        xyz[1] = cs->blanco[1] * a;
        xyz[2] = cs->blanco[2] * a;
        xyz_a_rgb_espacio(cs, xyz, rgb);
        lineal_a_srgb(rgb);
        break;
    }
    case CE_CALRGB: {
        float comp[3];
        float xyz[3];
        for (i = 0; i < 3; i++) {
            if (cs->tabla_cal) {
                comp[i] = cal_evalua(cs->tabla_cal + i * CAL_TABLA, e[i]);
            } else {
                float v = e[i];
                float n = cs->negro[i];
                if (!(v > 0.0f)) v = 0.0f;
                else if (v > 1.0f) v = 1.0f;
                if (v < n) v = 0.0f;
                else if (n < 1.0f) v = (v - n) / (1.0f - n);
                comp[i] = powf(v, cs->gamma[i]);
            }
        }
        xyz[0] = cs->matriz[0] * comp[0] + cs->matriz[3] * comp[1] + cs->matriz[6] * comp[2];
        xyz[1] = cs->matriz[1] * comp[0] + cs->matriz[4] * comp[1] + cs->matriz[7] * comp[2];
        xyz[2] = cs->matriz[2] * comp[0] + cs->matriz[5] * comp[1] + cs->matriz[8] * comp[2];
        xyz_a_rgb_espacio(cs, xyz, rgb);
        lineal_a_srgb(rgb);
        break;
    }
    case CE_LAB: {
        const float epsilon = 216.0f / 24389.0f;
        const float kappa = 24389.0f / 27.0f;
        float l = e[0];
        float a = e[1];
        float b = e[2];
        float fy, fx, fz, xr, yr, zr;
        float xyz[3];
        if (!(l > 0.0f)) l = 0.0f;
        else if (l > 100.0f) l = 100.0f;
        if (a < cs->rango[0]) a = cs->rango[0];
        else if (a > cs->rango[1]) a = cs->rango[1];
        if (b < cs->rango[2]) b = cs->rango[2];
        else if (b > cs->rango[3]) b = cs->rango[3];
        fy = (l + 16.0f) / 116.0f;
        fx = fy + a / 500.0f;
        fz = fy - b / 200.0f;
        xr = fx * fx * fx > epsilon ? fx * fx * fx : (116.0f * fx - 16.0f) / kappa;
        yr = fy * fy * fy > epsilon ? fy * fy * fy : (116.0f * fy - 16.0f) / kappa;
        zr = fz * fz * fz > epsilon ? fz * fz * fz : (116.0f * fz - 16.0f) / kappa;
        xyz[0] = xr * cs->blanco[0];
        xyz[1] = yr * cs->blanco[1];
        xyz[2] = zr * cs->blanco[2];
        xyz_a_rgb_espacio(cs, xyz, rgb);
        lineal_a_srgb(rgb);
        break;
    }
    case CE_INDEXADO: {
        int idx, necesarios;
        float comp[COLOR_MAX];
        if (!cs->base || !cs->consulta) break;
        if (!(e[0] > 0.0f)) idx = 0;
        else if (e[0] >= (float)cs->hival) idx = cs->hival;
        else idx = (int)(e[0] + 0.5f);
        // Solo se rellena lo que la base puede leer: la consulta cubre n_base
        // componentes y lo que falte vale 0, no basura.
        necesarios = componentes_leidos(cs->base);
        for (j = 0; j < necesarios; j++)
            comp[j] = j < cs->n_base
                          ? (float)cs->consulta[(size_t)idx * (size_t)cs->n_base + (size_t)j] /
                                255.0f
                          : 0.0f;
        if (cs->base->tipo == CE_LAB) {
            comp[0] *= 100.0f;
            comp[1] = cs->base->rango[0] + comp[1] * (cs->base->rango[1] - cs->base->rango[0]);
            comp[2] = cs->base->rango[2] + comp[2] * (cs->base->rango[3] - cs->base->rango[2]);
        }
        convertir(cs->base, comp, rgb, profundidad + 1);
        break;
    }
    case CE_ICCBASED:
        // El perfil no se interpreta: manda /Alternate y, sin él, el número de
        // componentes (/N) decide entre gris, RGB y CMYK.
        if (cs->base) {
            convertir(cs->base, e, rgb, profundidad + 1);
        } else if (cs->n == 1) {
            rgb[0] = rgb[1] = rgb[2] = e[0];
        } else if (cs->n >= 4) {
            cmyk_a_rgb(e, rgb);
        } else {
            rgb[0] = e[0];
            rgb[1] = e[1];
            rgb[2] = e[2];
        }
        break;
    case CE_SEPARATION:
    case CE_DEVICEN: {
        float tinta[COLOR_MAX];
        int salida = cs->n_tinte < COLOR_MAX ? cs->n_tinte : COLOR_MAX;
        for (j = 0; j < COLOR_MAX; j++) tinta[j] = 0.0f;
        if (cs->tinte) {
            if (!cs->tinte(cs->tinte_ctx, cs->n, e, salida, tinta))
                for (j = 0; j < COLOR_MAX; j++) tinta[j] = 0.0f;
        } else {
            for (j = 0; j < salida; j++) {
                int origen = j < cs->n ? j : cs->n - 1;
                tinta[j] = origen >= 0 ? e[origen] : 0.0f;
            }
        }
        if (cs->base) convertir(cs->base, tinta, rgb, profundidad + 1);
        else rgb[0] = rgb[1] = rgb[2] = tinta[0];
        break;
    }
    default:
        break;
    }
}

// Rellena la tabla de 256 colores RGB de los espacios de un componente. La
// clave es el componente por 255 (o el índice tal cual en Indexed).
static void preparar_tabla1(ColorEspacio *cs) {
    uint8_t *tabla;
    int k;
    if (!cs || cs->n != 1) return;
    // La tabla rápida solo cubre los índices 0..255: con un Indexed de hival
    // mayor, color_convertir_uno recortaría el índice y nunca llegaría al
    // camino general. Sin tabla, ese camino sí se usa.
    if (cs->tipo == CE_INDEXADO && cs->hival > 255) return;
    tabla = malloc(256 * 3);
    if (!tabla) return;
    cs->escala1 = cs->tipo == CE_INDEXADO ? 1.0f : 255.0f;
    for (k = 0; k < 256; k++) {
        // El array va completo: al recorrer la base se pueden leer más
        // componentes de los que entran por esta tabla.
        float e[COLOR_MAX];
        float rgb[3];
        int c;
        for (c = 0; c < COLOR_MAX; c++) e[c] = 0.0f;
        e[0] = cs->tipo == CE_INDEXADO ? (float)k : (float)k / 255.0f;
        convertir(cs, e, rgb, 0);
        tabla[3 * k] = color_byte(rgb[0]);
        tabla[3 * k + 1] = color_byte(rgb[1]);
        tabla[3 * k + 2] = color_byte(rgb[2]);
    }
    if (cs->tipo == CE_SEPARATION || cs->tipo == CE_DEVICEN) {
        // Si la función de tinte tiene saltos bruscos (p. ej. ramas if/ifelse
        // en una función tipo 4), cuantizar el tinte a k/255 puede cruzar el
        // umbral (0.5 * 255 = 127.5 -> 128/255 > 0.5). Sin tabla1 se evalúa el
        // tinte exacto.
        for (k = 0; k < 255; k++) {
            int c;
            for (c = 0; c < 3; c++) {
                if (abs((int)tabla[3 * (k + 1) + c] - (int)tabla[3 * k + c]) > 16) {
                    free(tabla);
                    free(cs->tabla1);
                    cs->tabla1 = NULL;
                    return;
                }
            }
        }
    }
    free(cs->tabla1);
    cs->tabla1 = tabla;
}

// Tabla de la parte no lineal de CalGray y CalRGB: punto negro, recorte y
// gamma, 256 entradas por componente. Se prepara al crear el espacio porque
// estos espacios convierten millones de muestras; después cada componente es
// una búsqueda interpolada en vez de un powf.
static void preparar_tabla_cal(ColorEspacio *cs) {
    float *tabla;
    int c, k;
    if (!cs || (cs->tipo != CE_CALGRAY && cs->tipo != CE_CALRGB)) return;
    tabla = malloc((size_t)cs->n * CAL_TABLA * sizeof *tabla);
    if (!tabla) return;
    for (c = 0; c < cs->n; c++) {
        float n = cs->negro[c];
        float g = cs->gamma[c];
        for (k = 0; k < CAL_TABLA; k++) {
            float v = (float)k / (float)(CAL_TABLA - 1);
            if (v < n) v = 0.0f;
            else if (n < 1.0f) v = (v - n) / (1.0f - n);
            // CalGray protege el 0 (powf(0, 0) daría 1); CalRGB hace el
            // cálculo directo tal cual.
            if (cs->tipo == CE_CALGRAY && !(v > 0.0f)) tabla[c * CAL_TABLA + k] = 0.0f;
            else tabla[c * CAL_TABLA + k] = powf(v, g);
        }
    }
    free(cs->tabla_cal);
    cs->tabla_cal = tabla;
}

// Adaptación cromática Bradford del blanco del espacio al D65 que espera la
// matriz sRGB. Con el blanco ya en D65 queda la identidad.
static void preparar_adaptacion(ColorEspacio *cs) {
    static const float bradford[9] = {0.8951f,  0.2664f,  -0.1614f,
                                     -0.7502f, 1.7135f,  0.0367f,
                                     0.0389f,  -0.0685f, 1.0296f};
    static const float bradford_inv[9] = {0.9869929f,  -0.1470543f, 0.1599627f,
                                         0.4323053f,  0.5183603f,  0.0492912f,
                                         -0.0085287f, 0.0400428f,  0.9684867f};
    const float d65[3] = {0.9505f, 1.0f, 1.089f};
    float src[3], dst[3], escala[3];
    int i, j, k;
    if (!cs) return;
    // Con el blanco ya en D65 se deja la identidad exacta de nuevo_espacio().
    if (cs->blanco[0] == d65[0] && cs->blanco[1] == d65[1] && cs->blanco[2] == d65[2]) return;
    for (i = 0; i < 3; i++) {
        src[i] = bradford[3 * i] * cs->blanco[0] + bradford[3 * i + 1] * cs->blanco[1] +
                 bradford[3 * i + 2] * cs->blanco[2];
        dst[i] =
            bradford[3 * i] * d65[0] + bradford[3 * i + 1] * d65[1] + bradford[3 * i + 2] * d65[2];
        escala[i] = fabsf(src[i]) > 1e-6f ? dst[i] / src[i] : 1.0f;
    }
    for (i = 0; i < 3; i++) {
        for (j = 0; j < 3; j++) {
            float v = 0.0f;
            for (k = 0; k < 3; k++)
                v += bradford_inv[3 * i + k] * escala[k] * bradford[3 * k + j];
            cs->adaptacion[3 * i + j] = v;
        }
    }
}

void color_convertir(const ColorEspacio *cs, const float *entrada, int n, uint8_t *rgb) {
    float e[COLOR_MAX];
    float res[3];
    int i, copiar, necesarios;
    if (!rgb) return;
    if (!cs) {
        rgb[0] = rgb[1] = rgb[2] = 0;
        return;
    }
    // Solo se limpia lo que convertir() puede leer; el resto de la pila no se
    // toca (antes eran 16 floats por color).
    necesarios = componentes_leidos(cs);
    copiar = cs->n;
    if (copiar > n) copiar = n;
    if (copiar > COLOR_MAX) copiar = COLOR_MAX;
    if (!entrada) copiar = 0;
    for (i = 0; i < copiar; i++) e[i] = entrada[i];
    for (; i < necesarios; i++) e[i] = 0.0f;
    convertir(cs, e, res, 0);
    rgb[0] = color_byte(res[0]);
    rgb[1] = color_byte(res[1]);
    rgb[2] = color_byte(res[2]);
}

// ------------------------------------------------------------------ construcción

static ColorEspacio *nuevo_espacio(ColorTipo tipo, int n) {
    ColorEspacio *cs = calloc(1, sizeof *cs);
    if (!cs) return NULL;
    cs->tipo = tipo;
    cs->n = n > 0 ? n : 1;
    cs->escala1 = 255.0f;
    cs->gamma[0] = cs->gamma[1] = cs->gamma[2] = 1.0f;
    cs->matriz[0] = cs->matriz[4] = cs->matriz[8] = 1.0f;
    cs->adaptacion[0] = cs->adaptacion[4] = cs->adaptacion[8] = 1.0f;
    cs->rango[0] = cs->rango[2] = -100.0f;
    cs->rango[1] = cs->rango[3] = 100.0f;
    return cs;
}

ColorEspacio *color_gray(void) {
    ColorEspacio *cs = nuevo_espacio(CE_GRAY, 1);
    preparar_tabla1(cs);
    return cs;
}

ColorEspacio *color_rgb(void) {
    return nuevo_espacio(CE_RGB, 3);
}

ColorEspacio *color_cmyk(void) {
    return nuevo_espacio(CE_CMYK, 4);
}

ColorEspacio *color_calgray(const float blanco[3], const float negro[3], float gamma) {
    ColorEspacio *cs = nuevo_espacio(CE_CALGRAY, 1);
    if (!cs) return NULL;
    if (blanco) {
        memcpy(cs->blanco, blanco, 3 * sizeof(float));
    } else {
        cs->blanco[0] = 0.9505f;
        cs->blanco[1] = 1.0f;
        cs->blanco[2] = 1.089f;
    }
    if (negro) memcpy(cs->negro, negro, 3 * sizeof(float));
    cs->gamma[0] = gamma > 0.0f ? gamma : 1.0f;
    preparar_adaptacion(cs);
    preparar_tabla1(cs);
    preparar_tabla_cal(cs);
    return cs;
}

ColorEspacio *color_calrgb(const float blanco[3], const float negro[3],
                          const float gamma[3], const float matriz[9]) {
    ColorEspacio *cs = nuevo_espacio(CE_CALRGB, 3);
    if (!cs) return NULL;
    if (blanco) {
        memcpy(cs->blanco, blanco, 3 * sizeof(float));
    } else {
        cs->blanco[0] = 0.9505f;
        cs->blanco[1] = 1.0f;
        cs->blanco[2] = 1.089f;
    }
    if (negro) memcpy(cs->negro, negro, 3 * sizeof(float));
    if (gamma) memcpy(cs->gamma, gamma, 3 * sizeof(float));
    if (matriz) memcpy(cs->matriz, matriz, 9 * sizeof(float));
    preparar_adaptacion(cs);
    preparar_tabla_cal(cs);
    return cs;
}

ColorEspacio *color_lab(const float blanco[3], float rmin, float rmax) {
    const float rango[4] = {rmin, rmax, rmin, rmax};
    return color_lab_rango(blanco, rango);
}

ColorEspacio *color_lab_rango(const float blanco[3], const float rango[4]) {
    ColorEspacio *cs = nuevo_espacio(CE_LAB, 3);
    float amin, amax, bmin, bmax;
    if (!cs) return NULL;
    if (blanco) {
        memcpy(cs->blanco, blanco, 3 * sizeof(float));
    } else {
        cs->blanco[0] = 0.9642f;
        cs->blanco[1] = 1.0f;
        cs->blanco[2] = 0.8249f;
    }
    amin = rango[0] < rango[1] ? rango[0] : rango[1];
    amax = rango[0] < rango[1] ? rango[1] : rango[0];
    bmin = rango[2] < rango[3] ? rango[2] : rango[3];
    bmax = rango[2] < rango[3] ? rango[3] : rango[2];
    cs->rango[0] = amin;
    cs->rango[1] = amax;
    cs->rango[2] = bmin;
    cs->rango[3] = bmax;
    preparar_adaptacion(cs);
    return cs;
}

ColorEspacio *color_indexado(ColorEspacio *base, int hival, const uint8_t *consulta,
                            size_t consulta_len) {
    ColorEspacio *cs;
    size_t total;
    if (hival < 0) hival = 0;
    // Límite práctico de memoria: la consulta ocupa (hival + 1) * n_base
    // bytes. La tabla rápida de 8 bits solo cubre los índices 0..255; el
    // camino general atiende el resto.
    if (hival > 65535) hival = 65535;
    cs = nuevo_espacio(CE_INDEXADO, 1);
    if (!cs) {
        color_espacio_libre(base);
        return NULL;
    }
    cs->base = base;
    cs->n_base = base ? base->n : 1;
    cs->hival = hival;
    total = ((size_t)hival + 1) * (size_t)cs->n_base;
    cs->consulta = calloc(total, 1);
    if (cs->consulta && consulta && consulta_len)
        memcpy(cs->consulta, consulta, consulta_len < total ? consulta_len : total);
    preparar_tabla1(cs);
    return cs;
}

ColorEspacio *color_iccbased(ColorEspacio *alterno, int n) {
    ColorEspacio *cs;
    if (n <= 0) n = alterno ? alterno->n : 3;
    cs = nuevo_espacio(CE_ICCBASED, n);
    if (!cs) {
        color_espacio_libre(alterno);
        return NULL;
    }
    cs->base = alterno;
    cs->n_base = alterno ? alterno->n : n;
    preparar_tabla1(cs);
    return cs;
}

ColorEspacio *color_separation(ColorEspacio *alterno, ColorFuncion tinte, void *ctx) {
    ColorEspacio *cs = nuevo_espacio(CE_SEPARATION, 1);
    if (!cs) {
        color_espacio_libre(alterno);
        return NULL;
    }
    cs->base = alterno;
    cs->n_base = alterno ? alterno->n : 1;
    cs->n_tinte = alterno ? alterno->n : 1;
    if (cs->n_tinte > COLOR_MAX) cs->n_tinte = COLOR_MAX;
    cs->tinte = tinte;
    cs->tinte_ctx = ctx;
    preparar_tabla1(cs);
    return cs;
}

ColorEspacio *color_devicen(ColorEspacio *alterno, int n, ColorFuncion tinte, void *ctx) {
    ColorEspacio *cs;
    if (n < 1) n = 1;
    if (n > COLOR_MAX) n = COLOR_MAX;
    cs = nuevo_espacio(CE_DEVICEN, n);
    if (!cs) {
        color_espacio_libre(alterno);
        return NULL;
    }
    cs->base = alterno;
    cs->n_base = alterno ? alterno->n : 1;
    cs->n_tinte = alterno ? alterno->n : 1;
    if (cs->n_tinte > COLOR_MAX) cs->n_tinte = COLOR_MAX;
    cs->tinte = tinte;
    cs->tinte_ctx = ctx;
    preparar_tabla1(cs);
    return cs;
}

int color_componentes(const ColorEspacio *cs) {
    return cs ? cs->n : 0;
}

// ------------------------------------------------------------------ lectura de PDF

#ifdef ANA_COLOR_CON_PDF

// Único punto de contacto con el analizador. pdf.h ofrece:
//
//   PdfTipo       pdf_tipo(const PdfObj *);
//   const PdfObj *pdf_resolver(PdfDoc *, const PdfObj *);
//   const PdfObj *pdf_dict_get(const PdfObj *, const char *clave);
//   const PdfObj *pdf_array_get(const PdfObj *, int i);
//   int            pdf_array_len(const PdfObj *);
//   double         pdf_num(const PdfObj *, double por_defecto);
//   const char    *pdf_nombre(const PdfObj *);
//   const uint8_t *pdf_cadena(const PdfObj *, size_t *n);
//   const uint8_t *pdf_stream(const PdfObj *, size_t *n);
//
// con las constantes PDF_ARRAY, PDF_DICT, PDF_STREAM, PDF_NOMBRE, PDF_NUM,
// PDF_BOOL y PDF_CADENA. pdf_dict_get también mira el diccionario de un flujo.
// El documento solo entra en pdf_resolver.

static const PdfObj *obj_clave(PdfDoc *d, const PdfObj *o, const char *clave) {
    const PdfObj *v;
    if (!o) return NULL;
    o = pdf_resolver(d, o);
    if (!o) return NULL;
    v = pdf_dict_get(o, clave);
    return v ? pdf_resolver(d, v) : NULL;
}

static const PdfObj *obj_indice(PdfDoc *d, const PdfObj *o, int i) {
    const PdfObj *v;
    if (!o) return NULL;
    o = pdf_resolver(d, o);
    if (!o) return NULL;
    v = pdf_array_get(o, i);
    return v ? pdf_resolver(d, v) : NULL;
}

static int obj_nombre_p(const PdfObj *o) {
    return o && pdf_tipo(o) == PDF_NOMBRE;
}

static const char *obj_nombre(const PdfObj *o) {
    return o ? pdf_nombre(o) : NULL;
}

static int obj_numero_p(const PdfObj *o) {
    return o && pdf_tipo(o) == PDF_NUM;
}

static double obj_numero(const PdfObj *o) {
    return o ? pdf_num(o, 0.0) : 0.0;
}

static int obj_array_p(const PdfObj *o) {
    return o && pdf_tipo(o) == PDF_ARRAY;
}

static int obj_largo(const PdfObj *o) {
    return o ? pdf_array_len(o) : 0;
}

// Bytes de una cadena o de un flujo. Si *propio queda no nulo, el llamador debe
// liberarlo con free() (flujo decodificado por pdf_stream).
static const uint8_t *obj_bytes(const PdfObj *o, size_t *n, uint8_t **propio) {
    size_t largo = 0;
    const uint8_t *datos;
    if (n) *n = 0;
    if (propio) *propio = NULL;
    if (!o) return NULL;
    if (pdf_tipo(o) == PDF_CADENA) {
        datos = pdf_cadena(o, &largo);
    } else if (pdf_tipo(o) == PDF_STREAM) {
        uint8_t *buf = pdf_stream(o, &largo);
        if (propio) *propio = buf;
        datos = buf;
    } else {
        return NULL;
    }
    if (n) *n = largo;
    return datos;
}

// ------------------------------------------------------------------ utilidades de diccionario

static float numero_clave(PdfDoc *d, const PdfObj *o, const char *clave, float por_defecto) {
    const PdfObj *v = obj_clave(d, o, clave);
    return obj_numero_p(v) ? (float)obj_numero(v) : por_defecto;
}

static int componentes_dominio(PdfDoc *d, const PdfObj *o) {
    int n = obj_largo(obj_clave(d, o, "Domain")) / 2;
    return n > 0 ? n : 1;
}

// Lee un array de números; devuelve NULL si no es un array con elementos.
static float *numeros_array(PdfDoc *d, const PdfObj *o, int *n) {
    int i, largo;
    float *v;
    if (n) *n = 0;
    if (!obj_array_p(o)) return NULL;
    largo = obj_largo(o);
    if (largo <= 0) return NULL;
    v = malloc((size_t)largo * sizeof *v);
    if (!v) return NULL;
    for (i = 0; i < largo; i++) {
        const PdfObj *e = obj_indice(d, o, i);
        v[i] = obj_numero_p(e) ? (float)obj_numero(e) : 0.0f;
    }
    if (n) *n = largo;
    return v;
}

static void leer_tres(PdfDoc *d, const PdfObj *o, float destino[3]) {
    int i;
    if (!obj_array_p(o) || obj_largo(o) < 3) return;
    for (i = 0; i < 3; i++) {
        const PdfObj *e = obj_indice(d, o, i);
        if (obj_numero_p(e)) destino[i] = (float)obj_numero(e);
    }
}

static void leer_matriz(PdfDoc *d, const PdfObj *o, float m[9]) {
    int i;
    if (!obj_array_p(o) || obj_largo(o) < 9) return;
    for (i = 0; i < 9; i++) {
        const PdfObj *e = obj_indice(d, o, i);
        if (obj_numero_p(e)) m[i] = (float)obj_numero(e);
    }
}

// ------------------------------------------------------------------ funciones PDF

// Función ya abierta en la rama actual de funcion_pdf. Detecta ciclos (una
// función tipo 3 que se contiene a sí misma por referencia indirecta) sin
// confundir una subfunción compartida por dos ramas hermanas.
typedef struct FuncionAbierta {
    const PdfObj *obj;
    const struct FuncionAbierta *anterior;
} FuncionAbierta;

typedef struct Funcion Funcion;

typedef struct {
    int refs;
    int n;
    Funcion **v;
} FuncionSubs;

typedef struct {
    int refs;
    int n;
    float *v;
} FuncionFloats;

// Función de PDF lista para evaluar. Los tipos 0, 1, 2 y 3 se interpretan
// aquí; el tipo 4 se delega en el evaluador que registre el intérprete.
// El tipo 5 es interno: un array de m funciones de una salida, una por canal.
struct Funcion {
    int refs;        // padres que la comparten; se libera al llegar a 0
    uint64_t id;     // identificador único monótono para caché de evaluación
    int tipo;        // 0, 1, 2, 3, 4 o 5 (array por canal)
    int n, m;        // entradas y salidas
    float *dominio;  // 2n
    // tipos 1 y 2
    float *c0;
    float *c1;
    float exponente;
    // tipo 0
    uint8_t *muestras;  // datos del flujo, ya decodificados
    size_t muestras_len;
    int *tam;           // n tamaños de la tabla
    int bits;           // BitsPerSample
    // tipo 3
    Funcion **subs;
    FuncionSubs *subs_comp;
    int n_subs;
    int n_limites;
    float *limites;
    FuncionFloats *limites_comp;
    int n_codificar;
    float *codificar;
    FuncionFloats *codificar_comp;
    int n_decodificar;
    float *decodificar;
    // tipo 4
    const PdfObj *obj4;
};

static atomic_uint_fast64_t g_funcion_seq = 0;

static void funcion_libre(Funcion *f);

static void funcion_subs_libre(FuncionSubs *s) {
    int i;
    if (!s) return;
    if (s->refs > 1) {
        s->refs--;
        return;
    }
    for (i = 0; i < s->n; i++) funcion_libre(s->v[i]);
    free(s->v);
    free(s);
}

static void funcion_floats_libre(FuncionFloats *fl) {
    if (!fl) return;
    if (fl->refs > 1) {
        fl->refs--;
        return;
    }
    free(fl->v);
    free(fl);
}

static void funcion_libre(Funcion *f) {
    int i;
    if (!f) return;
    if (f->refs > 1) {
        f->refs--;
        return;
    }
    free(f->dominio);
    free(f->c0);
    free(f->c1);
    free(f->muestras);
    free(f->tam);
    if (f->limites_comp) funcion_floats_libre(f->limites_comp);
    else free(f->limites);
    if (f->codificar_comp) funcion_floats_libre(f->codificar_comp);
    else free(f->codificar);
    free(f->decodificar);
    if (f->subs_comp) {
        funcion_subs_libre(f->subs_comp);
    } else {
        for (i = 0; i < f->n_subs; i++) funcion_libre(f->subs[i]);
        free(f->subs);
    }
    free(f);
}

// Caché del DAG: cada PdfObj resuelto se analiza una vez por árbol de carga.
#define COLOR_FUNC_HT_CAP 4096u

typedef struct {
    const PdfObj *obj;
    Funcion *fn;
} FuncionMemo;

typedef struct SubsCacheNode {
    const PdfObj *obj;
    int n;
    int cargando;
    FuncionSubs *subs;
    struct SubsCacheNode *sig;
} SubsCacheNode;

typedef struct FloatsCacheNode {
    const PdfObj *obj;
    FuncionFloats *fl;
    struct FloatsCacheNode *sig;
} FloatsCacheNode;

typedef struct {
    FuncionMemo *v;
    int n, cap;
    FuncionMemo *ht;
    const PdfObj *ultimo_obj;
    Funcion *ultimo_fn;
    SubsCacheNode *subs;
    FloatsCacheNode *floats;
} FuncionCache;

static size_t cache_hash(const PdfObj *obj) {
    uint64_t h = ((uint64_t)(uintptr_t)obj >> 4) * UINT64_C(11400714819323198485);
    return (size_t)((h >> 52) & (COLOR_FUNC_HT_CAP - 1u));
}

static void cache_ht_pon(FuncionCache *c, const PdfObj *obj, Funcion *fn) {
    size_t idx = cache_hash(obj);
    size_t paso;
    for (paso = 0; paso < COLOR_FUNC_HT_CAP; paso++) {
        size_t pos = (idx + paso) & (COLOR_FUNC_HT_CAP - 1u);
        if (!c->ht[pos].obj || c->ht[pos].obj == obj) {
            c->ht[pos].obj = obj;
            c->ht[pos].fn = fn;
            return;
        }
    }
}

static Funcion *cache_busca(FuncionCache *c, const PdfObj *obj) {
    int i;
    if (!c || !obj) return NULL;
    if (c->ultimo_obj == obj) return c->ultimo_fn;
    if (c->ht) {
        size_t idx = cache_hash(obj);
        size_t paso;
        for (paso = 0; paso < COLOR_FUNC_HT_CAP; paso++) {
            size_t pos = (idx + paso) & (COLOR_FUNC_HT_CAP - 1u);
            if (!c->ht[pos].obj) return NULL;
            if (c->ht[pos].obj == obj) {
                c->ultimo_obj = obj;
                c->ultimo_fn = c->ht[pos].fn;
                return c->ht[pos].fn;
            }
        }
        return NULL;
    }
    for (i = 0; i < c->n; i++) {
        if (c->v[i].obj == obj) {
            c->ultimo_obj = obj;
            c->ultimo_fn = c->v[i].fn;
            return c->v[i].fn;
        }
    }
    return NULL;
}

static int cache_pon(FuncionCache *c, const PdfObj *obj, Funcion *fn) {
    FuncionMemo *nv;
    int ncap;
    if (!c || !obj || !fn) return 0;
    c->ultimo_obj = obj;
    c->ultimo_fn = fn;
    if (!c->ht && c->n >= 16) {
        c->ht = calloc(COLOR_FUNC_HT_CAP, sizeof *c->ht);
        if (c->ht) {
            int i;
            for (i = 0; i < c->n; i++) cache_ht_pon(c, c->v[i].obj, c->v[i].fn);
        }
    }
    if (c->ht) {
        cache_ht_pon(c, obj, fn);
        c->n++;
        return 1;
    }
    if (c->n >= c->cap) {
        ncap = c->cap ? c->cap * 2 : 16;
        if (ncap < c->cap) return 0;
        nv = realloc(c->v, (size_t)ncap * sizeof *nv);
        if (!nv) return 0;
        c->v = nv;
        c->cap = ncap;
    }
    c->v[c->n].obj = obj;
    c->v[c->n].fn = fn;
    c->n++;
    return 1;
}

static void cache_leer_floats(PdfDoc *d, FuncionCache *c, const PdfObj *arr,
                              float **out_v, int *out_n, FuncionFloats **out_comp) {
    FloatsCacheNode *it;
    float *vals;
    int nl = 0;
    if (!arr) return;
    if (c) {
        for (it = c->floats; it; it = it->sig) {
            if (it->obj == arr) {
                it->fl->refs++;
                *out_comp = it->fl;
                *out_v = it->fl->v;
                *out_n = it->fl->n;
                return;
            }
        }
    }
    vals = numeros_array(d, arr, &nl);
    if (!vals) return;
    if (c) {
        FloatsCacheNode *node = calloc(1, sizeof *node);
        FuncionFloats *fl = node ? calloc(1, sizeof *fl) : NULL;
        if (node && fl) {
            fl->refs = 2;
            fl->n = nl;
            fl->v = vals;
            node->obj = arr;
            node->fl = fl;
            node->sig = c->floats;
            c->floats = node;
            *out_comp = fl;
            *out_v = vals;
            *out_n = nl;
            return;
        }
        free(fl);
        free(node);
    }
    *out_comp = NULL;
    *out_v = vals;
    *out_n = nl;
}

static void cache_libre(FuncionCache *c) {
    SubsCacheNode *sc;
    FloatsCacheNode *fc;
    if (!c) return;
    sc = c->subs;
    while (sc) {
        SubsCacheNode *sig = sc->sig;
        funcion_subs_libre(sc->subs);
        free(sc);
        sc = sig;
    }
    fc = c->floats;
    while (fc) {
        FloatsCacheNode *sig = fc->sig;
        funcion_floats_libre(fc->fl);
        free(fc);
        fc = sig;
    }
    free(c->ht);
    free(c->v);
    c->v = NULL;
    c->ht = NULL;
    c->subs = NULL;
    c->floats = NULL;
    c->ultimo_obj = NULL;
    c->ultimo_fn = NULL;
    c->n = c->cap = 0;
}

static void leer_dominio(PdfDoc *d, Funcion *f, const PdfObj *o) {
    int nd = 0, i;
    float *dominio = numeros_array(d, obj_clave(d, o, "Domain"), &nd);
    f->dominio = malloc((size_t)f->n * 2 * sizeof(float));
    if (!f->dominio) {
        free(dominio);
        return;
    }
    for (i = 0; i < f->n; i++) {
        f->dominio[2 * i] = dominio && 2 * i < nd ? dominio[2 * i] : 0.0f;
        f->dominio[2 * i + 1] = dominio && 2 * i + 1 < nd ? dominio[2 * i + 1] : 1.0f;
    }
    free(dominio);
}

static Funcion *funcion_pdf(PdfDoc *d, const PdfObj *o, int profundidad,
                            const FuncionAbierta *abiertas, int *nodos,
                            FuncionCache *cache) {
    Funcion *f;
    const PdfObj *ft;
    const FuncionAbierta *v;
    FuncionAbierta esta;
    int tipo;
    if (!o || profundidad > FUNCION_PROFUNDIDAD_MAX) return NULL;
    o = pdf_resolver(d, o);
    if (!o) return NULL;
    // Si la función ya está abierta más arriba en esta rama, es un ciclo: se
    // corta (la subfunción queda NULL y se evalúa como cero).
    for (v = abiertas; v; v = v->anterior) {
        if (v->obj == o) return NULL;
    }
    f = cache_busca(cache, o);
    if (f) {
        f->refs++;
        return f;
    }
    if (*nodos >= FUNCION_NODOS_MAX) return NULL;
    (*nodos)++;
    esta.obj = o;
    esta.anterior = abiertas;
    ft = obj_clave(d, o, "FunctionType");
    if (!obj_numero_p(ft)) return NULL;
    tipo = (int)obj_numero(ft);
    if (tipo < 0 || tipo > 4) return NULL;
    f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->refs = 1;
    f->id = (uint64_t)atomic_fetch_add_explicit(&g_funcion_seq, 1, memory_order_relaxed) + 1u;
    f->tipo = tipo;
    f->n = 1;
    f->m = 1;
    f->exponente = 1.0f;
    if (tipo == 0) {
        const PdfObj *r = pdf_resolver(d, o);
        float *tam, *rango;
        int ntam = 0, nr = 0, i;
        size_t puntos = 1;
        int valido = 1;
        f->n = componentes_dominio(d, o);
        if (f->n > COLOR_MAX) f->n = COLOR_MAX;
        leer_dominio(d, f, o);
        tam = numeros_array(d, obj_clave(d, o, "Size"), &ntam);
        f->tam = malloc((size_t)f->n * sizeof *f->tam);
        if (!f->dominio || !f->tam) {
            free(tam);
            funcion_libre(f);
            return NULL;
        }
        for (i = 0; i < f->n; i++) {
            int t = tam && i < ntam ? (int)tam[i] : 1;
            f->tam[i] = t > 0 ? t : 1;
        }
        free(tam);
        rango = numeros_array(d, obj_clave(d, o, "Range"), &nr);
        f->m = nr >= 2 ? nr / 2 : 1;
        if (f->m > COLOR_MAX) f->m = COLOR_MAX;
        f->bits = (int)numero_clave(d, o, "BitsPerSample", 8);
        if (f->bits < 1) f->bits = 1;
        if (f->bits > 32) f->bits = 32;
        // /Encode por defecto es [0 Size0-1 0 Size1-1 ...]; /Decode, /Range.
        f->codificar = numeros_array(d, obj_clave(d, o, "Encode"), &f->n_codificar);
        if (!f->codificar) {
            f->codificar = malloc((size_t)2 * (size_t)f->n * sizeof(float));
            f->n_codificar = f->codificar ? 2 * f->n : 0;
            for (i = 0; f->codificar && i < f->n; i++) {
                f->codificar[2 * i] = 0.0f;
                f->codificar[2 * i + 1] = (float)(f->tam[i] - 1);
            }
        }
        f->decodificar = numeros_array(d, obj_clave(d, o, "Decode"), &f->n_decodificar);
        if (!f->decodificar) {
            f->decodificar = malloc((size_t)2 * (size_t)f->m * sizeof(float));
            f->n_decodificar = f->decodificar ? 2 * f->m : 0;
            for (i = 0; f->decodificar && i < f->m; i++) {
                f->decodificar[2 * i] = rango && 2 * i < nr ? rango[2 * i] : 0.0f;
                f->decodificar[2 * i + 1] = rango && 2 * i + 1 < nr ? rango[2 * i + 1] : 1.0f;
            }
        }
        free(rango);
        f->muestras = pdf_stream(r, &f->muestras_len);
        // Tamaño en 64 bits: puntos * m * bits no puede desbordar int, y si no
        // caben los datos la función no se puede evaluar.
        for (i = 0; i < f->n && valido; i++) {
            if (puntos > SIZE_MAX / (size_t)f->tam[i]) valido = 0;
            else puntos *= (size_t)f->tam[i];
        }
        if (valido && puntos > (f->muestras_len * 8) / ((size_t)f->bits * (size_t)f->m))
            valido = 0;
        if (!f->muestras || f->muestras_len == 0 || !f->codificar || !f->decodificar ||
            !valido) {
            funcion_libre(f);
            return NULL;
        }
    } else if (tipo == 1 || tipo == 2) {
        int n0 = 0, n1 = 0, nr = 0, i;
        float *c0 = numeros_array(d, obj_clave(d, o, "C0"), &n0);
        float *c1 = numeros_array(d, obj_clave(d, o, "C1"), &n1);
        float *r = numeros_array(d, obj_clave(d, o, "Range"), &nr);
        f->m = n0 > n1 ? n0 : n1;
        if (nr / 2 > f->m) f->m = nr / 2;  // el tipo 1 saca m de /Range
        if (f->m < 1) f->m = 1;
        if (f->m > COLOR_MAX) f->m = COLOR_MAX;
        free(r);
        f->c0 = malloc((size_t)f->m * sizeof(float));
        f->c1 = malloc((size_t)f->m * sizeof(float));
        if (!f->c0 || !f->c1) {
            free(c0);
            free(c1);
            funcion_libre(f);
            return NULL;
        }
        for (i = 0; i < f->m; i++) {
            f->c0[i] = c0 && i < n0 ? c0[i] : 0.0f;
            f->c1[i] = c1 && i < n1 ? c1[i] : 1.0f;
        }
        free(c0);
        free(c1);
        f->exponente = numero_clave(d, o, "N", 1.0f);
        leer_dominio(d, f, o);
    } else if (tipo == 3) {
        const PdfObj *fs = obj_clave(d, o, "Functions");
        int k = obj_largo(fs);
        SubsCacheNode *sc = NULL;
        int i;
        if (k < 1) {
            funcion_libre(f);
            return NULL;
        }
        // Cien ramas por nivel son legales; los nodos únicos siguen acotados
        // por FUNCION_NODOS_MAX mediante la caché del DAG (p. ej. 6000
        // referencias a 2 subfunciones).
        if (k > 65536) k = 65536;
        if (cache) {
            for (sc = cache->subs; sc; sc = sc->sig) {
                if (sc->obj == fs && sc->n == k) break;
            }
        }
        if (sc) {
            if (sc->cargando) {
                funcion_libre(f);
                return NULL;
            }
            sc->subs->refs++;
            f->subs_comp = sc->subs;
            f->subs = sc->subs->v;
            f->n_subs = k;
        } else {
            SubsCacheNode *node = cache ? calloc(1, sizeof *node) : NULL;
            FuncionSubs *s = node ? calloc(1, sizeof *s) : NULL;
            Funcion **v = calloc((size_t)k, sizeof *v);
            const PdfObj *prev_el = NULL;
            Funcion *prev_fn = NULL;
            int hay_prev = 0;
            if (!v || (cache && (!node || !s))) {
                free(v);
                free(s);
                free(node);
                funcion_libre(f);
                return NULL;
            }
            if (cache) {
                s->refs = 2;
                s->n = k;
                s->v = v;
                node->obj = fs;
                node->n = k;
                node->cargando = 1;
                node->subs = s;
                node->sig = cache->subs;
                cache->subs = node;
                f->subs_comp = s;
            }
            f->subs = v;
            f->n_subs = k;
            for (i = 0; i < k; i++) {
                const PdfObj *el = obj_indice(d, fs, i);
                if (hay_prev && el == prev_el) {
                    if (prev_fn) prev_fn->refs++;
                    v[i] = prev_fn;
                } else {
                    Funcion *h = el ? funcion_pdf(d, el, profundidad + 1, &esta,
                                                  nodos, cache)
                                    : NULL;
                    v[i] = h;
                    prev_el = el;
                    prev_fn = h;
                    hay_prev = 1;
                }
            }
            if (node) node->cargando = 0;
        }
        if (f->subs[0]) {
            f->n = f->subs[0]->n;
            f->m = f->subs[0]->m;
        }
        leer_dominio(d, f, o);
        cache_leer_floats(d, cache, obj_clave(d, o, "Bounds"),
                          &f->limites, &f->n_limites, &f->limites_comp);
        cache_leer_floats(d, cache, obj_clave(d, o, "Encode"),
                          &f->codificar, &f->n_codificar, &f->codificar_comp);
        f->decodificar = numeros_array(d, obj_clave(d, o, "Decode"), &f->n_decodificar);
    } else {
        int nr = 0;
        f->n = componentes_dominio(d, o);
        if (f->n > COLOR_MAX) f->n = COLOR_MAX;
        f->decodificar = numeros_array(d, obj_clave(d, o, "Range"), &nr);
        f->n_decodificar = nr;
        f->m = nr >= 2 ? nr / 2 : 1;
        if (f->m > COLOR_MAX) f->m = COLOR_MAX;
        leer_dominio(d, f, o);
        f->obj4 = o;
        // Sin evaluador de tipo 4 no se puede interpretar: mejor ignorar la
        // función que inventar un tinte lineal.
        if (!g_func4) {
            funcion_libre(f);
            return NULL;
        }
    }
    cache_pon(cache, o, f);
    return f;
}

// Lee `bits` bits big-endian en la posición `bit`; fuera de los datos, 0.
static uint32_t muestra_bits(const uint8_t *datos, size_t len, size_t bit, int bits) {
    uint32_t v = 0;
    int k;
    for (k = 0; k < bits; k++) {
        size_t pos = bit + (size_t)k;
        size_t byte = pos >> 3;
        uint32_t b = byte < len ? (uint32_t)(datos[byte] >> (7 - (pos & 7))) & 1u : 0u;
        v = (v << 1) | b;
    }
    return v;
}

#define FUNCION0_CACHE_CAP 1024
#define FUNCION0_CACHE_MAX_DIM 16

typedef struct {
    uint64_t id;
    int n;
    int m;
    uint32_t x_bits[FUNCION0_CACHE_MAX_DIM];
    float out[FUNCION0_CACHE_MAX_DIM];
} Funcion0CacheEntry;

static _Thread_local Funcion0CacheEntry g_f0_cache[FUNCION0_CACHE_CAP];

// Tipo 0: tabla de muestras con interpolación multilineal exacta hasta 16
// dimensiones activas; el orden 3 se trata como lineal.
static void funcion0_eval(const Funcion *f, int n_in, const float *in, int n_out, float *out) {
    float t[COLOR_MAX];
    float acum[COLOR_MAX];
    uint32_t x_bits[FUNCION0_CACHE_MAX_DIM];
    int i0[COLOR_MAX], i1[COLOR_MAX];
    size_t paso[COLOR_MAX];
    float maximo;
    int i, j, e, n, nc, esquinas;
    int cacheable;
    Funcion0CacheEntry *ent = NULL;
    n = f->n > COLOR_MAX ? COLOR_MAX : f->n;
    if (n < 1) {
        for (j = 0; j < n_out; j++) out[j] = 0.0f;
        return;
    }
    cacheable = (f->id != 0 && n <= FUNCION0_CACHE_MAX_DIM && f->m <= FUNCION0_CACHE_MAX_DIM);
    paso[0] = 1;
    for (i = 1; i < n; i++) paso[i] = paso[i - 1] * (size_t)f->tam[i - 1];
    for (i = 0; i < n; i++) {
        float d0 = f->dominio ? f->dominio[2 * i] : 0.0f;
        float d1 = f->dominio ? f->dominio[2 * i + 1] : 1.0f;
        float e0 = f->codificar && 2 * i + 1 < f->n_codificar ? f->codificar[2 * i] : 0.0f;
        float e1 = f->codificar && 2 * i + 1 < f->n_codificar ? f->codificar[2 * i + 1]
                                                              : (float)(f->tam[i] - 1);
        float x = in && i < n_in ? in[i] : 0.0f;
        float p;
        if (!(x > d0)) x = d0;
        else if (x > d1) x = d1;
        if (cacheable) {
            float xn = x == 0.0f ? 0.0f : x;
            memcpy(&x_bits[i], &xn, sizeof x_bits[i]);
        }
        p = d1 > d0 ? (x - d0) / (d1 - d0) * (e1 - e0) + e0 : e0;
        if (!(p > 0.0f)) p = 0.0f;
        else if (p > (float)(f->tam[i] - 1)) p = (float)(f->tam[i] - 1);
        i0[i] = (int)p;
        i1[i] = i0[i] < f->tam[i] - 1 ? i0[i] + 1 : i0[i];
        t[i] = p - (float)i0[i];
    }
    for (j = 0; j < f->m; j++) acum[j] = 0.0f;
    maximo = (float)((1ull << f->bits) - 1ull);
    int act[COLOR_MAX];
    int n_act = 0;
    size_t base_indice = 0;
    for (i = 0; i < n; i++) {
        if (i0[i] == i1[i] || t[i] <= 0.0f) {
            base_indice += (size_t)i0[i] * paso[i];
        } else if (t[i] >= 1.0f) {
            base_indice += (size_t)i1[i] * paso[i];
        } else {
            act[n_act++] = i;
        }
    }
    // ponytail: interpolación multilineal exacta hasta 16 dimensiones activas
    // (2^16 = 65536 esquinas); si hubiera más, se interpolan las 16 más
    // fraccionarias y el resto se redondea a la muestra más cercana.
    while (n_act > 16) {
        int peor = 0;
        float dist_max = fabsf(t[act[0]] - 0.5f);
        for (i = 1; i < n_act; i++) {
            float d = fabsf(t[act[i]] - 0.5f);
            if (d > dist_max) {
                dist_max = d;
                peor = i;
            }
        }
        int dim = act[peor];
        base_indice += (size_t)(t[dim] >= 0.5f ? i1[dim] : i0[dim]) * paso[dim];
        act[peor] = act[--n_act];
    }
    nc = n_act;
    esquinas = 1 << nc;
    if (nc >= 6) {
        if (cacheable) {
            uint64_t h = f->id * UINT64_C(0x9e3779b97f4a7c15);
            h ^= (uint64_t)(uint32_t)n * UINT64_C(0xbf58476d1ce4e5b9);
            h ^= (uint64_t)(uint32_t)f->m * UINT64_C(0x94d049bb133111eb);
            for (i = 0; i < n; i++) {
                h ^= (uint64_t)x_bits[i] + UINT64_C(0x9e3779b97f4a7c15) + (h << 6) + (h >> 2);
            }
            h ^= h >> 30;
            h *= UINT64_C(0xbf58476d1ce4e5b9);
            h ^= h >> 27;
            h *= UINT64_C(0x94d049bb133111eb);
            h ^= h >> 31;
            ent = &g_f0_cache[h & (FUNCION0_CACHE_CAP - 1)];
            if (ent->id == f->id && ent->n == n && ent->m == f->m &&
                memcmp(ent->x_bits, x_bits, (size_t)n * sizeof x_bits[0]) == 0) {
                for (j = 0; j < f->m && j < n_out; j++) out[j] = ent->out[j];
                for (; j < n_out; j++) out[j] = 0.0f;
                return;
            }
        }
        float *buf = malloc((size_t)esquinas * sizeof(float));
        if (buf) {
            size_t base0 = base_indice;
            size_t st[16];
            float td[16];
            for (i = 0; i < nc; i++) {
                int dim = act[i];
                base0 += (size_t)i0[dim] * paso[dim];
                st[i] = (size_t)(i1[dim] - i0[dim]) * paso[dim];
                td[i] = t[dim];
            }
            for (j = 0; j < f->m; j++) {
                size_t idx = base0;
                if (f->bits == 8) {
                    const uint8_t *mptr = f->muestras + (size_t)j;
                    size_t stride = (size_t)f->m;
                    for (e = 0; e < esquinas; e++) {
                        buf[e] = (float)mptr[idx * stride];
                        int next = e + 1;
                        if (next < esquinas) {
                            int b = 0;
                            while (((next >> b) & 1) == 0) {
                                idx -= st[b];
                                b++;
                            }
                            idx += st[b];
                        }
                    }
                } else {
                    for (e = 0; e < esquinas; e++) {
                        size_t bit = (idx * (size_t)f->m + (size_t)j) * (size_t)f->bits;
                        buf[e] = (float)muestra_bits(f->muestras, f->muestras_len, bit, f->bits);
                        int next = e + 1;
                        if (next < esquinas) {
                            int b = 0;
                            while (((next >> b) & 1) == 0) {
                                idx -= st[b];
                                b++;
                            }
                            idx += st[b];
                        }
                    }
                }
                for (int d = nc - 1; d >= 0; d--) {
                    int half = 1 << d;
                    float w = td[d];
                    for (int k = 0; k < half; k++)
                        buf[k] += w * (buf[k + half] - buf[k]);
                }
                float d0 =
                    f->decodificar && 2 * j + 1 < f->n_decodificar ? f->decodificar[2 * j] : 0.0f;
                float d1 = f->decodificar && 2 * j + 1 < f->n_decodificar
                               ? f->decodificar[2 * j + 1]
                               : 1.0f;
                acum[j] = d0 + (buf[0] / maximo) * (d1 - d0);
            }
            free(buf);
            if (ent) {
                ent->id = f->id;
                ent->n = n;
                ent->m = f->m;
                memcpy(ent->x_bits, x_bits, (size_t)n * sizeof x_bits[0]);
                for (j = 0; j < f->m; j++) ent->out[j] = acum[j];
            }
            for (j = 0; j < f->m && j < n_out; j++) out[j] = acum[j];
            for (; j < n_out; j++) out[j] = 0.0f;
            return;
        }
    }
    for (e = 0; e < esquinas; e++) {
        size_t indice = base_indice;
        float peso = 1.0f;
        for (i = 0; i < nc; i++) {
            int dim = act[i];
            int alto = (e >> i) & 1;
            indice += (size_t)(alto ? i1[dim] : i0[dim]) * paso[dim];
            peso *= alto ? t[dim] : 1.0f - t[dim];
        }
        for (j = 0; j < f->m; j++) {
            size_t bit = (indice * (size_t)f->m + (size_t)j) * (size_t)f->bits;
            float v = (float)muestra_bits(f->muestras, f->muestras_len, bit, f->bits) / maximo;
            float d0 = f->decodificar && 2 * j + 1 < f->n_decodificar ? f->decodificar[2 * j] : 0.0f;
            float d1 =
                f->decodificar && 2 * j + 1 < f->n_decodificar ? f->decodificar[2 * j + 1] : 1.0f;
            acum[j] += peso * (d0 + v * (d1 - d0));
        }
    }
    for (j = 0; j < f->m && j < n_out; j++) out[j] = acum[j];
    for (; j < n_out; j++) out[j] = 0.0f;
}

// Evalúa la función con n_in entradas y escribe n_out salidas.
static void funcion_eval(const Funcion *f, int n_in, const float *in, int n_out, float *out,
                         int profundidad) {
    int i, j;
    float x[COLOR_MAX];
    if (!f || !out) return;
    if (profundidad > FUNCION_PROFUNDIDAD_MAX) {
        for (j = 0; j < n_out; j++) out[j] = 0.0f;
        return;
    }
    if (f->tipo == 0) {
        funcion0_eval(f, n_in, in, n_out, out);
        return;
    }
    if (f->tipo == 1 || f->tipo == 2) {
        // Los tipos 1 y 2 (potencia lineal) son los más comunes: solo miran la
        // primera entrada y escriben min(m, n_out) salidas, sin preparar 16
        // componentes.
        float v = in && n_in > 0 && f->n > 0 ? in[0] : 0.0f;
        float p;
        int m;
        if (f->dominio && f->n > 0) {
            float d0 = f->dominio[0];
            float d1 = f->dominio[1];
            if (!(v > d0)) v = d0;
            else if (v > d1) v = d1;
        }
        if (!f->c0 || !f->c1) {
            for (j = 0; j < n_out; j++) out[j] = 0.0f;
            return;
        }
        p = f->exponente == 0.0f ? 1.0f : (v > 0.0f ? powf(v, f->exponente) : 0.0f);
        m = f->m < n_out ? f->m : n_out;
        for (j = 0; j < m; j++) out[j] = f->c0[j] + p * (f->c1[j] - f->c0[j]);
        for (; j < n_out; j++) out[j] = 0.0f;
        return;
    }
    for (i = 0; i < n_out; i++) out[i] = 0.0f;
    for (i = 0; i < COLOR_MAX; i++) x[i] = 0.0f;
    for (i = 0; i < f->n && i < n_in && i < COLOR_MAX && in; i++) x[i] = in[i];
    if (f->dominio) {
        for (i = 0; i < f->n && i < COLOR_MAX; i++) {
            float d0 = f->dominio[2 * i];
            float d1 = f->dominio[2 * i + 1];
            if (!(x[i] > d0)) x[i] = d0;
            else if (x[i] > d1) x[i] = d1;
        }
    }
    if (f->tipo == 5) {
        int k, n_sub = f->n_subs < f->m ? f->n_subs : f->m;
        float tmp[COLOR_MAX];
        for (k = 0; k < n_sub && k < n_out && k < COLOR_MAX; k++) {
            int j;
            for (j = 0; j < COLOR_MAX; j++) tmp[j] = 0.0f;
            if (f->subs && f->subs[k])
                funcion_eval(f->subs[k], n_in, in, COLOR_MAX, tmp, profundidad + 1);
            out[k] = tmp[0];
        }
        return;
    }
    if (f->tipo == 3) {
        int k = 0;
        float b0, b1, t, entrada;
        float sub[COLOR_MAX];
        int n_lim = f->n_subs - 1 < f->n_limites ? f->n_subs - 1 : f->n_limites;
        if (f->limites && n_lim > 0) {
            int lo = 0, hi = n_lim;
            while (lo < hi) {
                int mid = lo + (hi - lo) / 2;
                if (x[0] >= f->limites[mid]) lo = mid + 1;
                else hi = mid;
            }
            k = lo;
        }
        b0 = k > 0 && f->limites ? f->limites[k - 1] : (f->dominio ? f->dominio[0] : 0.0f);
        b1 = k < f->n_limites && f->limites ? f->limites[k] : (f->dominio ? f->dominio[1] : 1.0f);
        t = b1 > b0 ? (x[0] - b0) / (b1 - b0) : 0.0f;
        entrada = x[0];
        if (f->codificar && 2 * k + 1 < f->n_codificar) {
            float e0 = f->codificar[2 * k];
            float e1 = f->codificar[2 * k + 1];
            entrada = e0 + t * (e1 - e0);
        }
        for (j = 0; j < COLOR_MAX; j++) sub[j] = 0.0f;
        if (f->subs && k < f->n_subs)
            funcion_eval(f->subs[k], 1, &entrada, COLOR_MAX, sub, profundidad + 1);
        for (j = 0; j < f->m && j < n_out; j++) {
            float d0 = 0.0f, d1 = 1.0f;
            if (f->decodificar && 2 * j + 1 < f->n_decodificar) {
                d0 = f->decodificar[2 * j];
                d1 = f->decodificar[2 * j + 1];
            }
            out[j] = d0 + sub[j] * (d1 - d0);
        }
    } else if (f->tipo == 4) {
        int m_eval = f->m < n_out ? f->m : n_out;
        if (m_eval < 0) m_eval = 0;
        if (g_func4 && g_func4(g_func4_ctx, f->obj4, f->n, x, m_eval, out)) {
            if (f->decodificar) {
                for (j = 0; j < m_eval && 2 * j + 1 < f->n_decodificar; j++) {
                    float r0 = f->decodificar[2 * j];
                    float r1 = f->decodificar[2 * j + 1];
                    if (!(out[j] > r0)) out[j] = r0;
                    else if (out[j] > r1) out[j] = r1;
                }
            }
        } else {
            for (j = 0; j < n_out; j++) out[j] = 0.0f;
        }
    }
}

// Adapta una función PDF a la interfaz de tinte de los espacios.
static int tinte_funcion(void *ctx, int n_in, const float *in, int n_out, float *out) {
    funcion_eval((const Funcion *)ctx, n_in, in, n_out, out, 0);
    return 1;
}

// ------------------------------------------------------------------ espacios desde PDF

static ColorEspacio *espacio_pdf(PdfDoc *d, const PdfObj *obj, int profundidad,
                                 const ColorPorDefecto *def, int en_def) {
    const PdfObj *familia;
    const char *nom;
    if (!d || !obj || profundidad > 8) return NULL;
    obj = pdf_resolver(d, obj);
    if (!obj) return NULL;
    if (obj_nombre_p(obj)) {
        nom = obj_nombre(obj);
        if (!nom) return NULL;
        if (!strcmp(nom, "DeviceGray") || !strcmp(nom, "G")) {
            if (def && !en_def && def->gris) {
                ColorEspacio *alt = espacio_pdf(d, def->gris, profundidad + 1, def, 1);
                if (alt && color_componentes(alt) == 1) return alt;
                color_espacio_libre(alt);
            }
            return color_gray();
        }
        if (!strcmp(nom, "DeviceRGB") || !strcmp(nom, "RGB")) {
            if (def && !en_def && def->rgb) {
                ColorEspacio *alt = espacio_pdf(d, def->rgb, profundidad + 1, def, 1);
                if (alt && color_componentes(alt) == 3) return alt;
                color_espacio_libre(alt);
            }
            return color_rgb();
        }
        if (!strcmp(nom, "DeviceCMYK") || !strcmp(nom, "CMYK")) {
            if (def && !en_def && def->cmyk) {
                ColorEspacio *alt = espacio_pdf(d, def->cmyk, profundidad + 1, def, 1);
                if (alt && color_componentes(alt) == 4) return alt;
                color_espacio_libre(alt);
            }
            return color_cmyk();
        }
        return NULL;  // Pattern y nombres desconocidos no son un color
    }
    if (obj_array_p(obj) && obj_largo(obj) == 1)
        return espacio_pdf(d, obj_indice(d, obj, 0), profundidad + 1, def, en_def);
    if (!obj_array_p(obj) || obj_largo(obj) < 2) return NULL;
    familia = obj_indice(d, obj, 0);
    if (!obj_nombre_p(familia)) return NULL;
    nom = obj_nombre(familia);
    if (!nom) return NULL;
    if (!strcmp(nom, "CalGray")) {
        const PdfObj *dic = obj_indice(d, obj, 1);
        float blanco[3] = {0.9505f, 1.0f, 1.089f};
        float negro[3] = {0.0f, 0.0f, 0.0f};
        float gamma = 1.0f;
        const PdfObj *g;
        leer_tres(d, obj_clave(d, dic, "WhitePoint"), blanco);
        leer_tres(d, obj_clave(d, dic, "BlackPoint"), negro);
        g = obj_clave(d, dic, "Gamma");
        if (obj_numero_p(g)) gamma = (float)obj_numero(g);
        return color_calgray(blanco, negro, gamma);
    }
    if (!strcmp(nom, "CalRGB")) {
        const PdfObj *dic = obj_indice(d, obj, 1);
        float blanco[3] = {0.9505f, 1.0f, 1.089f};
        float negro[3] = {0.0f, 0.0f, 0.0f};
        float gamma[3] = {1.0f, 1.0f, 1.0f};
        float matriz[9] = {1.0f, 0.0f, 0.0f, 0.0f, 1.0f, 0.0f, 0.0f, 0.0f, 1.0f};
        leer_tres(d, obj_clave(d, dic, "WhitePoint"), blanco);
        leer_tres(d, obj_clave(d, dic, "BlackPoint"), negro);
        leer_tres(d, obj_clave(d, dic, "Gamma"), gamma);
        leer_matriz(d, obj_clave(d, dic, "Matrix"), matriz);
        return color_calrgb(blanco, negro, gamma, matriz);
    }
    if (!strcmp(nom, "Lab")) {
        const PdfObj *dic = obj_indice(d, obj, 1);
        float blanco[3] = {0.9642f, 1.0f, 0.8249f};
        float rango[4] = {-100.0f, 100.0f, -100.0f, 100.0f};
        const PdfObj *r = obj_clave(d, dic, "Range");
        int i;
        leer_tres(d, obj_clave(d, dic, "WhitePoint"), blanco);
        for (i = 0; i < 4 && obj_array_p(r) && i < obj_largo(r); i++) {
            const PdfObj *v = obj_indice(d, r, i);
            if (obj_numero_p(v)) rango[i] = (float)obj_numero(v);
        }
        return color_lab_rango(blanco, rango);
    }
    if (!strcmp(nom, "Indexed")) {
        ColorEspacio *base = espacio_pdf(d, obj_indice(d, obj, 1), profundidad + 1, def, en_def);
        const PdfObj *hi = obj_indice(d, obj, 2);
        const uint8_t *consulta;
        uint8_t *propio = NULL;
        size_t nb = 0;
        int hival = obj_numero_p(hi) ? (int)obj_numero(hi) : 0;
        ColorEspacio *cs;
        consulta = obj_bytes(obj_indice(d, obj, 3), &nb, &propio);
        cs = color_indexado(base, hival, consulta, nb);
        free(propio);
        return cs;
    }
    if (!strcmp(nom, "ICCBased")) {
        const PdfObj *dic = obj_indice(d, obj, 1);
        int n = (int)numero_clave(d, dic, "N", 3);
        ColorEspacio *alterno =
            espacio_pdf(d, obj_clave(d, dic, "Alternate"), profundidad + 1, def, en_def);
        // El perfil no se interpreta: se usa el alternativo o, sin él, /N.
        return color_iccbased(alterno, n);
    }
    if (!strcmp(nom, "Separation")) {
        ColorEspacio *alterno = espacio_pdf(d, obj_indice(d, obj, 2), profundidad + 1, def, en_def);
        int nodos = 0;
        FuncionCache cache = {0};
        Funcion *f = funcion_pdf(d, obj_indice(d, obj, 3), 0, NULL, &nodos, &cache);
        cache_libre(&cache);
        ColorEspacio *cs = color_separation(alterno, f ? tinte_funcion : NULL, f);
        if (cs) cs->tinte_propio = f ? 1 : 0;
        else funcion_libre(f);
        return cs;
    }
    if (!strcmp(nom, "DeviceN")) {
        const PdfObj *nombres = obj_indice(d, obj, 1);
        int n = obj_array_p(nombres) ? obj_largo(nombres) : 0;
        ColorEspacio *alterno = espacio_pdf(d, obj_indice(d, obj, 2), profundidad + 1, def, en_def);
        int nodos = 0;
        FuncionCache cache = {0};
        Funcion *f = funcion_pdf(d, obj_indice(d, obj, 3), 0, NULL, &nodos, &cache);
        cache_libre(&cache);
        ColorEspacio *cs = color_devicen(alterno, n, f ? tinte_funcion : NULL, f);
        if (cs) cs->tinte_propio = f ? 1 : 0;
        else funcion_libre(f);
        return cs;
    }
    return NULL;  // Pattern (con o sin base) lo resuelve el módulo de dibujo
}

#endif  // ANA_COLOR_CON_PDF

// ------------------------------------------------------------------ entrada pública

ColorEspacio *color_espacio(PdfDoc *d, const PdfObj *obj) {
#ifdef ANA_COLOR_CON_PDF
    return espacio_pdf(d, obj, 0, NULL, 0);
#else
    (void)d;
    (void)obj;
    return NULL;
#endif
}

ColorEspacio *color_espacio_con_defecto(PdfDoc *d, const PdfObj *obj,
                                        const ColorPorDefecto *def) {
#ifdef ANA_COLOR_CON_PDF
    return espacio_pdf(d, obj, 0, def, 0);
#else
    (void)d;
    (void)obj;
    (void)def;
    return NULL;
#endif
}

int color_funcion_cargar(PdfDoc *d, const PdfObj *obj, ColorFuncion *fn, void **ctx) {
#ifdef ANA_COLOR_CON_PDF
    FuncionCache cache = {0};
    Funcion *f = NULL;
    int nodos = 0;
    if (fn) *fn = NULL;
    if (ctx) *ctx = NULL;
    if (!d || !obj || !fn || !ctx) return 0;
    obj = pdf_resolver(d, obj);
    if (!obj) return 0;
    if (pdf_tipo(obj) == PDF_ARRAY) {
        int k = pdf_array_len(obj);
        int i;
        if (k < 1) return 0;
        if (k > COLOR_MAX) k = COLOR_MAX;
        if (k == 1) {
            f = funcion_pdf(d, obj_indice(d, obj, 0), 0, NULL, &nodos, &cache);
        } else {
            f = calloc(1, sizeof *f);
            if (!f) {
                cache_libre(&cache);
                return 0;
            }
            f->refs = 1;
            f->tipo = 5;
            f->n = 1;
            f->m = k;
            f->subs = calloc((size_t)k, sizeof *f->subs);
            if (!f->subs) {
                funcion_libre(f);
                cache_libre(&cache);
                return 0;
            }
            f->n_subs = k;
            for (i = 0; i < k; i++)
                f->subs[i] = funcion_pdf(d, obj_indice(d, obj, i), 1, NULL, &nodos, &cache);
            if (f->subs[0]) f->n = f->subs[0]->n;
        }
    } else {
        f = funcion_pdf(d, obj, 0, NULL, &nodos, &cache);
    }
    cache_libre(&cache);
    if (!f) return 0;
    *fn = tinte_funcion;
    *ctx = f;
    return 1;
#else
    (void)d;
    (void)obj;
    if (fn) *fn = NULL;
    if (ctx) *ctx = NULL;
    return 0;
#endif
}

void color_funcion_libre(void *ctx) {
#ifdef ANA_COLOR_CON_PDF
    funcion_libre((Funcion *)ctx);
#else
    (void)ctx;
#endif
}

void color_espacio_libre(ColorEspacio *cs) {
    if (!cs) return;
#ifdef ANA_COLOR_CON_PDF
    if (cs->tinte_propio && cs->tinte_ctx) funcion_libre((Funcion *)cs->tinte_ctx);
#endif
    free(cs->tabla1);
    free(cs->tabla_cal);
    free(cs->consulta);
    color_espacio_libre(cs->base);
    free(cs);
}
