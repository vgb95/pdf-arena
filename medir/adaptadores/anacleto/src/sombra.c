// sombra.c: sombreados PDF evaluados por píxel (tipos 1 a 7).
//
// Ataca a tres monstruos de la arena:
//   - la malla (tipo 5): retícula de 3000x3000 vértices con coordenadas de 16
//     bits, /Decode y pliegues. Se lee en flujo, fila a fila, y se rasteriza con
//     cobertura y un búfer de peso que resuelve el orden de los pliegues. Los
//     triángulos grandes se recorren con una máscara de bloques: los que cubre
//     enteros se pintan de una vez y los que no toca se saltan.
//   - el oráculo (tipo 1): una función carísima por píxel. Se evalúa por celdas
//     con tolerancia y solo se baja a píxel donde la función deja de ser suave.
//   - el fractal (tipo 1): la misma vía con funciones suaves y recortes pequeños.
//
// Los gradientes (tipos 2 y 3) y las mallas de parches (tipos 4, 6 y 7) van por
// el mismo camino general.
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#endif

#if defined(__clang__)
#pragma STDC FP_CONTRACT OFF
#endif

#include "color.h"
#include "sombra.h"
#include "hilos.h"

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

// ---------------------------------------------------------------- constantes

#define CELDA 16        // lado de la celda adaptativa del tipo 1
#define TOL_CELDA (0.25 / 255.0)  // variación de color tolerada dentro de una celda
#define PARCHE_PASOS 8  // teselado de los parches Coons y tensor
#define BLOQUE 8        // lado de los bloques de la máscara jerárquica de mallas
#define GRUPO_COL 8     // columnas por grupo en el camino de oclusión inversa
// Tope de /VerticesPerRow en el tipo 5: dos filas de 1 M de vértices con el
// máximo de componentes (34 floats) ocupan ~285 MB. Más que eso es una
// petición desmedida del documento, no un sombreado que se pueda dibujar.
#define MALLA_MAX_COLUMNAS (1 << 20)

// ---------------------------------------------------------------- lienzo

static inline int lienzo_sombra_valido(const LienzoSombra *l) {
    return l && l->datos && l->ancho > 0 && l->alto > 0 &&
           (l->canales == 1 || l->canales == 3 || l->canales == 4);
}

static inline unsigned char *lienzo_pixel(const LienzoSombra *l, int x, int y) {
    return l->datos + ((size_t)y * (size_t)l->ancho + (size_t)x) * (size_t)l->canales;
}

static inline unsigned char a_byte(float v) {
    if (!(v > 0.0f)) return 0;  // también atrapa NaN
    if (v >= 1.0f) return 255;
    return (unsigned char)(v * 255.0f + 0.5f);
}

static inline void lienzo_poner(LienzoSombra *l, int x, int y, const float rgb[3]) {
    unsigned char *p = lienzo_pixel(l, x, y);
    if (l->canales == 1) {
        p[0] = a_byte(0.299f * rgb[0] + 0.587f * rgb[1] + 0.114f * rgb[2]);
    } else {
        p[0] = a_byte(rgb[0]);
        p[1] = a_byte(rgb[1]);
        p[2] = a_byte(rgb[2]);
        if (l->canales == 4) p[3] = 255;
    }
}

static inline void lienzo_leer(const LienzoSombra *l, int x, int y, float rgb[3]) {
    const unsigned char *p = lienzo_pixel(l, x, y);
    if (l->canales == 1) {
        rgb[0] = rgb[1] = rgb[2] = p[0] / 255.0f;
    } else {
        rgb[0] = p[0] / 255.0f;
        rgb[1] = p[1] / 255.0f;
        rgb[2] = p[2] / 255.0f;
    }
}

static inline void lienzo_mezclar(LienzoSombra *l, int x, int y, const float rgb[3], float c) {
    if (!(c > 0.0f)) return;
    if (c >= 0.999f) {
        lienzo_poner(l, x, y, rgb);
        return;
    }
    unsigned char *p = lienzo_pixel(l, x, y);
    float fondo[3];
    lienzo_leer(l, x, y, fondo);
    float r[3];
    for (int i = 0; i < 3; i++) r[i] = c * rgb[i] + (1.0f - c) * fondo[i];
    if (l->canales == 1) {
        p[0] = a_byte(0.299f * r[0] + 0.587f * r[1] + 0.114f * r[2]);
    } else {
        p[0] = a_byte(r[0]);
        p[1] = a_byte(r[1]);
        p[2] = a_byte(r[2]);
        if (l->canales == 4) p[3] = a_byte(c + (1.0f - c) * (p[3] / 255.0f));
    }
}

// ---------------------------------------------------------------- geometría

// Inversa de una matriz afín. Devuelve 0 si es singular o no finita.
static int matriz_inversa(Matriz m, Matriz *inv) {
    double det = m.a * m.d - m.b * m.c;
    double escala = fabs(m.a * m.d) + fabs(m.b * m.c);
    if (!isfinite(det) || fabs(det) <= 1e-15 * (escala > 0.0 ? escala : 1.0)) return 0;
    double id = 1.0 / det;
    inv->a = m.d * id;
    inv->b = -m.b * id;
    inv->c = -m.c * id;
    inv->d = m.a * id;
    inv->e = -(inv->a * m.e + inv->c * m.f);
    inv->f = -(inv->b * m.e + inv->d * m.f);
    return 1;
}

// Píxeles cuyo centro cae dentro del recorte y del lienzo.
static int rango_pixeles(Rect clip, int ancho, int alto, int *x0, int *y0, int *x1, int *y1) {
    if (!(clip.x0 <= clip.x1) || !(clip.y0 <= clip.y1)) return 0;  // también atrapa NaN
    double cx0 = fmax(clip.x0, -1.0), cy0 = fmax(clip.y0, -1.0);
    double cx1 = fmin(clip.x1, (double)ancho + 1.0), cy1 = fmin(clip.y1, (double)alto + 1.0);
    if (!(cx0 <= cx1) || !(cy0 <= cy1)) return 0;
    int ix0 = (int)ceil(cx0 - 0.5), iy0 = (int)ceil(cy0 - 0.5);
    int ix1 = (int)ceil(cx1 - 0.5) - 1, iy1 = (int)ceil(cy1 - 0.5) - 1;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > ancho - 1) ix1 = ancho - 1;
    if (iy1 > alto - 1) iy1 = alto - 1;
    if (ix0 > ix1 || iy0 > iy1) return 0;
    *x0 = ix0; *y0 = iy0; *x1 = ix1; *y1 = iy1;
    return 1;
}

// ---------------------------------------------------------------- color

void sombra_color_estandar(void *ctx, const double *comp, float rgb[3]) {
    int n = (int)(intptr_t)ctx;
    if (n <= 0) {
        rgb[0] = rgb[1] = rgb[2] = 0.0f;
        return;
    }
    switch (n) {
    case 1:
        rgb[0] = rgb[1] = rgb[2] = (float)comp[0];
        break;
    case 4:
        color_cmyk_a_rgb((float)comp[0], (float)comp[1], (float)comp[2], (float)comp[3], rgb);
        break;
    default:
        for (int i = 0; i < 3; i++) rgb[i] = (float)(i < n ? comp[i] : 0.0);
        break;
    }
}

// Recorta un componente a [0, 1]. Un NaN pasa tal cual, como antes: no es
// menor que 0 ni mayor que 1, y a_byte lo convierte en 0.
static inline float recortar01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static inline void aplicar_color(const SombraDef *def, const double *comp, float rgb[3]) {
    if (!def->a_rgb && def->ncomp == 3) {
        // Caso corriente de la malla: tres componentes y sin máscara propia.
        // Recorte directo de cada componente, sin bucle ni llamada.
        rgb[0] = recortar01((float)comp[0]);
        rgb[1] = recortar01((float)comp[1]);
        rgb[2] = recortar01((float)comp[2]);
        return;
    }
    if (def->a_rgb) def->a_rgb(def->ctx_color, comp, rgb);
    else sombra_color_estandar((void *)(intptr_t)def->ncomp, comp, rgb);
    for (int i = 0; i < 3; i++) {
        if (!(rgb[i] > 0.0f)) rgb[i] = 0.0f;
        else if (rgb[i] > 1.0f) rgb[i] = 1.0f;
    }
}

// ---------------------------------------------------------------- lector de bits

// Flujo de bits empaquetado como en las mallas PDF: el bit más significativo
// primero, en orden de bytes.
typedef struct {
    const unsigned char *datos;
    size_t len, pos;
    uint64_t ac;  // acumulador: los `bits` bits bajos son los que quedan por leer
    int bits;
    int fin;      // se intentó leer más allá del final
} LectorBits;

static inline void lb_rellenar(LectorBits *lb) {
    while (lb->bits <= 56 && lb->pos < lb->len) {
        lb->ac = (lb->ac << 8) | lb->datos[lb->pos++];
        lb->bits += 8;
    }
}

static inline uint32_t lb_leer(LectorBits *lb, int n) {
    if (n <= 0) return 0;
    if (lb->bits < n) {
        lb_rellenar(lb);
        if (lb->bits < n) {
            lb->fin = 1;
            return 0;
        }
    }
    uint32_t v = (uint32_t)((lb->ac >> (lb->bits - n)) & (((uint64_t)1 << n) - 1));
    lb->bits -= n;
    return v;
}

static inline void lb_alinear(LectorBits *lb) {
    lb->bits -= lb->bits & 7;  // descarta los bits que sobran del byte en curso
}

// Lee una coordenada (x, y) de una malla, decodificada.
static void leer_coord(LectorBits *lb, const SombraDef *def, float *dst) {
    int bc = def->bits_coord;
    uint32_t vx = lb_leer(lb, bc);
    uint32_t vy = lb_leer(lb, bc);
    double mx = (double)(((uint64_t)1 << bc) - 1);
    dst[0] = (float)(def->decode[0] + (double)vx * (def->decode[1] - def->decode[0]) / mx);
    dst[1] = (float)(def->decode[2] + (double)vy * (def->decode[3] - def->decode[2]) / mx);
}

// Lee un color de ncomp (o 1 si con_funcion) componentes, decodificado.
static void leer_color(LectorBits *lb, const SombraDef *def, float *dst) {
    int bm = def->bits_comp;
    int nc = def->con_funcion ? 1 : def->ncomp;
    double mc = (double)(((uint64_t)1 << bm) - 1);
    if (nc < 1) nc = 1;
    if (nc > SOMBRA_MAX_COMP) nc = SOMBRA_MAX_COMP;
    for (int k = 0; k < nc; k++) {
        uint32_t v = lb_leer(lb, bm);
        dst[k] = (float)(def->decode[4 + 2 * k] +
                         (double)v * (def->decode[5 + 2 * k] - def->decode[4 + 2 * k]) / mc);
    }
}

// Lee un vértice de malla: x, y y los componentes de color, decodificados.
static int leer_vertice(LectorBits *lb, const SombraDef *def, float *dst) {
    leer_coord(lb, def, dst);
    leer_color(lb, def, dst + 2);
    return !lb->fin;
}

// ---------------------------------------------------------------- malla

static inline uint32_t empaquetar_rgb(const float rgb[3]) {
    return (UINT32_C(255) << 24) | ((uint32_t)a_byte(rgb[2]) << 16) |
           ((uint32_t)a_byte(rgb[1]) << 8) | (uint32_t)a_byte(rgb[0]);
}

// Estado del rasterizado de mallas: ventana del recorte y búfer de submuestras
// en orden estricto de pintado (el último triángulo que cubre una submuestra
// sobrescribe el anterior, sin sumar coberturas ni mezclar capas plegadas).
typedef struct {
    LienzoSombra *l;
    const SombraDef *def;
    FuncEval fn;
    void *fnctx;
    Matriz m;       // del espacio del sombreado al lienzo
    uint32_t *sub;  // n_sub muestras RGBA empaquetadas por píxel (a=255 si pintada, 0 si vacía)
    int sub_propio; // 1 si `sub` lo reservó Malla y debe liberarlo malla_terminar
    int x0, y0, ancho, alto;
    int muestras;    // 2 (2x2 por píxel) en lienzos pequeños; 1 (centro) en los grandes
    int n_sub;       // muestras * muestras (1 o 4)
    int puede_sub;   // cabe en memoria el búfer de submuestras
} Malla;

static inline void malla_evalua_color(const Malla *m, const double *interp,
                                      double *comp_out, float rgb[3]) {
    if (m->def->con_funcion && m->fn) {
        double t = interp[0];
        m->fn(m->fnctx, &t, comp_out);
        aplicar_color(m->def, comp_out, rgb);
    } else {
        aplicar_color(m->def, interp, rgb);
    }
}

static void malla_iniciar(Malla *m, LienzoSombra *l, const SombraDef *def, Matriz mat,
                          FuncEval fn, void *fnctx,
                          int x0, int y0, int x1, int y1) {
    m->l = l;
    m->def = def;
    m->fn = fn;
    m->fnctx = fnctx;
    m->m = mat;
    m->x0 = x0;
    m->y0 = y0;
    m->ancho = x1 - x0 + 1;
    m->alto = y1 - y0 + 1;
    m->sub = NULL;
    m->sub_propio = 0;
    size_t n = (size_t)m->ancho * (size_t)m->alto;
    m->muestras = n <= ((size_t)1 << 20) ? 2 : 1;
    m->n_sub = m->muestras * m->muestras;
    m->puede_sub = (def->tipo == SOMBRA_MALLA_RETICULA ||
                    def->tipo == SOMBRA_PARCHE_COONS ||
                    def->tipo == SOMBRA_PARCHE_TENSOR) &&
                   n > 0 && n * (size_t)m->n_sub <= (size_t)32 * 1024 * 1024;
}

static inline int malla_asegurar_sub(Malla *m) {
    if (m->sub) return 1;
    if (!m->puede_sub) return 0;
    size_t total = (size_t)m->ancho * (size_t)m->alto * (size_t)m->n_sub;
    m->sub = a_calloc(total, sizeof(uint32_t));
    if (m->sub) {
        m->sub_propio = 1;
        return 1;
    }
    m->puede_sub = 0;
    return 0;
}

// Lleva al espacio del lienzo n vértices consecutivos del flujo (x, y y los
// componentes de color). La matriz del sombreado compuesta con la CTM es la
// que relaciona el espacio del sombreado con los píxeles.
static void malla_transforma(const Malla *m, float *v, int n, int paso) {
    for (int i = 0; i < n; i++, v += paso) {
        Punto p = matriz_aplica(m->m, (Punto){v[0], v[1]});
        v[0] = (float)p.x;
        v[1] = (float)p.y;
    }
}

