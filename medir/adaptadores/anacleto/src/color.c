// Espacios de color de PDF y conversión a RGB.
//
// Ataca al fractal, la malla y el abismo: en esas páginas se convierten
// millones de muestras. Todo lo caro se prepara una vez y queda en tablas de
// 256 entradas como mucho: cada Indexed, cada función de tinte y cada /Decode
// con función se convierten a 8 bits por componente, y después convertir un
// píxel es multiplicar y buscar.
//
// No incluye anacleto.h a propósito: no depende del rasterizador y debe
// compilarse solo, también antes de que pdf.h exista.

#include "color.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define COLOR_MAX 16  // componentes que se manejan en la pila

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

// DeviceCMYK a RGB. La especificación deja la fórmula al visor; esta es la
// sustractiva clásica: el negro multiplica a los otros tres.
static void cmyk_a_rgb(const float *e, float *rgb) {
    float k = 1.0f - e[3];
    rgb[0] = (1.0f - e[0]) * k;
    rgb[1] = (1.0f - e[1]) * k;
    rgb[2] = (1.0f - e[2]) * k;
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
        float n = cs->negro[0];
        float xyz[3];
        if (a < n) a = 0.0f;
        else if (n < 1.0f) a = (a - n) / (1.0f - n);
        a = a > 0.0f ? powf(a, cs->gamma[0]) : 0.0f;
        xyz[0] = cs->blanco[0] * a;
        xyz[1] = cs->blanco[1] * a;
        xyz[2] = cs->blanco[2] * a;
        xyz_a_rgb(xyz, rgb);
        break;
    }
    case CE_CALRGB: {
        float comp[3];
        float xyz[3];
        for (i = 0; i < 3; i++) {
            float v = e[i];
            float n = cs->negro[i];
            if (!(v > 0.0f)) v = 0.0f;
            else if (v > 1.0f) v = 1.0f;
            if (v < n) v = 0.0f;
            else if (n < 1.0f) v = (v - n) / (1.0f - n);
            comp[i] = powf(v, cs->gamma[i]);
        }
        for (i = 0; i < 3; i++)
            xyz[i] = cs->matriz[3 * i] * comp[0] + cs->matriz[3 * i + 1] * comp[1] +
                     cs->matriz[3 * i + 2] * comp[2];
        xyz[0] *= cs->blanco[0];
        xyz[1] *= cs->blanco[1];
        xyz[2] *= cs->blanco[2];
        xyz_a_rgb(xyz, rgb);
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
        if (b < cs->rango[0]) b = cs->rango[0];
        else if (b > cs->rango[1]) b = cs->rango[1];
        fy = (l + 16.0f) / 116.0f;
        fx = fy + a / 500.0f;
        fz = fy - b / 200.0f;
        xr = fx * fx * fx > epsilon ? fx * fx * fx : (116.0f * fx - 16.0f) / kappa;
        yr = fy * fy * fy > epsilon ? fy * fy * fy : (116.0f * fy - 16.0f) / kappa;
        zr = fz * fz * fz > epsilon ? fz * fz * fz : (116.0f * fz - 16.0f) / kappa;
        xyz[0] = xr * cs->blanco[0];
        xyz[1] = yr * cs->blanco[1];
        xyz[2] = zr * cs->blanco[2];
        xyz_a_rgb(xyz, rgb);
        break;
    }
    case CE_INDEXADO: {
        int idx;
        float comp[COLOR_MAX];
        if (!cs->base || !cs->consulta) break;
        if (!(e[0] > 0.0f)) idx = 0;
        else if (e[0] >= (float)cs->hival) idx = cs->hival;
        else idx = (int)(e[0] + 0.5f);
        // Se rellena entero: la base puede leer más componentes de los que
        // trae la consulta y el resto debe valer 0, no basura.
        for (j = 0; j < COLOR_MAX; j++)
            comp[j] = j < cs->n_base
                          ? (float)cs->consulta[(size_t)idx * (size_t)cs->n_base + (size_t)j] /
                                255.0f
                          : 0.0f;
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
    free(cs->tabla1);
    cs->tabla1 = tabla;
}