static void malla_volcar_sub(LienzoSombra *l, const uint32_t *sub, int n_sub,
                             int x0, int y0, int ancho, int alto) {
    if (!l || !sub) return;
    for (int y = 0; y < alto; y++) {
        int py = y0 + y;
        const uint32_t *fila = sub + (size_t)y * (size_t)ancho * (size_t)n_sub;
        for (int x = 0; x < ancho; x++) {
            const uint32_t *s = fila + (size_t)x * (size_t)n_sub;
            unsigned sr = 0, sg = 0, sb = 0, hits = 0;
            for (int k = 0; k < n_sub; k++) {
                uint32_t v = s[k];
                if (v) {
                    sr += v & 255u;
                    sg += (v >> 8) & 255u;
                    sb += (v >> 16) & 255u;
                    hits++;
                }
            }
            if (!hits) continue;
            unsigned char *q = lienzo_pixel(l, x0 + x, py);
            if (hits == (unsigned)n_sub) {
                unsigned inv = (unsigned)n_sub;
                unsigned char r = (unsigned char)((sr + (inv >> 1)) / inv);
                unsigned char g = (unsigned char)((sg + (inv >> 1)) / inv);
                unsigned char b = (unsigned char)((sb + (inv >> 1)) / inv);
                if (l->canales == 1) {
                    q[0] = (unsigned char)(0.299f * r + 0.587f * g + 0.114f * b + 0.5f);
                } else {
                    q[0] = r; q[1] = g; q[2] = b;
                    if (l->canales == 4) q[3] = 255;
                }
            } else {
                float w = (float)hits / (float)n_sub;
                float iw = 1.0f - w;
                float pr = (float)sr / (float)(255.0f * n_sub);
                float pg = (float)sg / (float)(255.0f * n_sub);
                float pb = (float)sb / (float)(255.0f * n_sub);
                float fondo[3];
                lienzo_leer(l, x0 + x, py, fondo);
                float rgb[3] = {pr + iw * fondo[0], pg + iw * fondo[1], pb + iw * fondo[2]};
                float alfa = l->canales == 4 ? w + iw * (q[3] / 255.0f) : 1.0f;
                lienzo_poner(l, x0 + x, py, rgb);
                if (l->canales == 4) q[3] = a_byte(alfa);
            }
        }
    }
}

static void malla_terminar(Malla *m) {
    if (!m->sub) return;
    if (m->sub_propio) {
        malla_volcar_sub(m->l, m->sub, m->n_sub, m->x0, m->y0, m->ancho, m->alto);
        free(m->sub);
        m->sub = NULL;
        m->sub_propio = 0;
    }
}

static inline void malla_frag_mask(Malla *m, int x, int y, unsigned mask, const float rgb[3]) {
    if (malla_asegurar_sub(m)) {
        uint32_t px = empaquetar_rgb(rgb);
        uint32_t *s = m->sub + ((size_t)(y - m->y0) * (size_t)m->ancho + (size_t)(x - m->x0)) *
                                   (size_t)m->n_sub;
        if (m->n_sub == 1) {
            if (mask) s[0] = px;
        } else {
            if (mask == 0xFu) {
                s[0] = px; s[1] = px; s[2] = px; s[3] = px;
            } else {
                if (mask & 1u) s[0] = px;
                if (mask & 2u) s[1] = px;
                if (mask & 4u) s[2] = px;
                if (mask & 8u) s[3] = px;
            }
        }
        return;
    }
    unsigned hits = (mask & 1u) + ((mask >> 1) & 1u) + ((mask >> 2) & 1u) + ((mask >> 3) & 1u);
    float cob = (float)hits / (float)m->n_sub;
    lienzo_mezclar(m->l, x, y, rgb, cob);
}

// Constantes de un triángulo Gouraud que no cambian de un píxel a otro.
typedef struct {
    double d0x, d1x, d2x;  // avance de las funciones de arista por píxel en x
    double d0y, d1y, d2y;  // y por fila
    double u0, u1, u2;     // holgura de una muestra respecto al centro del píxel
    double inv_area;
    int n;                    // muestras por lado: 1 (centro), 2 o 4
    double paso_m;            // 1/n
    const float *ca, *cb, *cc; // color en los vértices
} Gouraud;

// Pinta un píxel: prueba exacta de aristas, cobertura y color interpolado.
static void malla_pixel(Malla *m, const Gouraud *g, int x, int y, double r0, double r1,
                        double r2, double *comp, float rgb[3]) {
    if (!(r0 >= -g->u0 && r1 >= -g->u1 && r2 >= -g->u2)) return;
    unsigned mask = 0;
    if (m->muestras == 1 && g->n == 1) {
        if (r0 >= 0.0 && r1 >= 0.0 && r2 >= 0.0) mask = 1u;
    } else if (r0 >= g->u0 && r1 >= g->u1 && r2 >= g->u2) {
        mask = m->muestras == 1 ? 1u : 0xFu;
    } else if (!m->puede_sub && g->n > 1) {
        // Sin búfer de submuestras (mallas libres/parches): cobertura exacta
        // g->n x g->n (2x2 o 4x4) para igualar la referencia suavizada.
        int n = g->n;
        double paso = g->paso_m;
        int dentro = 0;
        for (int sy = 0; sy < n; sy++) {
            double oy = (sy + 0.5) * paso - 0.5;
            double e0 = r0 + oy * g->d0y, e1 = r1 + oy * g->d1y, e2 = r2 + oy * g->d2y;
            for (int sx = 0; sx < n; sx++) {
                double ox = (sx + 0.5) * paso - 0.5;
                if (e0 + ox * g->d0x > 0.0 && e1 + ox * g->d1x > 0.0 &&
                    e2 + ox * g->d2x > 0.0)
                    dentro++;
            }
        }
        if (!dentro) return;
        double l0 = r0 * g->inv_area, l1 = r1 * g->inv_area, l2 = r2 * g->inv_area;
        if (l0 < 0.0) l0 = 0.0;
        if (l1 < 0.0) l1 = 0.0;
        if (l2 < 0.0) l2 = 0.0;
        double suma = l0 + l1 + l2;
        if (suma > 0.0) {
            double isuma = 1.0 / suma;
            l0 *= isuma; l1 *= isuma; l2 *= isuma;
        } else {
            l0 = l1 = l2 = 1.0 / 3.0;
        }
        int n_datos = m->def->con_funcion ? 1 : m->def->ncomp;
        double comp_fn[SOMBRA_MAX_COMP];
        if (n_datos < 1) n_datos = 1;
        if (n_datos > SOMBRA_MAX_COMP) n_datos = SOMBRA_MAX_COMP;
        for (int k = 0; k < n_datos; k++)
            comp[k] = l0 * g->ca[k] + l1 * g->cb[k] + l2 * g->cc[k];
        malla_evalua_color(m, comp, comp_fn, rgb);
        lienzo_mezclar(m->l, x, y, rgb, (float)dentro / (float)(n * n));
        return;
    } else if (m->muestras == 1) {
        if (r0 >= 0.0 && r1 >= 0.0 && r2 >= 0.0) mask = 1u;
    } else {
        unsigned bit = 1u;
        for (int sy = 0; sy < 2; sy++) {
            double oy = sy ? 0.25 : -0.25;
            double e0 = r0 + oy * g->d0y, e1 = r1 + oy * g->d1y, e2 = r2 + oy * g->d2y;
            for (int sx = 0; sx < 2; sx++, bit <<= 1) {
                double ox = sx ? 0.25 : -0.25;
                if (e0 + ox * g->d0x >= 0.0 && e1 + ox * g->d1x >= 0.0 &&
                    e2 + ox * g->d2x >= 0.0)
                    mask |= bit;
            }
        }
    }
    if (!mask) return;
    double l0 = r0 * g->inv_area, l1 = r1 * g->inv_area, l2 = r2 * g->inv_area;
    if (l0 < 0.0) l0 = 0.0;
    if (l1 < 0.0) l1 = 0.0;
    if (l2 < 0.0) l2 = 0.0;
    double suma = l0 + l1 + l2;
    if (suma > 0.0) {
        double isuma = 1.0 / suma;
        l0 *= isuma; l1 *= isuma; l2 *= isuma;
    } else {
        l0 = l1 = l2 = 1.0 / 3.0;
    }
    int n_datos = m->def->con_funcion ? 1 : m->def->ncomp;
    double comp_fn[SOMBRA_MAX_COMP];
    if (n_datos < 1) n_datos = 1;
    if (n_datos > SOMBRA_MAX_COMP) n_datos = SOMBRA_MAX_COMP;
    for (int k = 0; k < n_datos; k++)
        comp[k] = l0 * g->ca[k] + l1 * g->cb[k] + l2 * g->cc[k];
    malla_evalua_color(m, comp, comp_fn, rgb);
    malla_frag_mask(m, x, y, mask, rgb);
}

// Rasteriza un triángulo con colores por vértice (Gouraud).
//
// La caja se recorre en bloques de BLOQUE x BLOQUE. Las funciones de arista son
// afines, así que sus extremos en un bloque están en las esquinas: si el
// triángulo no toca el bloque se salta; si lo cubre entero se pinta sin más
// pruebas, interpolando los incrementos por fila (una división por fila, no por
// píxel); solo los bloques de borde se resuelven píxel a píxel con la prueba
// exacta. La máscara solo descarta trabajo: el orden de pintado y la cobertura
// no cambian.
static void malla_triangulo(Malla *m, const Punto *pa, const Punto *pb, const Punto *pc,
                           const float *ca, const float *cb, const float *cc) {
    const SombraDef *def = m->def;
    int ncomp = def->con_funcion ? 1 : def->ncomp;
    if (ncomp < 1) ncomp = 1;
    if (ncomp > SOMBRA_MAX_COMP) ncomp = SOMBRA_MAX_COMP;
    double ax = pa->x, ay = pa->y;
    double bx = pb->x, by = pb->y;
    double cx = pc->x, cy = pc->y;
    if (!isfinite(ax) || !isfinite(ay) || !isfinite(bx) || !isfinite(by) ||
        !isfinite(cx) || !isfinite(cy))
        return;
    double area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
    if (!(fabs(area) > 1e-12)) return;
    if (area < 0.0) {
        double t;
        t = bx; bx = cx; cx = t;
        t = by; by = cy; cy = t;
        const float *tc = cb; cb = cc; cc = tc;
        area = -area;
    }
    // Caja de los píxeles que el triángulo puede tocar.
    double xmin = fmin(ax, fmin(bx, cx)), xmax = fmax(ax, fmax(bx, cx));
    double ymin = fmin(ay, fmin(by, cy)), ymax = fmax(ay, fmax(by, cy));
    if (!(xmin <= xmax) || !(ymin <= ymax)) return;
    double wx0 = (double)m->x0, wy0 = (double)m->y0;
    double wx1 = (double)(m->x0 + m->ancho), wy1 = (double)(m->y0 + m->alto);
    if (xmin < wx0 - 1.0) xmin = wx0 - 1.0;
    if (xmax > wx1 + 1.0) xmax = wx1 + 1.0;
    if (ymin < wy0 - 1.0) ymin = wy0 - 1.0;
    if (ymax > wy1 + 1.0) ymax = wy1 + 1.0;
    int ix0 = (int)ceil(xmin) - 1, ix1 = (int)ceil(xmax) - 1;
    int iy0 = (int)ceil(ymin) - 1, iy1 = (int)ceil(ymax) - 1;
    if (ix0 < m->x0) ix0 = m->x0;
    if (iy0 < m->y0) iy0 = m->y0;
    if (ix1 > m->x0 + m->ancho - 1) ix1 = m->x0 + m->ancho - 1;
    if (iy1 > m->y0 + m->alto - 1) iy1 = m->y0 + m->alto - 1;
    if (ix0 > ix1 || iy0 > iy1) return;

    // Aristas orientadas en sentido positivo: dentro si las tres son >= 0.
    Gouraud g;
    g.d0x = -(cy - by); g.d0y = cx - bx;
    g.d1x = -(ay - cy); g.d1y = ax - cx;
    g.d2x = -(by - ay); g.d2y = bx - ax;
    g.u0 = 0.5 * (fabs(g.d0x) + fabs(g.d0y));
    g.u1 = 0.5 * (fabs(g.d1x) + fabs(g.d1y));
    g.u2 = 0.5 * (fabs(g.d2x) + fabs(g.d2y));
    g.inv_area = 1.0 / area;
    // Muestras por píxel: las del lienzo y, si el triángulo es grande, más.
    g.n = m->muestras;
    if (area >= 16.0 && g.n < 2) g.n = 2;
    if (area >= 256.0 && g.n < 4) g.n = 4;
    g.paso_m = 1.0 / g.n;
    g.ca = ca; g.cb = cb; g.cc = cc;
    double px = ix0 + 0.5, py = iy0 + 0.5;
    double f0 = (cx - bx) * (py - by) - (cy - by) * (px - bx);
    double f1 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
    double f2 = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
    double comp[SOMBRA_MAX_COMP];
    float rgb[3];

    // Cajas diminutas (la mayoría de una malla densa): píxel a píxel. La
    // máscara no compensaría su clasificación.
    if ((long long)(ix1 - ix0 + 1) * (iy1 - iy0 + 1) < 64) {
        for (int y = iy0; y <= iy1; y++) {
            double r0 = f0, r1 = f1, r2 = f2;
            for (int x = ix0; x <= ix1; x++) {
                malla_pixel(m, &g, x, y, r0, r1, r2, comp, rgb);
                r0 += g.d0x; r1 += g.d1x; r2 += g.d2x;
            }
            f0 += g.d0y; f1 += g.d1y; f2 += g.d2y;
        }
        return;
    }

    // Con tres componentes y sin máscara de color ni /Function, el recorte del
    // interior es directo: se decide una vez por triángulo.
    const int color_directo = !def->con_funcion && !def->a_rgb && ncomp == 3;

    for (int y = iy0; y <= iy1; y += BLOQUE) {
        int y1 = y + BLOQUE - 1;
        if (y1 > iy1) y1 = iy1;
        int alto = y1 - y + 1;
        for (int x = ix0; x <= ix1; x += BLOQUE) {
            int x1 = x + BLOQUE - 1;
            if (x1 > ix1) x1 = ix1;
            int ancho = x1 - x + 1;
            // Extremos de las tres funciones en el bloque: son afines, así que
            // el mínimo y el máximo caen en las esquinas.
            double ox = (double)(x - ix0), oy = (double)(y - iy0);
            double r0 = f0 + ox * g.d0x + oy * g.d0y;
            double r1 = f1 + ox * g.d1x + oy * g.d1y;
            double r2 = f2 + ox * g.d2x + oy * g.d2y;
            double ex0 = (ancho - 1) * g.d0x, ey0 = (alto - 1) * g.d0y;
            double ex1 = (ancho - 1) * g.d1x, ey1 = (alto - 1) * g.d1y;
            double ex2 = (ancho - 1) * g.d2x, ey2 = (alto - 1) * g.d2y;
            double min0 = r0 + fmin(0.0, ex0) + fmin(0.0, ey0);
            double max0 = r0 + fmax(0.0, ex0) + fmax(0.0, ey0);
            double min1 = r1 + fmin(0.0, ex1) + fmin(0.0, ey1);
            double max1 = r1 + fmax(0.0, ex1) + fmax(0.0, ey1);
            double min2 = r2 + fmin(0.0, ex2) + fmin(0.0, ey2);
            double max2 = r2 + fmax(0.0, ex2) + fmax(0.0, ey2);
            if (max0 < -g.u0 || max1 < -g.u1 || max2 < -g.u2) continue;  // no lo toca
            if (min0 >= g.u0 && min1 >= g.u1 && min2 >= g.u2) {
                // Bloque cubierto entero: cobertura 1. Las componentes son
                // afines en x, así que el valor del borde izquierdo de cada fila
                // y su incremento por x se calculan una vez por fila.
                //
                // La normalización se mantiene: rr0, rr1 y rr2 se acumulan con
                // sumas en coma flotante (derivan del área) e inv_area es un
                // recíproco redondeado, así que l0+l1+l2 no es exactamente 1
                // (cada producto redondea y la suma también) y dividir por la
                // suma sigue cambiando el color. No se puede quitar.
                double rr0 = r0, rr1 = r1, rr2 = r2;
                for (int j = 0; j < alto; j++) {
                    double l0 = rr0 * g.inv_area;
                    double l1 = rr1 * g.inv_area;
                    double l2 = rr2 * g.inv_area;
                    double suma = l0 + l1 + l2;
                    double isuma = suma > 0.0 ? 1.0 / suma : 1.0;
                    l0 *= isuma; l1 *= isuma; l2 *= isuma;
                    double dc[SOMBRA_MAX_COMP];
                    for (int k = 0; k < ncomp; k++) {
                        comp[k] = l0 * ca[k] + l1 * cb[k] + l2 * cc[k];
                        dc[k] = (g.d0x * ca[k] + g.d1x * cb[k] + g.d2x * cc[k]) *
                                g.inv_area * isuma;
                    }
                    if (color_directo) {
                        // Tres componentes y sin máscara: recorte en línea, sin
                        // volver a mirar la definición en cada píxel.
                        for (int i = 0; i < ancho; i++) {
                            rgb[0] = recortar01((float)comp[0]);
                            rgb[1] = recortar01((float)comp[1]);
                            rgb[2] = recortar01((float)comp[2]);
                            malla_frag_mask(m, x + i, y + j, 0xFu, rgb);
                            comp[0] += dc[0];
                            comp[1] += dc[1];
                            comp[2] += dc[2];
                        }
                    } else {
                        double comp_fn[SOMBRA_MAX_COMP];
                        for (int i = 0; i < ancho; i++) {
                            malla_evalua_color(m, comp, comp_fn, rgb);
                            malla_frag_mask(m, x + i, y + j, 0xFu, rgb);
                            for (int k = 0; k < ncomp; k++) comp[k] += dc[k];
                        }
                    }
                    rr0 += g.d0y; rr1 += g.d1y; rr2 += g.d2y;
                }
            } else {
                // Bloque de borde: la prueba exacta, píxel a píxel.
                for (int j = 0; j < alto; j++) {
                    double rr0 = r0 + j * g.d0y;
                    double rr1 = r1 + j * g.d1y;
                    double rr2 = r2 + j * g.d2y;
                    for (int i = 0; i < ancho; i++) {
                        malla_pixel(m, &g, x + i, y + j, rr0, rr1, rr2, comp, rgb);
                        rr0 += g.d0x; rr1 += g.d1x; rr2 += g.d2x;
                    }
                }
            }
        }
    }
}

// ---------------------------------------------------------------- tipo 1

typedef struct {
    LienzoSombra *l;
    const SombraDef *def;
    Matriz m;
    Matriz inv;
    int eje;      // 1: m.b==0 && m.c==0; 2: m.a==0 && m.d==0; 0: afín general
    int ss;       // 1: supersampling adaptativo 4x4 en alta frecuencia
    FuncEval fn;
    void *fnctx;
    int ix0, ix1, iy0, iy1;
    int banda_h;  // filas por franja de trabajo (CELDA, o 8 en lienzos grandes)
    double xmin, xmax, ymin, ymax;
} TareaTipo1;

// Mapea un punto de dispositivo al espacio del sombreado restando la
// traslación (m.e, m.f) antes de aplicar la parte lineal inversa: evita la
// cancelación en inv.e/inv.f y, en matrices alineadas a ejes (0/90/180/270°),
// reduce a una sola división IEEE-754 sin pasar por det ni 1/det.
static inline Punto tipo1_punto(const TareaTipo1 *t, double px, double py) {
    double dx = px - t->m.e;
    double dy = py - t->m.f;
    if (t->eje == 1) return (Punto){dx / t->m.a, dy / t->m.d};
    if (t->eje == 2) return (Punto){dy / t->m.b, dx / t->m.c};
    return (Punto){
        t->inv.a * dx + t->inv.c * dy,
        t->inv.b * dx + t->inv.d * dy,
    };
}

static inline void tipo1_pixel(const TareaTipo1 *t, int x, int y,
                               double *comp, float rgb[3]) {
    Punto p = tipo1_punto(t, (double)x + 0.5, (double)y + 0.5);
    if (p.x < t->xmin || p.x > t->xmax || p.y < t->ymin || p.y > t->ymax) return;
    double in[2] = {p.x, p.y};
    t->fn(t->fnctx, in, comp);
    aplicar_color(t->def, comp, rgb);
    if (t->ss) {
        static const double ox[4] = {0.25, 0.75, 0.25, 0.75};
        static const double oy[4] = {0.25, 0.25, 0.75, 0.75};
        float max_dif = 0.0f;
        for (int q = 0; q < 4; q++) {
            Punto pq = tipo1_punto(t, (double)x + ox[q], (double)y + oy[q]);
            if (pq.x < t->xmin || pq.x > t->xmax || pq.y < t->ymin || pq.y > t->ymax)
                continue;
            double inq[2] = {pq.x, pq.y};
            float rq[3];
            t->fn(t->fnctx, inq, comp);
            aplicar_color(t->def, comp, rq);
            for (int c = 0; c < 3; c++) {
                float d = fabsf(rq[c] - rgb[c]);
                if (d > max_dif) max_dif = d;
            }
        }
        if (max_dif > 0.04f) {
            float sum[3] = {0.0f, 0.0f, 0.0f};
            int n_in = 0;
            for (int sy = 0; sy < 4; sy++) {
                double py = (double)y + ((double)sy + 0.5) * 0.25;
                for (int sx = 0; sx < 4; sx++) {
                    Punto ps = tipo1_punto(t, (double)x + ((double)sx + 0.5) * 0.25, py);
                    if (ps.x < t->xmin || ps.x > t->xmax || ps.y < t->ymin || ps.y > t->ymax)
                        continue;
                    double ins[2] = {ps.x, ps.y};
                    float rs[3];
                    t->fn(t->fnctx, ins, comp);
                    aplicar_color(t->def, comp, rs);
                    sum[0] += rs[0];
                    sum[1] += rs[1];
                    sum[2] += rs[2];
                    n_in++;
                }
            }
            if (n_in > 0) {
                float inv_n = 1.0f / (float)n_in;
                rgb[0] = sum[0] * inv_n;
                rgb[1] = sum[1] * inv_n;
                rgb[2] = sum[2] * inv_n;
            }
        }
    }
    lienzo_poner(t->l, x, y, rgb);
}

static void tipo1_celda(const TareaTipo1 *t, int cx, int cy, int cx1, int cy1,
                        const double *c00, const double *c10,
                        const double *c01, const double *c11,
                        int nivel, double *comp, float rgb[3]) {
    LienzoSombra *l = t->l;
    const SombraDef *def = t->def;
    int ncomp = def->ncomp;
    int w = cx1 - cx + 1, h = cy1 - cy + 1;
    // Celdas diminutas: evaluar directamente.
    if (w * h <= 16 || nivel >= 3) {
        for (int y = cy; y <= cy1; y++)
            for (int x = cx; x <= cx1; x++)
                tipo1_pixel(t, x, y, comp, rgb);
        return;
    }
    int mx = (cx + cx1) / 2;
    int my = (cy + cy1) / 2;
    int sx[3] = {cx, mx, cx1};
    int sy[3] = {cy, my, cy1};
    double v[9][SOMBRA_MAX_COMP];
    int dentro = 0;
    for (int j = 0; j < 3; j++) {
        for (int i = 0; i < 3; i++) {
            const double *conocido = NULL;
            if (j == 0 && i == 0) conocido = c00;
            else if (j == 0 && i == 2) conocido = c10;
            else if (j == 2 && i == 0) conocido = c01;
            else if (j == 2 && i == 2) conocido = c11;
            if (conocido) {
                memcpy(v[j * 3 + i], conocido, (size_t)ncomp * sizeof(double));
                dentro++;
                continue;
            }
            Punto p = tipo1_punto(t, (double)sx[i] + 0.5, (double)sy[j] + 0.5);
            if (p.x >= t->xmin && p.x <= t->xmax && p.y >= t->ymin && p.y <= t->ymax) {
                double in[2] = {p.x, p.y};
                t->fn(t->fnctx, in, v[j * 3 + i]);
                dentro++;
            } else {
                for (int k = 0; k < ncomp; k++) v[j * 3 + i][k] = 0.0;
            }
        }
    }
    int suave = dentro == 9;
    for (int k = 0; k < ncomp && suave; k++) {
        double mn = v[0][k], mxv = v[0][k];
        for (int s = 1; s < 9; s++) {
            if (v[s][k] < mn) mn = v[s][k];
            if (v[s][k] > mxv) mxv = v[s][k];
        }
        if (mxv - mn > TOL_CELDA) suave = 0;
    }
    if (suave) {
        double du = sx[2] > sx[0] ? 1.0 / (double)(sx[2] - sx[0]) : 0.0;
        double dv = sy[2] > sy[0] ? 1.0 / (double)(sy[2] - sy[0]) : 0.0;
        for (int y = cy; y <= cy1; y++) {
            double fv = (y - sy[0]) * dv, gv = 1.0 - fv;
            for (int x = cx; x <= cx1; x++) {
                double fu = (x - sx[0]) * du, gu = 1.0 - fu;
                double w00 = gu * gv, w10 = fu * gv, w01 = gu * fv, w11 = fu * fv;
                for (int k = 0; k < ncomp; k++)
                    comp[k] = w00 * v[0][k] + w10 * v[2][k] + w01 * v[6][k] + w11 * v[8][k];
                aplicar_color(def, comp, rgb);
                lienzo_poner(l, x, y, rgb);
            }
        }
        return;
    }
    // Subdivisión adaptativa en cuadrantes si la celda es suficientemente grande.
    if (w >= 8 && h >= 8) {
        int qx1 = mx, qy1 = my;
        int qx0 = mx + 1, qy0 = my + 1;
        tipo1_celda(t, cx, cy, qx1, qy1, v[0], NULL, NULL, NULL, nivel + 1, comp, rgb);
        if (qx0 <= cx1)
            tipo1_celda(t, qx0, cy, cx1, qy1, NULL, v[2], NULL, NULL, nivel + 1, comp, rgb);
        if (qy0 <= cy1)
            tipo1_celda(t, cx, qy0, qx1, cy1, NULL, NULL, v[6], NULL, nivel + 1, comp, rgb);
        if (qx0 <= cx1 && qy0 <= cy1)
            tipo1_celda(t, qx0, qy0, cx1, cy1, NULL, NULL, NULL, v[8], nivel + 1, comp, rgb);
        return;
    }
    for (int y = cy; y <= cy1; y++)
        for (int x = cx; x <= cx1; x++)
            tipo1_pixel(t, x, y, comp, rgb);
}

static void tipo1_rango(const TareaTipo1 *t, int y_ini, int y_fin) {
    double comp[SOMBRA_MAX_COMP];
    float rgb[3];
    const SombraDef *def = t->def;
    if (def->fn_lote) {
        // Ruta directa por fila completa (hasta 2048 píxeles por llamada):
        // evita trocear la fila en lotes de 32 y aprovecha la evaluación SIMD
        // y el tiling de rondas en L1D. Si falta memoria cae a pila de 32.
        int ncomp = def->ncomp;
        int cap = t->ix1 - t->ix0 + 1;
        if (cap < 32) cap = 32;
        if (cap > 2048) cap = 2048;
        double in_pil[32 * 2];
        double out_pil[32 * SOMBRA_MAX_COMP];
        int xs_pil[32];
        double *in_b = a_malloc((size_t)cap * 2u * sizeof *in_b);
        double *out_b = a_malloc((size_t)cap * (size_t)ncomp * sizeof *out_b);
        int *xs = a_malloc((size_t)cap * sizeof *xs);
        if (!in_b || !out_b || !xs) {
            free(in_b);
            free(out_b);
            free(xs);
            in_b = in_pil;
            out_b = out_pil;
            xs = xs_pil;
            cap = 32;
        }
        for (int y = y_ini; y <= y_fin; y++) {
            int nb = 0;
            for (int x = t->ix0; x <= t->ix1; x++) {
                Punto p = tipo1_punto(t, (double)x + 0.5, (double)y + 0.5);
                if (p.x >= t->xmin && p.x <= t->xmax && p.y >= t->ymin && p.y <= t->ymax) {
                    in_b[nb * 2 + 0] = p.x;
                    in_b[nb * 2 + 1] = p.y;
                    xs[nb] = x;
                    nb++;
                    if (nb == cap) {
                        def->fn_lote(t->fnctx, in_b, out_b, cap);
                        for (int k = 0; k < cap; k++) {
                            aplicar_color(def, out_b + k * ncomp, rgb);
                            lienzo_poner(t->l, xs[k], y, rgb);
                        }
                        nb = 0;
                    }
                }
            }
            if (nb > 0) {
                def->fn_lote(t->fnctx, in_b, out_b, nb);
                for (int k = 0; k < nb; k++) {
                    aplicar_color(def, out_b + k * ncomp, rgb);
                    lienzo_poner(t->l, xs[k], y, rgb);
                }
            }
        }
        if (in_b != in_pil) {
            free(in_b);
            free(out_b);
            free(xs);
        }
        return;
    }
    for (int cy = y_ini; cy <= y_fin; cy += CELDA) {
        int cy1 = cy + CELDA - 1;
        if (cy1 > y_fin) cy1 = y_fin;
        for (int cx = t->ix0; cx <= t->ix1; cx += CELDA) {
            int cx1 = cx + CELDA - 1;
            if (cx1 > t->ix1) cx1 = t->ix1;
            tipo1_celda(t, cx, cy, cx1, cy1, NULL, NULL, NULL, NULL, 0, comp, rgb);
        }
    }
}