void color_convertir(const ColorEspacio *cs, const float *entrada, int n, uint8_t *rgb) {
    float e[COLOR_MAX];
    float res[3];
    int i;
    if (!rgb) return;
    if (!cs) {
        rgb[0] = rgb[1] = rgb[2] = 0;
        return;
    }
    for (i = 0; i < COLOR_MAX; i++) e[i] = 0.0f;
    for (i = 0; i < cs->n && i < n && i < COLOR_MAX && entrada; i++) e[i] = entrada[i];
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
    cs->rango[0] = -100.0f;
    cs->rango[1] = 100.0f;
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
    preparar_tabla1(cs);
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
    return cs;
}

ColorEspacio *color_lab(const float blanco[3], float rmin, float rmax) {
    ColorEspacio *cs = nuevo_espacio(CE_LAB, 3);
    if (!cs) return NULL;
    if (blanco) {
        memcpy(cs->blanco, blanco, 3 * sizeof(float));
    } else {
        cs->blanco[0] = 0.9642f;
        cs->blanco[1] = 1.0f;
        cs->blanco[2] = 0.8249f;
    }
    cs->rango[0] = rmin < rmax ? rmin : rmax;
    cs->rango[1] = rmin < rmax ? rmax : rmin;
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

// ------------------------------------------------------------------ /Decode

void transferencia_aplicar(const Transferencia *t, const float *entrada, float *salida) {
    int i;
    if (!t || !salida) return;
    for (i = 0; i < t->n; i++) {
        float x = entrada ? entrada[i] : 0.0f;
        const float *tabla = t->tabla ? t->tabla[i] : NULL;
        if (tabla) {
            float d0 = t->dmin[i];
            float d1 = t->dmax[i];
            float p;
            if (!(x > d0)) x = d0;
            else if (x > d1) x = d1;
            p = d1 > d0 ? (x - d0) / (d1 - d0) * 255.0f : 0.0f;
            if (!(p < 255.0f)) {
                salida[i] = tabla[255];
            } else {
                int k = (int)p;
                float f = p - (float)k;
                salida[i] = tabla[k] * (1.0f - f) + tabla[k + 1] * f;
            }
        } else {
            salida[i] = t->min[i] + x * (t->max[i] - t->min[i]);
        }
    }
}

void transferencia_libre(Transferencia *t) {
    int i;
    if (!t) return;
    if (t->tabla) {
        for (i = 0; i < t->n; i++) free(t->tabla[i]);
    }
    free(t->tabla);
    free(t->min);
    free(t->max);
    free(t->dmin);
    free(t->dmax);
    free(t);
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
//   double         pdf_num(const PdfObj *);
//   const char    *pdf_nombre(const PdfObj *);
//   const uint8_t *pdf_cadena(const PdfObj *, size_t *n);
//   const uint8_t *pdf_stream(const PdfObj *, size_t *n);
//
// con las constantes PDF_ARRAY, PDF_DICT, PDF_STREAM, PDF_NOMBRE, PDF_NUM,
// PDF_BOOL y PDF_CADENA. pdf_dict_get también mira el diccionario de un flujo.
// Si pdf.h acaba tomando el documento en dict_get, array_get, num o stream, se
// cambia este bloque y nada más.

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
    return o ? pdf_num(o) : 0.0;
}

static int obj_array_p(const PdfObj *o) {
    return o && pdf_tipo(o) == PDF_ARRAY;
}

static int obj_largo(const PdfObj *o) {
    return o ? pdf_array_len(o) : 0;
}

// Bytes de una cadena o de un flujo. El flujo llega tal cual: si trae filtros,
// los expande quien llame (color_indexado recibe los bytes ya listos).
static const uint8_t *obj_bytes(const PdfObj *o, size_t *n) {
    size_t largo = 0;
    const uint8_t *datos;
    if (n) *n = 0;
    if (!o) return NULL;
    if (pdf_tipo(o) == PDF_CADENA) datos = pdf_cadena(o, &largo);
    else if (pdf_tipo(o) == PDF_STREAM) datos = pdf_stream(o, &largo);
    else return NULL;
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

// Función de PDF lista para evaluar. Los tipos 2 y 3 se interpretan aquí; el
// tipo 4 se delega en el evaluador que registre el intérprete.
typedef struct Funcion {
    int tipo;        // 2, 3 o 4
    int n, m;        // entradas y salidas
    float *dominio;  // 2n
    // tipo 2
    float *c0;
    float *c1;
    float exponente;
    // tipo 3
    struct Funcion **subs;
    int n_subs;
    int n_limites;
    float *limites;
    int n_codificar;
    float *codificar;
    int n_decodificar;
    float *decodificar;
    // tipo 4
    const PdfObj *obj4;
} Funcion;

static void funcion_libre(Funcion *f) {
    int i;
    if (!f) return;
    free(f->dominio);
    free(f->c0);
    free(f->c1);
    free(f->limites);
    free(f->codificar);
    free(f->decodificar);
    for (i = 0; i < f->n_subs; i++) funcion_libre(f->subs[i]);
    free(f->subs);
    free(f);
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

static Funcion *funcion_pdf(PdfDoc *d, const PdfObj *o) {
    Funcion *f;
    const PdfObj *ft;
    int tipo;
    if (!o) return NULL;
    ft = obj_clave(d, o, "FunctionType");
    tipo = obj_numero_p(ft) ? (int)obj_numero(ft) : 0;
    // Los tipos 0 y 1 no se interpretan: se ignora la función.
    if (tipo != 2 && tipo != 3 && tipo != 4) return NULL;
    f = calloc(1, sizeof *f);
    if (!f) return NULL;
    f->tipo = tipo;
    f->n = 1;
    f->m = 1;
    f->exponente = 1.0f;
    if (tipo == 2) {
        int n0 = 0, n1 = 0, i;
        float *c0 = numeros_array(d, obj_clave(d, o, "C0"), &n0);
        float *c1 = numeros_array(d, obj_clave(d, o, "C1"), &n1);
        f->m = n0 > n1 ? n0 : n1;
        if (f->m < 1) f->m = 1;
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
        int i;
        if (k < 1) {
            funcion_libre(f);
            return NULL;
        }
        f->subs = calloc((size_t)k, sizeof *f->subs);
        if (!f->subs) {
            funcion_libre(f);
            return NULL;
        }
        f->n_subs = k;
        for (i = 0; i < k; i++) f->subs[i] = funcion_pdf(d, obj_indice(d, fs, i));
        if (f->subs[0]) {
            f->n = f->subs[0]->n;
            f->m = f->subs[0]->m;
        }
        leer_dominio(d, f, o);
        f->limites = numeros_array(d, obj_clave(d, o, "Bounds"), &f->n_limites);
        f->codificar = numeros_array(d, obj_clave(d, o, "Encode"), &f->n_codificar);
        f->decodificar = numeros_array(d, obj_clave(d, o, "Decode"), &f->n_decodificar);
    } else {
        int nr = 0;
        float *r;
        f->n = componentes_dominio(d, o);
        r = numeros_array(d, obj_clave(d, o, "Range"), &nr);
        f->m = nr >= 2 ? nr / 2 : 1;
        free(r);
        leer_dominio(d, f, o);
        f->obj4 = o;
    }
    return f;
}

// Evalúa la función con n_in entradas y escribe n_out salidas.
static void funcion_eval(const Funcion *f, int n_in, const float *in, int n_out, float *out) {
    int i, j;
    float x[COLOR_MAX];
    if (!f || !out) return;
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
    if (f->tipo == 2) {
        float p;
        if (!f->c0 || !f->c1) return;
        p = x[0] > 0.0f ? powf(x[0], f->exponente) : 0.0f;
        for (j = 0; j < f->m && j < n_out; j++)
            out[j] = f->c0[j] + p * (f->c1[j] - f->c0[j]);
    } else if (f->tipo == 3) {
        int k = 0;
        float b0, b1, t, entrada;
        float sub[COLOR_MAX];
        while (k < f->n_subs - 1 && k < f->n_limites && x[0] > f->limites[k]) k++;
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
        if (f->subs && k < f->n_subs) funcion_eval(f->subs[k], 1, &entrada, COLOR_MAX, sub);
        for (j = 0; j < f->m && j < n_out; j++) {
            float d0 = 0.0f, d1 = 1.0f;
            if (f->decodificar && 2 * j + 1 < f->n_decodificar) {
                d0 = f->decodificar[2 * j];
                d1 = f->decodificar[2 * j + 1];
            }
            out[j] = d0 + sub[j] * (d1 - d0);
        }
    } else if (f->tipo == 4) {
        if (g_func4) {
            if (!g_func4(g_func4_ctx, f->obj4, f->n, x, n_out, out))
                for (j = 0; j < n_out; j++) out[j] = 0.0f;
        } else {
            for (j = 0; j < n_out && j < COLOR_MAX; j++) out[j] = x[j];
        }
    }
}

// Adapta una función PDF a la interfaz de tinte de los espacios.
static int tinte_funcion(void *ctx, int n_in, const float *in, int n_out, float *out) {
    funcion_eval((const Funcion *)ctx, n_in, in, n_out, out);
    return 1;
}

// ------------------------------------------------------------------ espacios desde PDF

static ColorEspacio *espacio_pdf(PdfDoc *d, const PdfObj *obj, int profundidad) {
    const PdfObj *familia;
    const char *nom;
    if (!d || !obj || profundidad > 8) return NULL;
    obj = pdf_resolver(d, obj);
    if (!obj) return NULL;
    if (obj_nombre_p(obj)) {
        nom = obj_nombre(obj);
        if (!nom) return NULL;
        if (!strcmp(nom, "DeviceGray") || !strcmp(nom, "G")) return color_gray();
        if (!strcmp(nom, "DeviceRGB") || !strcmp(nom, "RGB")) return color_rgb();
        if (!strcmp(nom, "DeviceCMYK") || !strcmp(nom, "CMYK")) return color_cmyk();
        return NULL;  // Pattern y nombres desconocidos no son un color
    }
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
        float rango[2] = {-100.0f, 100.0f};
        const PdfObj *r = obj_clave(d, dic, "Range");
        int i;
        leer_tres(d, obj_clave(d, dic, "WhitePoint"), blanco);
        for (i = 0; i < 2 && obj_array_p(r) && i < obj_largo(r); i++) {
            const PdfObj *v = obj_indice(d, r, i);
            if (obj_numero_p(v)) rango[i] = (float)obj_numero(v);
        }
        return color_lab(blanco, rango[0], rango[1]);
    }
    if (!strcmp(nom, "Indexed")) {
        ColorEspacio *base = espacio_pdf(d, obj_indice(d, obj, 1), profundidad + 1);
        const PdfObj *hi = obj_indice(d, obj, 2);
        const uint8_t *consulta;
        size_t nb = 0;
        int hival = obj_numero_p(hi) ? (int)obj_numero(hi) : 0;
        consulta = obj_bytes(obj_indice(d, obj, 3), &nb);
        return color_indexado(base, hival, consulta, nb);
    }
    if (!strcmp(nom, "ICCBased")) {
        const PdfObj *dic = obj_indice(d, obj, 1);
        int n = (int)numero_clave(d, dic, "N", 3);
        ColorEspacio *alterno = espacio_pdf(d, obj_clave(d, dic, "Alternate"), profundidad + 1);
        // El perfil no se interpreta: se usa el alternativo o, sin él, /N.
        return color_iccbased(alterno, n);
    }
    if (!strcmp(nom, "Separation")) {
        ColorEspacio *alterno = espacio_pdf(d, obj_indice(d, obj, 2), profundidad + 1);
        Funcion *f = funcion_pdf(d, obj_indice(d, obj, 3));
        ColorEspacio *cs = color_separation(alterno, f ? tinte_funcion : NULL, f);
        if (cs) cs->tinte_propio = f ? 1 : 0;
        else funcion_libre(f);
        return cs;
    }
    if (!strcmp(nom, "DeviceN")) {
        const PdfObj *nombres = obj_indice(d, obj, 1);
        int n = obj_array_p(nombres) ? obj_largo(nombres) : 0;
        ColorEspacio *alterno = espacio_pdf(d, obj_indice(d, obj, 2), profundidad + 1);
        Funcion *f = funcion_pdf(d, obj_indice(d, obj, 3));
        ColorEspacio *cs = color_devicen(alterno, n, f ? tinte_funcion : NULL, f);
        if (cs) cs->tinte_propio = f ? 1 : 0;
        else funcion_libre(f);
        return cs;
    }
    return NULL;  // Pattern (con o sin base) lo resuelve el módulo de dibujo
}

Transferencia *transferencia_pdf(PdfDoc *d, const PdfObj *decode, int n) {
    Transferencia *t;
    int i;
    if (!d || !decode || n <= 0) return NULL;
    decode = pdf_resolver(d, decode);
    if (!obj_array_p(decode)) return NULL;
    t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->n = n;
    t->min = calloc((size_t)n, sizeof(float));
    t->max = malloc((size_t)n * sizeof(float));
    t->dmin = calloc((size_t)n, sizeof(float));
    t->dmax = malloc((size_t)n * sizeof(float));
    t->tabla = calloc((size_t)n, sizeof(float *));
    if (!t->min || !t->max || !t->dmin || !t->dmax || !t->tabla) {
        transferencia_libre(t);
        return NULL;
    }
    for (i = 0; i < n; i++) {
        const PdfObj *a = obj_indice(d, decode, 2 * i);
        const PdfObj *b = obj_indice(d, decode, 2 * i + 1);
        const PdfObj *fn = NULL;
        t->min[i] = 0.0f;
        t->max[i] = 1.0f;
        t->dmin[i] = 0.0f;
        t->dmax[i] = 1.0f;
        if (a && obj_clave(d, a, "FunctionType")) fn = a;
        else if (b && obj_clave(d, b, "FunctionType")) fn = b;
        if (fn) {
            Funcion *f = funcion_pdf(d, fn);
            if (f) {
                float *tabla = malloc(256 * sizeof(float));
                if (tabla) {
                    int k;
                    t->dmin[i] = f->dominio ? f->dominio[0] : 0.0f;
                    t->dmax[i] = f->dominio ? f->dominio[1] : 1.0f;
                    for (k = 0; k < 256; k++) {
                        float x = t->dmin[i] + (t->dmax[i] - t->dmin[i]) * (float)k / 255.0f;
                        float y = 0.0f;
                        funcion_eval(f, 1, &x, 1, &y);
                        tabla[k] = y;
                    }
                    t->tabla[i] = tabla;
                }
                funcion_libre(f);
                continue;
            }
        }
        if (a && obj_numero_p(a)) t->min[i] = (float)obj_numero(a);
        if (b && obj_numero_p(b)) t->max[i] = (float)obj_numero(b);
    }
    return t;
}

#else  // sin pdf.h

Transferencia *transferencia_pdf(PdfDoc *d, const PdfObj *decode, int n) {
    (void)d;
    (void)decode;
    (void)n;
    return NULL;
}

#endif  // ANA_COLOR_CON_PDF

// ------------------------------------------------------------------ entrada pública

ColorEspacio *color_espacio(PdfDoc *d, const PdfObj *obj) {
#ifdef ANA_COLOR_CON_PDF
    return espacio_pdf(d, obj, 0);
#else
    (void)d;
    (void)obj;
    return NULL;
#endif
}

void color_espacio_libre(ColorEspacio *cs) {
    if (!cs) return;
#ifdef ANA_COLOR_CON_PDF
    if (cs->tinte_propio && cs->tinte_ctx) funcion_libre((Funcion *)cs->tinte_ctx);
#endif
    free(cs->tabla1);
    free(cs->consulta);
    color_espacio_libre(cs->base);
    free(cs);
}