static void tipo1_banda(void *ctx, int i, int n) {
    (void)n;
    const TareaTipo1 *t = ctx;
    int bh = t->banda_h > 0 ? t->banda_h : CELDA;
    int y0 = t->iy0 + i * bh;
    int y1 = y0 + bh - 1;
    if (y1 > t->iy1) y1 = t->iy1;
    if (y0 <= y1) tipo1_rango(t, y0, y1);
}

static AEstado pintar_tipo1(LienzoSombra *l, const SombraDef *def, Matriz m, Matriz inv,
                            FuncEval fn, void *fnctx, int ix0, int iy0, int ix1, int iy1,
                            int n_hilos) {
    if (def->ncomp < 1 || def->ncomp > SOMBRA_MAX_COMP) return A_ERR_FORMATO;
    int eje = (m.b == 0.0 && m.c == 0.0) ? 1 : (m.a == 0.0 && m.d == 0.0) ? 2 : 0;
    int alto_r = iy1 - iy0 + 1;
    int64_t area = (int64_t)(ix1 - ix0 + 1) * (int64_t)alto_r;
    // ponytail: supersampling adaptativo 4x4 acotado a sombreados tipo 1 sin
    // lote de hasta 131072 px (hojas y testigo de fractal/infinito); para
    // lienzos mayores se puede activar por estimación de frecuencia de celda.
    int ss = (def->fn_lote == NULL && area <= 131072);
    TareaTipo1 t = {
        l, def, m, inv, eje, ss, fn, fnctx, ix0, ix1, iy0, iy1, CELDA,
        fmin(def->dominio[0], def->dominio[1]),
        fmax(def->dominio[0], def->dominio[1]),
        fmin(def->dominio[2], def->dominio[3]),
        fmax(def->dominio[2], def->dominio[3]),
    };
    // Franjas de 8 filas en lienzos grandes con varios hilos: más unidades de
    // trabajo que núcleos, para que el robo de trabajo equilibre núcleos
    // rápidos y lentos. tipo1_celda no asume CELDA: tipo1_rango recorta cy1
    // a y_fin, así que una franja de 8 filas es una celda de altura 8.
    if (def->fn_lote && n_hilos >= 4 && area >= 262144 && alto_r >= 128) t.banda_h = 4;
    else if (n_hilos >= 4 && area >= 262144 && alto_r >= 128) t.banda_h = 8;
    int n_bandas = (iy1 - iy0) / t.banda_h + 1;
    if (n_hilos > 1 && area >= 65536 && n_bandas >= 2) {
        int n_pool = n_hilos;
#if defined(__APPLE__)
        if (def->fn_lote) {
            int ncpu = 0;
            size_t sz = sizeof ncpu;
            if (sysctlbyname("hw.ncpu", &ncpu, &sz, NULL, 0) == 0 && ncpu > n_pool)
                n_pool = ncpu;
            if (n_pool > 16) n_pool = 16;
        }
#endif
        Pool *pool = pool_nuevo(n_pool);
        if (pool) {
            pool_paralelo(pool, tipo1_banda, &t, n_bandas);
            pool_libre(pool);
            return A_OK;
        }
    }
    tipo1_rango(&t, iy0, iy1);
    return A_OK;
}

// ---------------------------------------------------------------- tipos 2 y 3

// Dominio 1D para tipos 2 y 3 (ISO 32000-1 §8.7.4.5.4-5): {0, 0} se trata
// como el valor por defecto [0, 1] para mantener compatibilidad con SombraDef={0}.
static inline void dominio_1d(const SombraDef *def, double *d0, double *d1) {
    // ponytail: un PDF con /Domain [0 0] explícito se trataría como [0, 1];
    // añadir un flag hay_dominio si algún caso real necesita [0, 0] degenerado.
    if (def->dominio[0] == 0.0 && def->dominio[1] == 0.0) {
        *d0 = 0.0;
        *d1 = 1.0;
    } else {
        *d0 = def->dominio[0];
        *d1 = def->dominio[1];
    }
}

// LUT de 1025 muestras de un gradiente (t = i/1024 mapeado a /Domain). Solo se usa si todas las
// muestras son finitas y la curva es suave (ningún salto mayor de 0,05 entre
// muestras vecinas, unas 13 unidades de 8 bits), para que la interpolación
// lineal no se note. Devuelve 1 si la LUT es utilizable.
static int construir_lut_1d(const SombraDef *def, FuncEval fn, void *fnctx,
                            float lut[1025][3]) {
    double d0, d1;
    dominio_1d(def, &d0, &d1);
    double dd = d1 - d0;
    double comp[SOMBRA_MAX_COMP];
    for (int i = 0; i <= 1024; i++) {
        double u = d0 + ((double)i / 1024.0) * dd;
        fn(fnctx, &u, comp);
        aplicar_color(def, comp, lut[i]);
        if (!isfinite(lut[i][0]) || !isfinite(lut[i][1]) || !isfinite(lut[i][2]))
            return 0;
    }
    for (int i = 0; i < 1024; i++) {
        for (int c = 0; c < 3; c++) {
            if (fabsf(lut[i + 1][c] - lut[i][c]) > 0.05f) return 0;
        }
    }
    return 1;
}

// Interpola la LUT en t (acotado a [0, 1]).
static inline void muestrear_lut_1d(const float lut[1025][3], double t, float rgb[3]) {
    double u = t * 1024.0;
    if (!(u > 0.0)) u = 0.0;
    else if (u > 1024.0) u = 1024.0;
    int idx = (int)u;
    if (idx >= 1024) {
        rgb[0] = lut[1024][0];
        rgb[1] = lut[1024][1];
        rgb[2] = lut[1024][2];
        return;
    }
    float f = (float)(u - (double)idx);
    for (int c = 0; c < 3; c++) rgb[c] = lut[idx][c] + f * (lut[idx + 1][c] - lut[idx][c]);
}

static AEstado pintar_tipo2(LienzoSombra *l, const SombraDef *def, Matriz inv,
                            FuncEval fn, void *fnctx, int ix0, int iy0, int ix1, int iy1) {
    if (def->ncomp < 1 || def->ncomp > SOMBRA_MAX_COMP) return A_ERR_FORMATO;
    double px0 = def->coords[0], py0 = def->coords[1];
    double dx = def->coords[2] - px0, dy = def->coords[3] - py0;
    double dd = dx * dx + dy * dy;
    if (!(dd > 0.0)) return A_OK;  // ISO 32000-1 §8.7.4.5.3: principio == fin no pinta nada
    double d0, d1;
    dominio_1d(def, &d0, &d1);
    double du = d1 - d0;
    double comp[SOMBRA_MAX_COMP];
    float rgb[3];
    int usa_lut = 0;
    float lut[1025][3];
    if (ix1 >= ix0 && iy1 >= iy0 &&
        (int64_t)(ix1 - ix0 + 1) * (iy1 - iy0 + 1) >= 4096 && fn != NULL)
        usa_lut = construir_lut_1d(def, fn, fnctx, lut);
    for (int y = iy0; y <= iy1; y++) {
        Punto p = matriz_aplica(inv, (Punto){ix0 + 0.5, y + 0.5});
        double t, dt;
        if (dd > 0.0) {
            t = ((p.x - px0) * dx + (p.y - py0) * dy) / dd;
            dt = (inv.a * dx + inv.b * dy) / dd;  // t es afín en x: se avanza
        } else {
            t = 0.0;
            dt = 0.0;
        }
        for (int x = ix0; x <= ix1; x++, t += dt) {
            double tt = t;
            if (tt < 0.0) {
                if (!def->extender[0]) continue;
                tt = 0.0;
            } else if (tt > 1.0) {
                if (!def->extender[1]) continue;
                tt = 1.0;
            }
            if (usa_lut) {
                muestrear_lut_1d(lut, tt, rgb);
            } else {
                double u = d0 + tt * du;
                fn(fnctx, &u, comp);
                aplicar_color(def, comp, rgb);
            }
            lienzo_poner(l, x, y, rgb);
        }
    }
    return A_OK;
}

// ¿El parámetro s pinta, y con qué t recortado? ISO 32000-1 §8.7.4.5.4: el
// radio r(s) no puede ser negativo; fuera de [0, 1] solo vale con /Extend.
static int s_radial_valido(double s, double r0, double dr, int ext0, int ext1,
                           double *t) {
    if (!isfinite(s)) return 0;
    if (r0 + s * dr < -1e-9) return 0;
    if (s < 0.0) {
        if (!ext0) return 0;
        *t = 0.0;
        return 1;
    }
    if (s > 1.0) {
        if (!ext1) return 0;
        *t = 1.0;
        return 1;
    }
    *t = s;
    return 1;
}

// Elige el mayor s válido del polinomio radial. Si la raíz mayor queda fuera
// del dominio y no hay /Extend, se prueba la menor: en un tubo de radio
// constante las dos raíces son los dos lados, y quedarse solo con la mayor
// deja uno sin pintar.
static int raiz_radial(double A, double B, double C, double r0, double dr,
                       int ext0, int ext1, double *t) {
    double t0, t1;
    if (!isfinite(A) || !isfinite(B) || !isfinite(C) || !isfinite(r0) ||
        !isfinite(dr))
        return 0;
    if (fabs(A) < 1e-12) {
        if (fabs(B) < 1e-12) {
            // Círculos de inicio y fin iguales: solo el borde (C ≈ 0) tiene s.
            if (fabs(C) > 1e-9) return 0;
            *t = 0.0;
            return 1;
        }
        t0 = t1 = -C / B;
        if (s_radial_valido(t1, r0, dr, ext0, ext1, t)) return 1;
        return 0;
    }
    {
        double disc = B * B - 4.0 * A * C;
        double s, tmp;
        if (!isfinite(disc)) return 0;
        if (disc < 0.0) {
            if (disc > -1e-9) disc = 0.0;
            else return 0;
        }
        s = sqrt(disc);
        t0 = (-B - s) / (2.0 * A);
        t1 = (-B + s) / (2.0 * A);
        if (t0 > t1) {
            tmp = t0;
            t0 = t1;
            t1 = tmp;
        }
    }
    if (s_radial_valido(t1, r0, dr, ext0, ext1, t)) return 1;
    if (s_radial_valido(t0, r0, dr, ext0, ext1, t)) return 1;
    return 0;
}

static AEstado pintar_tipo3(LienzoSombra *l, const SombraDef *def, Matriz inv,
                            FuncEval fn, void *fnctx, int ix0, int iy0, int ix1, int iy1) {
    if (def->ncomp < 1 || def->ncomp > SOMBRA_MAX_COMP) return A_ERR_FORMATO;
    double x0 = def->coords[0], y0 = def->coords[1], r0 = def->coords[2];
    double x1 = def->coords[3], y1 = def->coords[4], r1 = def->coords[5];
    double dx = x1 - x0, dy = y1 - y0, dr = r1 - r0;
    double A = dx * dx + dy * dy - dr * dr;
    double dd = dx * dx + dy * dy;
    int axial = fabs(r0) < 1e-12 && fabs(r1) < 1e-12;  // dos círculos punto: como el axial
    // Círculos concéntricos en el origen: el radio da t directamente y se
    // evita resolver la ecuación radial por píxel.
    int concentrico = !axial && fabs(dx) < 1e-12 && fabs(dy) < 1e-12 &&
                      fabs(r0) < 1e-12 && r1 > 0.0;
    double d0, d1;
    dominio_1d(def, &d0, &d1);
    double du = d1 - d0;
    double comp[SOMBRA_MAX_COMP];
    float rgb[3];
    int usa_lut = 0;
    float lut[1025][3];
    if (ix1 >= ix0 && iy1 >= iy0 &&
        (int64_t)(ix1 - ix0 + 1) * (iy1 - iy0 + 1) >= 4096 && fn != NULL)
        usa_lut = construir_lut_1d(def, fn, fnctx, lut);
    for (int y = iy0; y <= iy1; y++) {
        Punto p = matriz_aplica(inv, (Punto){ix0 + 0.5, y + 0.5});
        for (int x = ix0; x <= ix1; x++, p.x += inv.a, p.y += inv.b) {
            double qx = p.x - x0, qy = p.y - y0;
            double t;
            if (concentrico) {
                t = sqrt(qx * qx + qy * qy) / r1;
            } else if (axial) {
                if (!(dd > 0.0)) continue;
                t = (qx * dx + qy * dy) / dd;
            } else {
                double B = -2.0 * (qx * dx + qy * dy + r0 * dr);
                double C = qx * qx + qy * qy - r0 * r0;
                // A = dx² + dy² − dr²; en el tubo dr = 0 y A = dx² + dy².
                if (!raiz_radial(A, B, C, r0, dr, def->extender[0],
                                 def->extender[1], &t))
                    continue;
            }
            // El axial degenerado (radios nulos) y el concéntrico siguen
            // recortando t aquí; el camino general ya aplicó /Extend.
            if (axial || concentrico) {
                if (t < 0.0) {
                    if (!def->extender[0]) continue;
                    t = 0.0;
                } else if (t > 1.0) {
                    if (!def->extender[1]) continue;
                    t = 1.0;
                }
            }
            if (usa_lut) {
                muestrear_lut_1d(lut, t, rgb);
            } else {
                double u = d0 + t * du;
                fn(fnctx, &u, comp);
                aplicar_color(def, comp, rgb);
            }
            lienzo_poner(l, x, y, rgb);
        }
    }
    return A_OK;
}

// ---------------------------------------------------------------- tipo 5

// Escalas precomputadas para decodificar vértices sin divisiones en el bucle.
typedef struct {
    double x0, sx, y0, sy;
    double c0[SOMBRA_MAX_COMP], sc[SOMBRA_MAX_COMP];
    int bc, bm, ncomp;
} VertEscala;

static void vert_escala_init(VertEscala *ve, const SombraDef *def) {
    ve->bc = def->bits_coord;
    ve->bm = def->bits_comp;
    ve->ncomp = def->con_funcion ? 1 : def->ncomp;
    if (ve->ncomp < 1) ve->ncomp = 1;
    if (ve->ncomp > SOMBRA_MAX_COMP) ve->ncomp = SOMBRA_MAX_COMP;
    double mx = (double)(((uint64_t)1 << ve->bc) - 1);
    double mc = (double)(((uint64_t)1 << ve->bm) - 1);
    ve->x0 = def->decode[0];
    ve->sx = (def->decode[1] - def->decode[0]) / mx;
    ve->y0 = def->decode[2];
    ve->sy = (def->decode[3] - def->decode[2]) / mx;
    for (int k = 0; k < ve->ncomp; k++) {
        ve->c0[k] = def->decode[4 + 2 * k];
        ve->sc[k] = (def->decode[5 + 2 * k] - def->decode[4 + 2 * k]) / mc;
    }
}

static inline int leer_vertice_rapido(LectorBits *lb, const VertEscala *ve, float *dst) {
    uint32_t vx = lb_leer(lb, ve->bc);
    uint32_t vy = lb_leer(lb, ve->bc);
    dst[0] = (float)(ve->x0 + (double)vx * ve->sx);
    dst[1] = (float)(ve->y0 + (double)vy * ve->sy);
    for (int k = 0; k < ve->ncomp; k++) {
        uint32_t v = lb_leer(lb, ve->bm);
        dst[2 + k] = (float)(ve->c0[k] + (double)v * ve->sc[k]);
    }
    return !lb->fin;
}

static int leer_fila_rapida(LectorBits *lb, const SombraDef *def, const VertEscala *ve,
                            float *fila) {
    int paso = 2 + ve->ncomp;
    if (def->alinear_filas) lb_alinear(lb);
    for (int i = 0; i < def->columnas; i++) {
        if (!leer_vertice_rapido(lb, ve, fila + (size_t)i * (size_t)paso)) return i;
    }
    return def->columnas;
}

static void lb_ir_bit(LectorBits *lb, uint64_t bit_pos) {
    lb->pos = (size_t)(bit_pos >> 3);
    lb->ac = 0;
    lb->bits = 0;
    lb->fin = 0;
    int skip = (int)(bit_pos & 7);
    if (skip) (void)lb_leer(lb, skip);
}

typedef struct {
    const SombraDef *def;
    const VertEscala *ve;
    Matriz mat;
    int w, h;
    int muestras, n_sub;
    uint64_t fila_bits;
    uint64_t n_filas;
    int n_franjas;
    uint32_t *subs[8];
    AEstado estados[8];
} TareaTipo5;

static void tipo5_franja(void *ctx, int i, int n) {
    (void)n;
    TareaTipo5 *t = ctx;
    const SombraDef *def = t->def;
    int paso = 2 + t->ve->ncomp;
    size_t tam = (size_t)def->columnas * (size_t)paso;
    uint64_t r0 = (uint64_t)i * (t->n_filas - 1) / (uint64_t)t->n_franjas;
    uint64_t r1 = (uint64_t)(i + 1) * (t->n_filas - 1) / (uint64_t)t->n_franjas;
    if (r1 <= r0) { t->estados[i] = A_OK; return; }
    float *fila_a = a_malloc(tam * sizeof(float));
    float *fila_b = a_malloc(tam * sizeof(float));
    if (!fila_a || !fila_b) {
        free(fila_a);
        free(fila_b);
        t->estados[i] = A_ERR_MEMORIA;
        return;
    }
    Malla m;
    memset(&m, 0, sizeof m);
    m.def = def;
    m.m = t->mat;
    m.x0 = 0; m.y0 = 0;
    m.ancho = t->w; m.alto = t->h;
    m.muestras = t->muestras;
    m.n_sub = t->n_sub;
    m.sub = t->subs[i];
    m.sub_propio = 0;
    m.puede_sub = 1;
    LectorBits lb = {def->datos, def->datos_len, 0, 0, 0, 0};
    lb_ir_bit(&lb, r0 * t->fila_bits);
    int na = leer_fila_rapida(&lb, def, t->ve, fila_a);
    if (na > 0) malla_transforma(&m, fila_a, na, paso);
    AEstado est = na >= 2 ? A_OK : A_ERR_FORMATO;
    for (uint64_t r = r0; est == A_OK && r < r1; r++) {
        int nb = leer_fila_rapida(&lb, def, t->ve, fila_b);
        if (nb > 0) malla_transforma(&m, fila_b, nb, paso);
        int nv = na < nb ? na : nb;
        for (int c = 0; c + 1 < nv; c++) {
            const float *a0 = fila_a + (size_t)c * (size_t)paso;
            const float *a1 = a0 + paso;
            const float *b0 = fila_b + (size_t)c * (size_t)paso;
            const float *b1 = b0 + paso;
            Punto p0 = {a0[0], a0[1]}, p1 = {b0[0], b0[1]};
            Punto p2 = {a1[0], a1[1]}, p3 = {b1[0], b1[1]};
            malla_triangulo(&m, &p0, &p1, &p2, a0 + 2, b0 + 2, a1 + 2);
            malla_triangulo(&m, &p2, &p1, &p3, a1 + 2, b0 + 2, b1 + 2);
        }
        if (nb < def->columnas) break;
        float *tmp = fila_a;
        fila_a = fila_b;
        fila_b = tmp;
        na = nb;
    }
    free(fila_a);
    free(fila_b);
    t->estados[i] = est;
}

typedef struct { float x, y; } VertXY;
typedef struct { float x0, y0, x1, y1; } GrpBox;

// Parámetros inmutables del camino rápido de oclusión inversa, compartidos por
// las franjas. `dest` lo reserva quien llama una sola vez; cada franja escribe
// únicamente sus filas.
typedef struct {
    const SombraDef *def;
    uint32_t *dest;
    int w, h;
    int tw, th;          // filas y columnas de tiles de 16x16 píxeles
    int cols;            // columnas de la retícula de vértices
    size_t fila_bytes;
    uint64_t n_filas;
    float ma, mb, mc, md, me, mf;  // decodificación y matriz compuestas
    int n_franjas;
    AEstado estados[64];
    VertXY *verts;          // n_filas * cols, solo lectura en el pase 2
    float *row_ymin, *row_ymax;
    GrpBox *grp_box;        // n_filas * n_grupos
    int n_grupos;
    int n_pre;
} TareaTipo5Rev;

// Vértice ya decodificado y llevado al lienzo: dos filas caben en L1/L2.
typedef struct {
    float x, y;
    uint8_t r, g, b;
} VertRev;

// Decodifica una fila de vértices de 7 bytes (x, y de 16 bits BE y RGB de 8)
// y aplica la afín compuesta. El orden de las operaciones es el mismo que el
// de la decodificación directa, para conservar el redondeo.
static void decodificar_fila_rev(const uint8_t *raw, int cols, float ma, float mb,
                                 float mc, float md, float me, float mf, VertRev *out) {
    for (int c = 0; c < cols; c++) {
        const uint8_t *v = raw + (size_t)c * 7u;
        float vx = (float)(((unsigned)v[0] << 8) | v[1]);
        float vy = (float)(((unsigned)v[2] << 8) | v[3]);
        out[c].x = ma * vx + mc * vy + me;
        out[c].y = mb * vx + md * vy + mf;
        out[c].r = v[4];
        out[c].g = v[5];
        out[c].b = v[6];
    }
}

static void tipo5_rev_soltar(TareaTipo5Rev *t) {
    free(t->verts);
    free(t->row_ymin);
    free(t->row_ymax);
    free(t->grp_box);
    t->verts = NULL;
    t->row_ymin = NULL;
    t->row_ymax = NULL;
    t->grp_box = NULL;
}

// Pase 1: decodifica un tramo disjunto de filas una sola vez y deja las cajas
// de cada fila y de cada grupo de GRUPO_COL columnas.
static void tipo5_predec_franja(void *ctx, int i, int n) {
    (void)n;
    TareaTipo5Rev *t = ctx;
    uint64_t r_ini = (uint64_t)i * t->n_filas / (uint64_t)t->n_pre;
    uint64_t r_fin = (uint64_t)(i + 1) * t->n_filas / (uint64_t)t->n_pre;
    const unsigned char *base = t->def->datos;
    for (uint64_t r = r_ini; r < r_fin; r++) {
        const unsigned char *raw = base + (size_t)r * t->fila_bytes;
        VertXY *fila = t->verts + (size_t)r * (size_t)t->cols;
        float ymin = 0.0f, ymax = 0.0f;
        for (int c = 0; c < t->cols; c++) {
            const unsigned char *v = raw + (size_t)c * 7u;
            float vx = (float)(((unsigned)v[0] << 8) | v[1]);
            float vy = (float)(((unsigned)v[2] << 8) | v[3]);
            float x = t->ma * vx + t->mc * vy + t->me;
            float y = t->mb * vx + t->md * vy + t->mf;
            fila[c].x = x;
            fila[c].y = y;
            if (c == 0) {
                ymin = ymax = y;
            } else {
                if (y < ymin) ymin = y;
                if (y > ymax) ymax = y;
            }
        }
        t->row_ymin[r] = ymin;
        t->row_ymax[r] = ymax;
        for (int g = 0; g < t->n_grupos; g++) {
            int c0 = g * GRUPO_COL;
            int c1 = c0 + GRUPO_COL < t->cols ? c0 + GRUPO_COL : t->cols - 1;
            float x0 = fila[c0].x, x1 = x0;
            float y0 = fila[c0].y, y1 = y0;
            for (int c = c0; c <= c1; c++) {
                float x = fila[c].x, y = fila[c].y;
                if (x < x0) x0 = x;
                if (x > x1) x1 = x;
                if (y < y0) y0 = y;
                if (y > y1) y1 = y;
            }
            GrpBox *gb = &t->grp_box[(size_t)r * (size_t)t->n_grupos + (size_t)g];
            gb->x0 = x0;
            gb->y0 = y0;
            gb->x1 = x1;
            gb->y1 = y1;
        }
    }
}

// Rasteriza la franja de filas de tiles [ty_ini, ty_fin) del camino rápido de
// oclusión inversa. Cada franja tiene sus propios pend, viva y vértices, y
// escribe solo las filas de píxeles [y_ini, y_fin) de dest: ninguna otra franja
// toca esas filas, así que no hay carreras y no hace falta ningún atómico.
static void tipo5_rev_franja(void *ctx, int i, int n) {
    (void)n;
    TareaTipo5Rev *t = ctx;
    int ty_ini = (i * t->th) / t->n_franjas;
    int ty_fin = ((i + 1) * t->th) / t->n_franjas;
    if (ty_fin <= ty_ini) { t->estados[i] = A_OK; return; }
    int y_ini = ty_ini << 4;
    int y_fin = ty_fin << 4;
    if (y_fin > t->h) y_fin = t->h;
    int th_loc = ty_fin - ty_ini;
    int usa_pre = t->verts != NULL;
    uint16_t *pend = a_malloc((size_t)th_loc * (size_t)t->tw * sizeof(uint16_t));
    uint64_t *viva = a_calloc((size_t)th_loc, sizeof(uint64_t));
    VertRev *row_a = NULL;
    VertRev *row_b = NULL;
    if (!usa_pre && t->cols > 0 && (size_t)t->cols <= SIZE_MAX / sizeof(VertRev)) {
        row_a = a_malloc((size_t)t->cols * sizeof(VertRev));
        row_b = a_malloc((size_t)t->cols * sizeof(VertRev));
    }
    if (!pend || !viva || (!usa_pre && (!row_a || !row_b))) {
        free(pend);
        free(viva);
        free(row_a);
        free(row_b);
        t->estados[i] = A_ERR_MEMORIA;
        return;
    }
    for (int ty_loc = 0; ty_loc < th_loc; ty_loc++) {
        int ty = ty_ini + ty_loc;
        int bh = t->h - (ty << 4);
        if (bh > 16) bh = 16;
        uint64_t vm = 0;
        for (int tx = 0; tx < t->tw; tx++) {
            int bw = t->w - (tx << 4);
            if (bw > 16) bw = 16;
            pend[(size_t)ty_loc * (size_t)t->tw + (size_t)tx] = (uint16_t)(bw * bh);
            vm |= UINT64_C(1) << tx;
        }
        viva[ty_loc] = vm;
    }
    int pix_rest = (y_fin - y_ini) * t->w;
    const unsigned char *base_b = t->def->datos;
    VertRev *row_lo = row_a;
    VertRev *row_hi = row_b;
    // Respaldo: fila n_filas-1 una sola vez; cada fila interior se decodifica
    // una vez y el intercambio de punteros la reutiliza como fila inferior.
    if (!usa_pre) {
        decodificar_fila_rev(base_b + (size_t)(t->n_filas - 1) * t->fila_bytes, t->cols,
                             t->ma, t->mb, t->mc, t->md, t->me, t->mf, row_lo);
    }
    for (uint64_t r = t->n_filas - 1; r > 0 && pix_rest > 0; r--) {
        int hay_viva = 0;
        for (int ty_l = 0; ty_l < th_loc; ty_l++) {
            if (viva[ty_l]) { hay_viva = 1; break; }
        }
        if (!hay_viva) break;
        if (usa_pre) {
            float by0 = fminf(t->row_ymin[r], t->row_ymin[r - 1]);
            float by1 = fmaxf(t->row_ymax[r], t->row_ymax[r - 1]);
            if (by1 < (float)y_ini || by0 >= (float)y_fin) continue;
        } else {
            decodificar_fila_rev(base_b + (size_t)(r - 1) * t->fila_bytes, t->cols,
                                 t->ma, t->mb, t->mc, t->md, t->me, t->mf, row_hi);
        }
        // Recorre columnas de derecha a izquierda en grupos de GRUPO_COL.
        int g = usa_pre ? t->n_grupos - 1 : 0;
        int c1_fb = t->cols - 1;
        for (;;) {
            int c0, c1;
            float gx0, gx1, gy0, gy1;
            if (usa_pre) {
                if (g < 0 || pix_rest <= 0) break;
                c0 = g * GRUPO_COL;
                c1 = c0 + GRUPO_COL < t->cols ? c0 + GRUPO_COL : t->cols - 1;
                const GrpBox *b_lo = &t->grp_box[(size_t)r * (size_t)t->n_grupos + (size_t)g];
                const GrpBox *b_hi = &t->grp_box[(size_t)(r - 1) * (size_t)t->n_grupos + (size_t)g];
                gx0 = b_lo->x0 < b_hi->x0 ? b_lo->x0 : b_hi->x0;
                gx1 = b_lo->x1 > b_hi->x1 ? b_lo->x1 : b_hi->x1;
                gy0 = b_lo->y0 < b_hi->y0 ? b_lo->y0 : b_hi->y0;
                gy1 = b_lo->y1 > b_hi->y1 ? b_lo->y1 : b_hi->y1;
                g--;
            } else {
                if (c1_fb <= 0 || pix_rest <= 0) break;
                c1 = c1_fb;
                c0 = c1 - GRUPO_COL;
                if (c0 < 0) c0 = 0;
                c1_fb -= GRUPO_COL;
                gx0 = row_lo[c0].x;
                gx1 = gx0;
                gy0 = row_lo[c0].y;
                gy1 = gy0;
                for (int c = c0; c <= c1; c++) {
                    float px0 = row_lo[c].x, py0 = row_lo[c].y;
                    float px1 = row_hi[c].x, py1 = row_hi[c].y;
                    if (px0 < gx0) gx0 = px0;
                    if (px0 > gx1) gx1 = px0;
                    if (px1 < gx0) gx0 = px1;
                    if (px1 > gx1) gx1 = px1;
                    if (py0 < gy0) gy0 = py0;
                    if (py0 > gy1) gy1 = py0;
                    if (py1 < gy0) gy0 = py1;
                    if (py1 > gy1) gy1 = py1;
                }
            }
            int igx0 = (int)gx0;
            if (igx0 > gx0) igx0--;
            int igy0 = (int)gy0;
            if (igy0 > gy0) igy0--;
            int igx1 = (int)gx1;
            int igy1 = (int)gy1;
            if (igx1 < 0 || igy1 < 0 || igx0 >= t->w || igy0 >= t->h) continue;
            if (igx0 < 0) igx0 = 0;
            if (igy0 < 0) igy0 = 0;
            if (igx1 >= t->w) igx1 = t->w - 1;
            if (igy1 >= t->h) igy1 = t->h - 1;
            // Lo que cae fuera de la franja es de otra: no se toca.
            if (igy1 < y_ini || igy0 >= y_fin) continue;
            if (igy0 < y_ini) igy0 = y_ini;
            if (igy1 > y_fin - 1) igy1 = y_fin - 1;
            int tx0 = igx0 >> 4, tx1 = igx1 >> 4;
            int ty0 = igy0 >> 4, ty1 = igy1 >> 4;
            uint64_t gmask = (tx1 - tx0 >= 63)
                                 ? ~UINT64_C(0)
                                 : ((UINT64_C(1) << (tx1 - tx0 + 1)) - 1u) << tx0;
            int hay_vivo = 0;
            for (int ty = ty0; ty <= ty1; ty++) {
                if (viva[ty - ty_ini] & gmask) { hay_vivo = 1; break; }
            }
            if (!hay_vivo) continue;

            // Pinta los quads del grupo en orden estrictamente inverso.
            for (int c = c1 - 1; c >= c0 && pix_rest > 0; c--) {
                float x00, y00, x10, y10, x01, y01, x11, y11;
                const uint8_t *k00, *k10, *k01, *k11;
                if (usa_pre) {
                    const VertXY *hi = t->verts + (size_t)(r - 1) * (size_t)t->cols;
                    const VertXY *lo = t->verts + (size_t)r * (size_t)t->cols;
                    x00 = hi[c].x; y00 = hi[c].y;
                    x10 = hi[c + 1].x; y10 = hi[c + 1].y;
                    x01 = lo[c].x; y01 = lo[c].y;
                    x11 = lo[c + 1].x; y11 = lo[c + 1].y;
                    k00 = base_b + (size_t)(r - 1) * t->fila_bytes + (size_t)c * 7u + 4u;
                    k10 = k00 + 7u;
                    k01 = base_b + (size_t)r * t->fila_bytes + (size_t)c * 7u + 4u;
                    k11 = k01 + 7u;
                } else {
                    x00 = row_hi[c].x; y00 = row_hi[c].y;
                    x10 = row_hi[c + 1].x; y10 = row_hi[c + 1].y;
                    x01 = row_lo[c].x; y01 = row_lo[c].y;
                    x11 = row_lo[c + 1].x; y11 = row_lo[c + 1].y;
                    k00 = &row_hi[c].r;
                    k10 = &row_hi[c + 1].r;
                    k01 = &row_lo[c].r;
                    k11 = &row_lo[c + 1].r;
                }
                // Vértices de la celda (a0=r-1,c; b0=r,c; a1=r-1,c+1; b1=r,c+1)
                // Orden original del quad: (a0,b0,a1) y luego (a1,b0,b1).
                // En inverso: primero (a1,b0,b1), después (a0,b0,a1).
                float p_x[2][3] = {
                    {x10, x01, x11},
                    {x00, x01, x10},
                };
                float p_y[2][3] = {
                    {y10, y01, y11},
                    {y00, y01, y10},
                };
                const uint8_t *vc[2][3] = {
                    {k10, k01, k11},
                    {k00, k01, k10},
                };
                for (int t_i = 0; t_i < 2; t_i++) {
                    float ax = p_x[t_i][0], ay = p_y[t_i][0];
                    float bx = p_x[t_i][1], by = p_y[t_i][1];
                    float cx = p_x[t_i][2], cy = p_y[t_i][2];
                    const uint8_t *ca = vc[t_i][0];
                    const uint8_t *cb = vc[t_i][1];
                    const uint8_t *cc = vc[t_i][2];
                    float area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
                    if (!(area > 1e-6f || area < -1e-6f)) continue;
                    if (area < 0.0f) {
                        float tf;
                        tf = bx; bx = cx; cx = tf;
                        tf = by; by = cy; cy = tf;
                        const uint8_t *tc = cb; cb = cc; cc = tc;
                        area = -area;
                    }
                    float fx0 = ax < bx ? ax : bx;
                    if (cx < fx0) fx0 = cx;
                    float fx1 = ax > bx ? ax : bx;
                    if (cx > fx1) fx1 = cx;
                    float fy0 = ay < by ? ay : by;
                    if (cy < fy0) fy0 = cy;
                    float fy1 = ay > by ? ay : by;
                    if (cy > fy1) fy1 = cy;
                    // Inclusión exacta de centros de píxel
                    // (x + 0.5, y + 0.5) en la caja del triángulo.
                    int ix0 = (int)ceilf(fx0 - 0.5f);
                    int ix1 = (int)floorf(fx1 - 0.5f);
                    int iy0 = (int)ceilf(fy0 - 0.5f);
                    int iy1 = (int)floorf(fy1 - 0.5f);
                    if (fx0 < 0.0f) ix0 = 0;
                    if (fy0 < 0.0f) iy0 = 0;
                    if (ix1 < 0 || iy1 < 0 || ix0 >= t->w || iy0 >= t->h ||
                        ix0 > ix1 || iy0 > iy1)
                        continue;
                    if (ix0 < 0) ix0 = 0;
                    if (iy0 < 0) iy0 = 0;
                    if (ix1 >= t->w) ix1 = t->w - 1;
                    if (iy1 >= t->h) iy1 = t->h - 1;
                    if (iy1 < y_ini || iy0 >= y_fin) continue;
                    if (iy0 < y_ini) iy0 = y_ini;
                    if (iy1 > y_fin - 1) iy1 = y_fin - 1;
                    // Atajo 1x1: la caja es un único centro de píxel, el caso
                    // dominante de una malla densa. Se evitan qmask, el bucle
                    // de filas de tiles, las constantes de arista y el bucle
                    // x/y. Las fórmulas de arista, normalización, color y
                    // empaquetado son exactamente las del camino general.
                    if (ix0 == ix1 && iy0 == iy1) {
                        int ty_l = (iy0 >> 4) - ty_ini;
                        int tx = ix0 >> 4;
                        uint64_t bit = UINT64_C(1) << tx;
                        if (!(viva[ty_l] & bit)) continue;
                        uint32_t *dst_p = t->dest + (size_t)iy0 * (size_t)t->w + (size_t)ix0;
                        if (*dst_p) continue;
                        float px = (float)ix0 + 0.5f, py = (float)iy0 + 0.5f;
                        float e0 = (cx - bx) * (py - by) - (cy - by) * (px - bx);
                        if (!(e0 >= 0.0f)) continue;
                        float e1 = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
                        if (!(e1 >= 0.0f)) continue;
                        float e2 = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
                        if (!(e2 >= 0.0f)) continue;
                        float ia = 1.0f / area;
                        float l0 = e0 * ia, l1 = e1 * ia, l2 = e2 * ia;
                        float rf = l0 * (float)ca[0] + l1 * (float)cb[0] + l2 * (float)cc[0] + 0.5f;
                        float gf = l0 * (float)ca[1] + l1 * (float)cb[1] + l2 * (float)cc[1] + 0.5f;
                        float bf = l0 * (float)ca[2] + l1 * (float)cb[2] + l2 * (float)cc[2] + 0.5f;
                        unsigned rb = rf < 0.0f ? 0u : (rf > 255.0f ? 255u : (unsigned)rf);
                        unsigned gb = gf < 0.0f ? 0u : (gf > 255.0f ? 255u : (unsigned)gf);
                        unsigned bb = bf < 0.0f ? 0u : (bf > 255.0f ? 255u : (unsigned)bf);
                        *dst_p = UINT32_C(0xFF000000) | (bb << 16) | (gb << 8) | rb;
                        pix_rest--;
                        if (--pend[ty_l * t->tw + tx] == 0) viva[ty_l] &= ~bit;
                        continue;
                    }
                    int qtx0 = ix0 >> 4, qtx1 = ix1 >> 4;
                    int qty0 = iy0 >> 4, qty1 = iy1 >> 4;
                    uint64_t qmask = (qtx1 - qtx0 >= 63)
                                         ? ~UINT64_C(0)
                                         : ((UINT64_C(1) << (qtx1 - qtx0 + 1)) - 1u) << qtx0;
                    int qv = 0;
                    for (int ty = qty0; ty <= qty1; ty++) {
                        if (viva[ty - ty_ini] & qmask) { qv = 1; break; }
                    }
                    if (!qv) continue;

                    float d0x = -(cy - by), d0y = cx - bx;
                    float d1x = -(ay - cy), d1y = ax - cx;
                    float d2x = -(by - ay), d2y = bx - ax;
                    float px = (float)ix0 + 0.5f, py = (float)iy0 + 0.5f;
                    float e0r = (cx - bx) * (py - by) - (cy - by) * (px - bx);
                    float e1r = (ax - cx) * (py - cy) - (ay - cy) * (px - cx);
                    float e2r = (bx - ax) * (py - ay) - (by - ay) * (px - ax);
                    float ia = 1.0f / area;
                    for (int y = iy0; y <= iy1; y++) {
                        uint64_t fv = viva[(y >> 4) - ty_ini];
                        if (fv & qmask) {
                            float e0 = e0r, e1 = e1r, e2 = e2r;
                            uint32_t *df = t->dest + (size_t)y * (size_t)t->w;
                            int tyw = ((y >> 4) - ty_ini) * t->tw;
                            for (int x = ix0; x <= ix1; x++) {
                                if (!df[x] && e0 >= 0.0f && e1 >= 0.0f && e2 >= 0.0f) {
                                    float l0 = e0 * ia, l1 = e1 * ia, l2 = e2 * ia;
                                    float rf = l0 * (float)ca[0] + l1 * (float)cb[0] + l2 * (float)cc[0] + 0.5f;
                                    float gf = l0 * (float)ca[1] + l1 * (float)cb[1] + l2 * (float)cc[1] + 0.5f;
                                    float bf = l0 * (float)ca[2] + l1 * (float)cb[2] + l2 * (float)cc[2] + 0.5f;
                                    unsigned rb = rf < 0.0f ? 0u : (rf > 255.0f ? 255u : (unsigned)rf);
                                    unsigned gb = gf < 0.0f ? 0u : (gf > 255.0f ? 255u : (unsigned)gf);
                                    unsigned bb = bf < 0.0f ? 0u : (bf > 255.0f ? 255u : (unsigned)bf);
                                    df[x] = UINT32_C(0xFF000000) | (bb << 16) | (gb << 8) | rb;
                                    pix_rest--;
                                    int tx = x >> 4;
                                    if (--pend[tyw + tx] == 0)
                                        viva[(y >> 4) - ty_ini] &= ~(UINT64_C(1) << tx);
                                }
                                e0 += d0x; e1 += d1x; e2 += d2x;
                            }
                        }
                        if (y < iy1) {
                            e0r += d0y; e1r += d1y; e2r += d2y;
                        }
                    }
                }
            }
        }
        if (!usa_pre) {
            VertRev *tmp = row_lo;
            row_lo = row_hi;
            row_hi = tmp;
        }
    }
    free(pend);
    free(viva);
    free(row_a);
    free(row_b);
    t->estados[i] = A_OK;
}

static AEstado pintar_tipo5_paralelo(Malla *m, const SombraDef *def, int n_hilos) {
    if (!def->datos || def->datos_len == 0) return A_ERR_FORMATO;
    if (def->bits_coord < 1 || def->bits_coord > 32) return A_ERR_FORMATO;
    if (def->bits_comp < 1 || def->bits_comp > 16) return A_ERR_FORMATO;
    if (def->bits_flag < 0 || def->bits_flag > 8) return A_ERR_FORMATO;
    if (def->columnas < 2) return A_ERR_FORMATO;
    int ncomp = def->con_funcion ? 1 : def->ncomp;
    if (ncomp < 1 || ncomp > SOMBRA_MAX_COMP) return A_ERR_FORMATO;
    if (def->columnas > MALLA_MAX_COLUMNAS) return A_ERR_LIMITE;
    uint64_t bits_vertice =
        2 * (uint64_t)def->bits_coord + (uint64_t)ncomp * (uint64_t)def->bits_comp;
    if ((uint64_t)def->columnas * bits_vertice > (uint64_t)def->datos_len * 8)
        return A_ERR_FORMATO;

    VertEscala ve;
    vert_escala_init(&ve, def);
    int paso = 2 + ncomp;

    // Camino rápido de oclusión inversa (a o b = b): para retículas opacas de
    // 16 bits de coordenada y 3 componentes de 8 bits (7 bytes por vértice)
    // recorremos las filas y columnas de atrás hacia delante. Como lo último
    // tapa por completo a lo anterior, cada píxel se escribe una única vez.
    // Una máscara de 16x16 píxeles por fila de bloques (un uint64_t por fila
    // cuando tw <= 64) permite descartar grupos enteros de 16 quads sin ni
    // siquiera decodificar colores ni evaluar aristas.
    uint64_t fila_bits = (uint64_t)def->columnas * bits_vertice;
    if (def->alinear_filas) fila_bits = (fila_bits + 7u) & ~(uint64_t)7u;
    uint64_t n_filas = fila_bits ? ((uint64_t)def->datos_len * 8u) / fila_bits : 0;
    size_t npix = (size_t)m->ancho * (size_t)m->alto;
    int tw = (m->ancho + 15) >> 4;
    int th = (m->alto + 15) >> 4;
    if (!def->con_funcion && def->bits_flag == 0 && def->bits_coord == 16 && def->bits_comp == 8 &&
        ncomp == 3 && !def->a_rgb && m->l->canales == 4 &&
        (fila_bits & 7u) == 0 && n_filas >= 32 &&
        npix >= 65536 && npix <= ((size_t)1 << 20) &&
        tw > 0 && tw <= 64 && th > 0) {
        int w = m->ancho, h = m->alto;
        size_t fila_bytes = (size_t)(fila_bits >> 3);
        int cols = def->columnas;
        // Solo es seguro cuando la escala de color es identidad en [0, 1].
        int dec_rgb_ok = 1;
        for (int k = 0; k < 3; k++) {
            double c0 = def->decode[4 + 2 * k], c1 = def->decode[5 + 2 * k];
            if (fabs(c0) > 1e-9 || fabs(c1 - 1.0) > 1e-9) { dec_rgb_ok = 0; break; }
        }
        if (dec_rgb_ok) {
            TareaTipo5Rev tarea;
            memset(&tarea, 0, sizeof tarea);
            tarea.def = def;
            tarea.w = w;
            tarea.h = h;
            tarea.tw = tw;
            tarea.th = th;
            tarea.cols = cols;
            tarea.fila_bytes = fila_bytes;
            tarea.n_filas = n_filas;
            double mx = 65535.0;
            double sx = (def->decode[1] - def->decode[0]) / mx;
            double sy = (def->decode[3] - def->decode[2]) / mx;
            double x0d = def->decode[0], y0d = def->decode[2];
            Matriz mt = m->m;
            mt.e -= (double)m->x0;
            mt.f -= (double)m->y0;
            // Compone la decodificación (vx, vy) -> dispositivo en una sola afín.
            tarea.ma = (float)(sx * mt.a);
            tarea.mb = (float)(sx * mt.b);
            tarea.mc = (float)(sy * mt.c);
            tarea.md = (float)(sy * mt.d);
            tarea.me = (float)(x0d * mt.a + y0d * mt.c + mt.e);
            tarea.mf = (float)(x0d * mt.b + y0d * mt.d + mt.f);
            int n_franjas = (n_hilos > 1 && th >= 2) ? th : 1;
            if (n_franjas > 64) n_franjas = 64;
            tarea.n_franjas = n_franjas;
            tarea.dest = a_calloc(npix, sizeof(uint32_t));
            int todo_ok = tarea.dest != NULL;
            if (todo_ok && n_franjas > 1 && cols >= 2 &&
                n_filas <= UINT64_MAX / (uint64_t)cols &&
                n_filas * (uint64_t)cols <= 16000000ull) {
                uint64_t n_vert = n_filas * (uint64_t)cols;
                int n_grupos = (cols - 1 + GRUPO_COL - 1) / GRUPO_COL;
                int cabe = n_grupos > 0 &&
                           n_vert <= (uint64_t)(SIZE_MAX / sizeof(VertXY)) &&
                           n_filas <= (uint64_t)(SIZE_MAX / sizeof(float)) &&
                           (uint64_t)n_grupos <= UINT64_MAX / n_filas &&
                           n_filas * (uint64_t)n_grupos <=
                               (uint64_t)(SIZE_MAX / sizeof(GrpBox));
                if (cabe) {
                    tarea.n_grupos = n_grupos;
                    tarea.verts = a_malloc((size_t)n_vert * sizeof(VertXY));
                    tarea.row_ymin = a_malloc((size_t)n_filas * sizeof(float));
                    tarea.row_ymax = a_malloc((size_t)n_filas * sizeof(float));
                    tarea.grp_box = a_malloc((size_t)(n_filas * (uint64_t)n_grupos) *
                                            sizeof(GrpBox));
                    if (!tarea.verts || !tarea.row_ymin || !tarea.row_ymax ||
                        !tarea.grp_box)
                        tipo5_rev_soltar(&tarea);
                }
            }
            if (todo_ok) {
                // Cada franja escribe filas disjuntas de dest: reparto sin
                // cerrojos ni atómicos. Más franjas que hilos: el pool las
                // reparte por robo de trabajo, sin crear 64 hilos.
                if (tarea.verts && n_franjas > 1) {
                    int n_trab = n_hilos < n_franjas ? n_hilos : n_franjas;
                    Pool *pool = pool_nuevo(n_trab);
                    if (pool) {
                        tarea.n_pre = n_filas < 64ull ? (int)n_filas : 64;
                        pool_paralelo(pool, tipo5_predec_franja, &tarea, tarea.n_pre);
                        pool_paralelo(pool, tipo5_rev_franja, &tarea, n_franjas);
                        pool_libre(pool);
                    } else {
                        tipo5_rev_soltar(&tarea);
                        n_franjas = 1;
                        tarea.n_franjas = 1;
                    }
                } else if (n_franjas > 1) {
                    // Sin precálculo: como mucho 16 franjas, para no
                    // multiplicar la decodificación por 64.
                    n_franjas = n_hilos;
                    if (n_franjas > th) n_franjas = th;
                    if (n_franjas > 16) n_franjas = 16;
                    if (n_franjas < 1) n_franjas = 1;
                    tarea.n_franjas = n_franjas;
                    if (n_franjas > 1) {
                        int n_trab = n_hilos < n_franjas ? n_hilos : n_franjas;
                        Pool *pool = pool_nuevo(n_trab);
                        if (pool) {
                            pool_paralelo(pool, tipo5_rev_franja, &tarea, n_franjas);
                            pool_libre(pool);
                        } else {
                            n_franjas = 1;
                            tarea.n_franjas = 1;
                        }
                    }
                }
                if (n_franjas == 1) tipo5_rev_franja(&tarea, 0, 1);
                for (int i = 0; i < n_franjas; i++) {
                    if (tarea.estados[i] != A_OK) { todo_ok = 0; break; }
                }
            }
            tipo5_rev_soltar(&tarea);
            if (todo_ok) {
                malla_volcar_sub(m->l, tarea.dest, 1, m->x0, m->y0, w, h);
                free(tarea.dest);
                return A_OK;
            }
            free(tarea.dest);
        }
    }

    // Camino paralelo cuando las filas tienen longitud constante: cada hilo
    // rasteriza a su búfer de submuestras y luego se fusionan en orden estricto
    // (la submuestra más reciente gana, preservando la oclusión exacta de pliegues).
    if (!def->con_funcion && n_hilos > 1 && def->bits_flag == 0 && m->l->canales == 4 &&
        n_filas >= 32 && npix > 0 && npix <= ((size_t)1 << 20)) {
        int nf = n_hilos > 8 ? 8 : n_hilos;
        if ((uint64_t)nf > n_filas - 1) nf = (int)(n_filas - 1);
        TareaTipo5 t;
        memset(&t, 0, sizeof t);
        t.def = def;
        t.ve = &ve;
        t.mat = m->m;
        t.mat.e -= (double)m->x0;
        t.mat.f -= (double)m->y0;
        t.w = m->ancho;
        t.h = m->alto;
        t.muestras = m->muestras;
        t.n_sub = m->n_sub;
        t.fila_bits = fila_bits;
        t.n_filas = n_filas;
        t.n_franjas = nf;
        size_t total_sub = npix * (size_t)m->n_sub;
        int ok = 1;
        for (int i = 0; i < nf; i++) {
            t.subs[i] = a_calloc(total_sub, sizeof(uint32_t));
            if (!t.subs[i]) { ok = 0; break; }
        }
        Pool *pool = ok ? pool_nuevo(nf) : NULL;
        if (pool) {
            pool_paralelo(pool, tipo5_franja, &t, nf);
            pool_libre(pool);
            AEstado est = A_OK;
            for (int i = 0; i < nf; i++) {
                if (t.estados[i] != A_OK) { est = t.estados[i]; break; }
            }
            if (est == A_OK) {
                uint32_t *base = t.subs[0];
                for (int i = 1; i < nf; i++) {
                    const uint32_t *src = t.subs[i];
                    for (size_t k = 0; k < total_sub; k++) {
                        uint32_t v = src[k];
                        if (v) base[k] = v;
                    }
                    free(t.subs[i]);
                    t.subs[i] = NULL;
                }
                malla_volcar_sub(m->l, base, m->n_sub, m->x0, m->y0, m->ancho, m->alto);
                free(base);
                return A_OK;
            }
        }
        for (int i = 0; i < nf; i++) free(t.subs[i]);
    }

    size_t tam = (size_t)def->columnas * (size_t)paso;
    float *fila_a = a_malloc(tam * sizeof(float));
    float *fila_b = a_malloc(tam * sizeof(float));
    if (!fila_a || !fila_b) {
        free(fila_a);
        free(fila_b);
        return A_ERR_MEMORIA;
    }
    LectorBits lb = {def->datos, def->datos_len, 0, 0, 0, 0};
    int na = leer_fila_rapida(&lb, def, &ve, fila_a);
    if (na > 0) malla_transforma(m, fila_a, na, paso);
    AEstado est = na >= 2 ? A_OK : A_ERR_FORMATO;
    while (est == A_OK) {
        int nb = leer_fila_rapida(&lb, def, &ve, fila_b);
        if (nb > 0) malla_transforma(m, fila_b, nb, paso);
        int n = na < nb ? na : nb;
        for (int i = 0; i + 1 < n; i++) {
            const float *a0 = fila_a + (size_t)i * (size_t)paso;
            const float *a1 = a0 + paso;
            const float *b0 = fila_b + (size_t)i * (size_t)paso;
            const float *b1 = b0 + paso;
            Punto p0 = {a0[0], a0[1]}, p1 = {b0[0], b0[1]};
            Punto p2 = {a1[0], a1[1]}, p3 = {b1[0], b1[1]};
            malla_triangulo(m, &p0, &p1, &p2, a0 + 2, b0 + 2, a1 + 2);
            malla_triangulo(m, &p2, &p1, &p3, a1 + 2, b0 + 2, b1 + 2);
        }
        if (nb < def->columnas) break;
        float *tmp = fila_a;
        fila_a = fila_b;
        fila_b = tmp;
        na = nb;
    }
    free(fila_a);
    free(fila_b);
    return est;
}

// ---------------------------------------------------------------- tipo 4

static AEstado pintar_tipo4(Malla *m, const SombraDef *def) {
    if (!def->datos || def->datos_len == 0) return A_ERR_FORMATO;
    if (def->bits_coord < 1 || def->bits_coord > 32) return A_ERR_FORMATO;
    if (def->bits_comp < 1 || def->bits_comp > 16) return A_ERR_FORMATO;
    if (def->bits_flag < 2 || def->bits_flag > 8) return A_ERR_FORMATO;
    int ncomp = def->con_funcion ? 1 : def->ncomp;
    if (ncomp < 1 || ncomp > SOMBRA_MAX_COMP) return A_ERR_FORMATO;
    int paso = 2 + ncomp;
    size_t bytes = (size_t)paso * sizeof(float);
    float ult[3][SOMBRA_MAX_COMP + 2];   // último triángulo completo
    float tri[3][SOMBRA_MAX_COMP + 2];   // triángulo en curso
    float nuevo[SOMBRA_MAX_COMP + 2];
    int hay = 0;       // hay un triángulo anterior con el que compartir
    int en_curso = 0;  // vértices guardados del triángulo en curso (0 a 3)
    LectorBits lb = {def->datos, def->datos_len, 0, 0, 0, 0};
    while (!lb.fin) {
        int flag = (int)lb_leer(&lb, def->bits_flag);
        if (!leer_vertice(&lb, def, nuevo)) break;
        lb_alinear(&lb);  // ISO 32000-1 §8.7.4.5.5: cada vértice se completa al byte
        malla_transforma(m, nuevo, 1, paso);
        if (flag < 0 || flag > 2) flag = 0;
        if (en_curso > 0) {
            memcpy(tri[en_curso], nuevo, bytes);
            if (++en_curso < 3) continue;
        } else if (flag == 1 && hay) {
            // Continúa la última arista: los vértices 2.º y 3.º del triángulo
            // anterior y el nuevo.
            memcpy(tri[0], ult[1], bytes);
            memcpy(tri[1], ult[2], bytes);
            memcpy(tri[2], nuevo, bytes);
        } else if (flag == 2 && hay) {
            // Abanico en torno al primer vértice: el 1.º y el 3.º del anterior.
            memcpy(tri[0], ult[0], bytes);
            memcpy(tri[1], ult[2], bytes);
            memcpy(tri[2], nuevo, bytes);
        } else {
            // Bandera 0 (o la primera): empieza un triángulo nuevo; los dos
            // vértices siguientes lo completan sin mirar sus banderas.
            memcpy(tri[0], nuevo, bytes);
            en_curso = 1;
            continue;
        }
        Punto pa = {tri[0][0], tri[0][1]}, pb = {tri[1][0], tri[1][1]}, pc = {tri[2][0], tri[2][1]};
        malla_triangulo(m, &pa, &pb, &pc, tri[0] + 2, tri[1] + 2, tri[2] + 2);
        memcpy(ult, tri, sizeof ult);
        hay = 1;
        en_curso = 0;
    }
    return A_OK;
}

// ---------------------------------------------------------------- tipos 6 y 7

static void pesos_bezier(double t, double b[4]) {
    double s = 1.0 - t;
    b[0] = s * s * s;
    b[1] = 3.0 * s * s * t;
    b[2] = 3.0 * s * t * t;
    b[3] = t * t * t;
}

// Curva de Bézier cúbica de un escalar.
static double bezier3(const double p[4], double t) {
    double s = 1.0 - t;
    return s * s * s * p[0] + 3.0 * s * s * t * p[1] + 3.0 * s * t * t * p[2] + t * t * t * p[3];
}

// Parche Coons de 12 puntos: p0..p3 borde inferior, p3..p6 derecho,
// p6..p9 superior (recorrido al revés para u creciente) y p9..p0 izquierdo.
static double coons_eval(const double p[12], double u, double v) {
    double abajo[4] = {p[0], p[1], p[2], p[3]};
    double arriba[4] = {p[9], p[8], p[7], p[6]};
    double izquierda[4] = {p[0], p[11], p[10], p[9]};
    double derecha[4] = {p[3], p[4], p[5], p[6]};
    double bilineal = (1.0 - u) * (1.0 - v) * p[0] + u * (1.0 - v) * p[3] +
                      u * v * p[6] + (1.0 - u) * v * p[9];
    return (1.0 - v) * bezier3(abajo, u) + v * bezier3(arriba, u) +
           (1.0 - u) * bezier3(izquierda, v) + u * bezier3(derecha, v) - bilineal;
}

// Parche tensor de 16 puntos: rejilla 4x4, filas de abajo arriba.
static double tensor_eval(const double p[16], double u, double v) {
    double bu[4], bv[4];
    pesos_bezier(u, bu);
    pesos_bezier(v, bv);
    double s = 0.0;
    for (int j = 0; j < 4; j++)
        for (int i = 0; i < 4; i++) s += bu[i] * bv[j] * p[4 * j + i];
    return s;
}

// Tesela un parche (Coons o tensor) en una rejilla de triángulos Gouraud.
// `ctrl` lleva los puntos de control (nvert pares x, y) y `colores` las cuatro
// esquinas del parche (c00, c10, c01, c11), cada una con ncomp componentes: el
// color se interpola bilinealmente, no como un control más de la superficie.
static void parche_emitir(Malla *m, int tensor, const float *ctrl, int nvert,
                          const float *colores, int ncomp) {
    int paso = 2 + ncomp;
    int N = PARCHE_PASOS;
    float rejilla[2][(PARCHE_PASOS + 1) * (2 + SOMBRA_MAX_COMP)];
    int fila_ant = 0, fila_act = 1;
    double cx[16] = {0}, cy[16] = {0};
    float xmin, xmax, ymin, ymax, lado;
    if (ncomp < 1) ncomp = 1;
    if (ncomp > SOMBRA_MAX_COMP) ncomp = SOMBRA_MAX_COMP;
    paso = 2 + ncomp;
    for (int q = 0; q < nvert; q++) {
        cx[q] = ctrl[2 * q];
        cy[q] = ctrl[2 * q + 1];
    }
    // Un parche de pocos píxeles no se parte en 8×8: los triángulos quedarían
    // por debajo del píxel y no cubrirían ningún centro. 250 000 parches de
    // medio punto caben así en el tiempo y no desaparecen.
    xmin = xmax = (float)cx[0];
    ymin = ymax = (float)cy[0];
    for (int q = 1; q < nvert; q++) {
        if ((float)cx[q] < xmin) xmin = (float)cx[q];
        if ((float)cx[q] > xmax) xmax = (float)cx[q];
        if ((float)cy[q] < ymin) ymin = (float)cy[q];
        if ((float)cy[q] > ymax) ymax = (float)cy[q];
    }
    lado = xmax - xmin;
    if (ymax - ymin > lado) lado = ymax - ymin;
    if (!(lado > 0.0f) || !isfinite(lado)) return;
    if (lado < 1.0f) {
        // Subpíxel: se pinta el píxel del centroide con el color medio.
        float rgb[3];
        double comp[SOMBRA_MAX_COMP];
        double comp_fn[SOMBRA_MAX_COMP];
        int px = (int)floor(0.5 * (xmin + xmax));
        int py = (int)floor(0.5 * (ymin + ymax));
        if (px < m->x0 || py < m->y0 || px > m->x0 + m->ancho - 1 ||
            py > m->y0 + m->alto - 1)
            return;
        for (int k = 0; k < ncomp; k++) {
            double c00 = colores[k];
            double c10 = colores[SOMBRA_MAX_COMP + k];
            double c01 = colores[2 * SOMBRA_MAX_COMP + k];
            double c11 = colores[3 * SOMBRA_MAX_COMP + k];
            comp[k] = 0.25 * (c00 + c10 + c01 + c11);
        }
        malla_evalua_color(m, comp, comp_fn, rgb);
        malla_frag_mask(m, px, py, m->muestras == 1 ? 1u : 0xFu, rgb);
        return;
    }
    if (lado < 2.0f) N = 1;
    else if (lado < 6.0f) N = 2;
    else if (lado < 16.0f) N = 4;
    for (int j = 0; j <= N; j++) {
        double v = (double)j / (double)N;
        float *fila = rejilla[fila_act];
        for (int i = 0; i <= N; i++) {
            double u = (double)i / (double)N;
            float *destino = fila + (size_t)i * (size_t)paso;
            destino[0] = (float)(tensor ? tensor_eval(cx, u, v) : coons_eval(cx, u, v));
            destino[1] = (float)(tensor ? tensor_eval(cy, u, v) : coons_eval(cy, u, v));
            for (int k = 0; k < ncomp; k++) {
                // `colores` llega como float[4][SOMBRA_MAX_COMP]: el paso es
                // SOMBRA_MAX_COMP, no ncomp.
                double c00 = colores[k];
                double c10 = colores[SOMBRA_MAX_COMP + k];
                double c01 = colores[2 * SOMBRA_MAX_COMP + k];
                double c11 = colores[3 * SOMBRA_MAX_COMP + k];
                destino[2 + k] = (float)((1.0 - u) * (1.0 - v) * c00 +
                                         u * (1.0 - v) * c10 +
                                         (1.0 - u) * v * c01 + u * v * c11);
            }
        }
        if (j > 0) {
            const float *ant = rejilla[fila_ant];
            for (int i = 0; i < N; i++) {
                const float *a0 = ant + (size_t)i * (size_t)paso;
                const float *a1 = a0 + paso;
                const float *b0 = fila + (size_t)i * (size_t)paso;
                const float *b1 = b0 + paso;
                Punto p0 = {a0[0], a0[1]}, p1 = {b0[0], b0[1]};
                Punto p2 = {a1[0], a1[1]}, p3 = {b1[0], b1[1]};
                malla_triangulo(m, &p0, &p1, &p2, a0 + 2, b0 + 2, a1 + 2);
                malla_triangulo(m, &p2, &p1, &p3, a1 + 2, b0 + 2, b1 + 2);
            }
        }
        int tmp = fila_ant;
        fila_ant = fila_act;
        fila_act = tmp;
    }
}

static inline void copia_punto(float *dst, const float *src) {
    dst[0] = src[0];
    dst[1] = src[1];
}

static inline void copia_color(float *dst, const float *src, int ncomp) {
    memcpy(dst, src, (size_t)ncomp * sizeof *dst);
}

// Malla de parches (tipos 6 y 7). El flujo sigue ISO 32000-1 §8.7.4.5.7-8: por
// parche, un flag y después TODAS las coordenadas y luego los colores, nunca
// intercalados por vértice. La bandera 0 trae los nvert puntos y las 4 esquinas;
// las 1, 2 y 3 comparten 4 puntos y 2 colores con el parche anterior.
static AEstado pintar_parches(Malla *m, const SombraDef *def, int tensor) {
    if (!def->datos || def->datos_len == 0) return A_ERR_FORMATO;
    if (def->bits_coord < 1 || def->bits_coord > 32) return A_ERR_FORMATO;
    if (def->bits_comp < 1 || def->bits_comp > 16) return A_ERR_FORMATO;
    if (def->bits_flag < 2 || def->bits_flag > 8) return A_ERR_FORMATO;
    int ncomp = def->con_funcion ? 1 : def->ncomp;
    if (ncomp < 1 || ncomp > SOMBRA_MAX_COMP) return A_ERR_FORMATO;
    int nvert = tensor ? 16 : 12;
    if (def->vertices_parche > 0 && def->vertices_parche != nvert) return A_ERR_FORMATO;
    LectorBits lb = {def->datos, def->datos_len, 0, 0, 0, 0};
    float g[16][2] = {{0}};             // rejilla 4x4: fila = v, columna = u
    float cg[4][SOMBRA_MAX_COMP] = {{0}};  // esquinas: c00, c10, c01, c11
    float nuevo[16][2] = {{0}}, nc[4][SOMBRA_MAX_COMP] = {{0}};
    int anterior_valido = 0;
    malla_asegurar_sub(m);
    while (!lb.fin) {
        // ISO 32000-1 §8.7.4.5.7-8: solo cuentan los 2 bits bajos del flag.
        int flag = (int)(lb_leer(&lb, def->bits_flag) & 3u);
        if (lb.fin) break;
        int ncoord = flag ? nvert - 4 : nvert;
        int ncol = flag ? 2 : 4;
        for (int k = 0; k < ncoord; k++) leer_coord(&lb, def, nuevo[k]);
        for (int k = 0; k < ncol; k++) leer_color(&lb, def, nc[k]);
        if (lb.fin) break;
        if (flag && !anterior_valido) break;  // el primer parche debe llevar flag 0
        for (int k = 0; k < ncoord; k++) {
            Punto p = matriz_aplica(m->m, (Punto){nuevo[k][0], nuevo[k][1]});
            nuevo[k][0] = (float)p.x;
            nuevo[k][1] = (float)p.y;
        }
        if (flag == 0) {
            copia_punto(g[0], nuevo[0]); copia_punto(g[1], nuevo[11]);
            copia_punto(g[2], nuevo[10]); copia_punto(g[3], nuevo[9]);
            copia_punto(g[4], nuevo[1]); copia_punto(g[7], nuevo[8]);
            copia_punto(g[8], nuevo[2]); copia_punto(g[11], nuevo[7]);
            copia_punto(g[12], nuevo[3]); copia_punto(g[13], nuevo[4]);
            copia_punto(g[14], nuevo[5]); copia_punto(g[15], nuevo[6]);
            if (tensor) {
                copia_punto(g[5], nuevo[12]); copia_punto(g[6], nuevo[15]);
                copia_punto(g[9], nuevo[13]); copia_punto(g[10], nuevo[14]);
            }
            copia_color(cg[0], nc[0], ncomp); copia_color(cg[1], nc[3], ncomp);
            copia_color(cg[2], nc[1], ncomp); copia_color(cg[3], nc[2], ncomp);
        } else {
            // Todo se lee de una copia: las asignaciones nuevas pisan la rejilla.
            float og[16][2], oc[4][SOMBRA_MAX_COMP];
            memcpy(og, g, sizeof og);
            memcpy(oc, cg, sizeof oc);
            if (flag == 1) {
                copia_punto(g[0], og[12]); copia_punto(g[4], og[13]);
                copia_punto(g[8], og[14]); copia_punto(g[12], og[15]);
                copia_color(cg[0], oc[2], ncomp); copia_color(cg[2], oc[3], ncomp);
            } else if (flag == 2) {
                copia_punto(g[0], og[15]); copia_punto(g[4], og[11]);
                copia_punto(g[8], og[7]); copia_punto(g[12], og[3]);
                copia_color(cg[0], oc[3], ncomp); copia_color(cg[2], oc[1], ncomp);
            } else {
                copia_punto(g[0], og[3]); copia_punto(g[4], og[2]);
                copia_punto(g[8], og[1]); copia_punto(g[12], og[0]);
                copia_color(cg[0], oc[1], ncomp); copia_color(cg[2], oc[0], ncomp);
            }
            copia_punto(g[13], nuevo[0]); copia_punto(g[14], nuevo[1]);
            copia_punto(g[15], nuevo[2]); copia_punto(g[11], nuevo[3]);
            copia_punto(g[7], nuevo[4]); copia_punto(g[1], nuevo[7]);
            copia_punto(g[2], nuevo[6]); copia_punto(g[3], nuevo[5]);
            copia_color(cg[3], nc[0], ncomp); copia_color(cg[1], nc[1], ncomp);
            if (tensor) {
                copia_punto(g[5], nuevo[8]); copia_punto(g[6], nuevo[11]);
                copia_punto(g[9], nuevo[9]); copia_punto(g[10], nuevo[10]);
            }
        }
        if (tensor) {
            parche_emitir(m, 1, &g[0][0], 16, &cg[0][0], ncomp);
        } else {
            // coons_eval espera el borde en su orden: abajo, derecha, arriba
            // (al revés) e izquierda (al revés), sacado de la rejilla 4x4.
            float ctrl[12][2];
            copia_punto(ctrl[0], g[0]); copia_punto(ctrl[1], g[1]);
            copia_punto(ctrl[2], g[2]); copia_punto(ctrl[3], g[3]);
            copia_punto(ctrl[4], g[7]); copia_punto(ctrl[5], g[11]);
            copia_punto(ctrl[6], g[15]);
            copia_punto(ctrl[7], g[14]); copia_punto(ctrl[8], g[13]);
            copia_punto(ctrl[9], g[12]);
            copia_punto(ctrl[10], g[8]); copia_punto(ctrl[11], g[4]);
            parche_emitir(m, 0, &ctrl[0][0], 12, &cg[0][0], ncomp);
        }
        anterior_valido = 1;
    }
    return A_OK;
}

// ---------------------------------------------------------------- API

struct Sombra {
    SombraDef def;
};

static int tipo_valido(int t) {
    return t >= (int)SOMBRA_FUNCION && t <= (int)SOMBRA_PARCHE_TENSOR;
}

static AEstado pintar_def(LienzoSombra *l, const SombraDef *def, Matriz m, Rect clip,
                          FuncEval fn, void *fnctx, int n_hilos) {
    if (!def || !lienzo_sombra_valido(l) || !tipo_valido((int)def->tipo)) return A_ERR_FORMATO;
    int ix0, iy0, ix1, iy1;
    if (!rango_pixeles(clip, l->ancho, l->alto, &ix0, &iy0, &ix1, &iy1)) return A_OK;
    if (def->hay_fondo) {
        float bg[3] = {recortar01(def->fondo[0]), recortar01(def->fondo[1]),
                       recortar01(def->fondo[2])};
        for (int y = iy0; y <= iy1; y++)
            for (int x = ix0; x <= ix1; x++)
                lienzo_poner(l, x, y, bg);
    }
    switch (def->tipo) {
    case SOMBRA_FUNCION:
    case SOMBRA_AXIAL:
    case SOMBRA_RADIAL: {
        if (!fn) return A_ERR_FORMATO;
        Matriz inv;
        if (!matriz_inversa(m, &inv)) return A_OK;  // matriz singular: no se pinta
        if (def->tipo == SOMBRA_FUNCION)
            return pintar_tipo1(l, def, m, inv, fn, fnctx, ix0, iy0, ix1, iy1, n_hilos);
        if (def->tipo == SOMBRA_AXIAL)
            return pintar_tipo2(l, def, inv, fn, fnctx, ix0, iy0, ix1, iy1);
        return pintar_tipo3(l, def, inv, fn, fnctx, ix0, iy0, ix1, iy1);
    }
    default: {
        if (def->ncomp < 1 || def->ncomp > SOMBRA_MAX_COMP) return A_ERR_FORMATO;
        if (def->con_funcion && !fn) return A_ERR_FORMATO;
        Malla malla;
        malla_iniciar(&malla, l, def, m, fn, fnctx, ix0, iy0, ix1, iy1);
        AEstado est;
        if (def->tipo == SOMBRA_MALLA_RETICULA) est = pintar_tipo5_paralelo(&malla, def, n_hilos);
        else if (def->tipo == SOMBRA_MALLA_LIBRE) est = pintar_tipo4(&malla, def);
        else est = pintar_parches(&malla, def, def->tipo == SOMBRA_PARCHE_TENSOR);
        malla_terminar(&malla);
        return est;
    }
    }
}

Sombra *sombra_preparar(const SombraDef *def) {
    if (!def || !tipo_valido((int)def->tipo)) return NULL;
    Sombra *s = a_malloc(sizeof *s);
    if (s) s->def = *def;
    return s;
}

AEstado sombra_pintar(LienzoSombra *l, const Sombra *s, Matriz m, Rect clip,
                      FuncEval fn, void *fnctx) {
    if (!s) return A_ERR_FORMATO;
    return pintar_def(l, &s->def, m, clip, fn, fnctx, 1);
}

AEstado sombra_pintar_paralelo(LienzoSombra *l, const Sombra *s, Matriz m, Rect clip,
                               FuncEval fn, void *fnctx, int n_hilos) {
    if (!s) return A_ERR_FORMATO;
    return pintar_def(l, &s->def, m, clip, fn, fnctx, n_hilos);
}

void sombra_destruir(Sombra *s) {
    free(s);
}

AEstado sombra_dibujar(LienzoSombra *l, const SombraDef *def, Matriz m, Rect clip,
                       FuncEval fn, void *fnctx) {
    if (!def) return A_ERR_FORMATO;
    return pintar_def(l, def, m, clip, fn, fnctx, 1);
}
