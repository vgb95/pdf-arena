// raster.c: rasterizador de caminos de Anacleto.
//
// Ataca sobre todo al abismo y al ovillo:
// - abismo: un único camino con millones de segmentos (y 4^n rectángulos por
//   nivel del quadtree). Las aristas se guardan una sola vez en una tabla
//   indexada por fila y la lista de aristas activas se conserva entre filas
//   (no se resucitan aristas); los buffers de la lista activa crecen con lo
//   que de verdad hay activo, no con el total de segmentos.
// - ovillo: 1 M de aristas finísimas. La cobertura de cada celda se calcula
//   analíticamente (área exacta bajo la arista, en punto fijo 16.16) y se
//   acumula por diferencias: el tramo completo de una arista cuesta O(1) y solo
//   las columnas parciales de sus extremos pagan el cálculo exacto.
// - malla / fractal: muchos rellenos solapados de pocos píxeles; el coste va
//   con el área tocada y el rango de filas se puede repartir en bandas.
//
// El punto fijo 16.16 se usa dentro de cada fila (coordenadas relativas a la
// fila); los extremos de la arista viven en doble para no arrastrar error al
// avanzar de fila en fila.

#include "raster.h"

#include <float.h>
#include <limits.h>

#if defined(__ARM_NEON) || defined(__ARM_NEON__)
#include <arm_neon.h>
#define RASTER_NEON 1
#else
#define RASTER_NEON 0
#endif

// Algunos intrínsecos (vld4q_*, vst3q_*) solo existen en AArch64; en un ARM
// NEON de 32 bits se usa el respaldo escalar.
#if RASTER_NEON && defined(__aarch64__)
#define RASTER_NEON64 1
#else
#define RASTER_NEON64 0
#endif

#define UNO 65536
#define UNO2 ((int64_t)UNO * (int64_t)UNO)
#define PI 3.14159265358979323846
#define X_TOPE ((int64_t)1 << 45)  // |x| máximo en 16.16 (±5,5e8 px)
#define Y_TOPE ((int64_t)1 << 30)  // |y| máximo en 16.16 (16384 px)
#define ARISTAS_TOPE (1 << 26)     // 67 M de aristas por relleno: tope de seguridad

// ------------------------------------------------------------------ aritmética

// División entera hacia abajo (b > 0).
static inline int64_t piso_div(int64_t a, int64_t b) {
    int64_t q = a / b;
    if (a % b != 0 && a < 0) q--;
    return q;
}

// División entera redondeada al más cercano.
static inline int64_t div_redondeada(int64_t num, int64_t den) {
    if (den == 0) return 0;
    if (den < 0) {
        num = -num;
        den = -den;
    }
    if (num >= 0) return (num + den / 2) / den;
    return -((-num + den / 2) / den);
}

// Primitiva de clamp(u, 0, UNO): integral de 0 a u.
static inline int64_t phi(int64_t u) {
    if (u <= 0) return 0;
    if (u >= UNO) return (int64_t)UNO * u - UNO2 / 2;
    return u * u / 2;
}

// Área de la columna [umbral, umbral+UNO) bajo el segmento (xa,ya)-(xb,yb):
//   ∫ clamp(x(y) - umbral, 0, UNO) dy
// en unidades de 16.16 al cuadrado (UNO2 = un píxel entero).
static int64_t area_columna(int64_t xa, int64_t xb, int64_t ya, int64_t yb, int64_t umbral) {
    int64_t dy = yb - ya;
    if (dy <= 0) return 0;
    int64_t ua = xa - umbral;
    int64_t ub = xb - umbral;
    if (ua <= 0 && ub <= 0) return 0;
    if (ua >= UNO && ub >= UNO) return dy * UNO;
    int64_t dx = xb - xa;
    if (dx == 0) {
        int64_t u = ua < 0 ? 0 : (ua > UNO ? UNO : ua);
        return u * dy;
    }
    // (Phi(ub) - Phi(ua)) / dx es la media de clamp sobre el tramo; se divide
    // antes de multiplicar por dy para que no desborde con coordenadas lejanas.
    int64_t media = div_redondeada(phi(ub) - phi(ua), dx);
    return dy * media;
}

// Lleva x (en píxeles) a 16.16 acotando ANTES de redondear: x*UNO puede
// desbordar int64 y llround de un valor fuera de rango es indefinido.
static inline int64_t x_a_fijo(double x) {
    const double tope = (double)X_TOPE / (double)UNO;
    if (x > tope) x = tope;
    else if (x < -tope) x = -tope;
    else if (isnan(x)) x = 0;
    return llround(x * (double)UNO);
}

// ------------------------------------------------------------------ lienzo

static Lienzo *lienzo_crea(int ancho, int alto, int paso, LienzoFormato formato) {
    if (ancho <= 0 || alto <= 0) return NULL;
    int bytes = formato == LIENZO_U8 ? 4 : 16;
    if (ancho > (INT_MAX - 16) / bytes) return NULL;
    int minimo = ancho * bytes;
    if (paso < minimo) paso = minimo;
    if (formato == LIENZO_F32 && (paso & 3) != 0) paso = (paso + 3) & ~3;
    if ((size_t)paso > SIZE_MAX / (size_t)alto) return NULL;
    Lienzo *l = a_calloc(1, sizeof *l);
    if (!l) return NULL;
    l->datos = a_calloc((size_t)paso, (size_t)alto);
    if (!l->datos) {
        free(l);
        return NULL;
    }
    l->ancho = ancho;
    l->alto = alto;
    l->paso = paso;
    l->formato = formato;
    return l;
}

Lienzo *lienzo_nuevo(int ancho, int alto) {
    return lienzo_crea(ancho, alto, 0, LIENZO_U8);
}

Lienzo *lienzo_nuevo_paso(int ancho, int alto, int paso) {
    return lienzo_crea(ancho, alto, paso, LIENZO_U8);
}

Lienzo *lienzo_nuevo_float(int ancho, int alto) {
    return lienzo_crea(ancho, alto, 0, LIENZO_F32);
}

Lienzo *lienzo_nuevo_float_paso(int ancho, int alto, int paso) {
    return lienzo_crea(ancho, alto, paso, LIENZO_F32);
}

void lienzo_libre(Lienzo *l) {
    if (!l) return;
    free(l->datos);
    free(l);
}

void lienzo_borrar(Lienzo *l) {
    if (!l) return;
    memset(l->datos, 0, (size_t)l->paso * (size_t)l->alto);
}

int lienzo_ancho(const Lienzo *l) { return l ? l->ancho : 0; }
int lienzo_alto(const Lienzo *l) { return l ? l->alto : 0; }
int lienzo_paso(const Lienzo *l) { return l ? l->paso : 0; }
LienzoFormato lienzo_formato(const Lienzo *l) { return l ? l->formato : LIENZO_U8; }
uint8_t *lienzo_datos(Lienzo *l) { return l ? (uint8_t *)l->datos : NULL; }
const uint8_t *lienzo_datos_const(const Lienzo *l) { return l ? (const uint8_t *)l->datos : NULL; }
float *lienzo_datos_float(Lienzo *l) { return l ? (float *)l->datos : NULL; }

void lienzo_limpiar_zona(Lienzo *l, Rect r) {
    if (!l || !l->datos || rect_vacio_p(r)) return;
    int x0 = (int)floor(r.x0), y0 = (int)floor(r.y0);
    int x1 = (int)ceil(r.x1), y1 = (int)ceil(r.y1);
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > l->ancho) x1 = l->ancho;
    if (y1 > l->alto) y1 = l->alto;
    if (x0 >= x1 || y0 >= y1) return;
    size_t bytes = l->formato == LIENZO_U8 ? 4 : 16;
    for (int y = y0; y < y1; y++)
        memset((uint8_t *)l->datos + (size_t)y * (size_t)l->paso + (size_t)x0 * bytes, 0,
               (size_t)(x1 - x0) * bytes);
}

// Compone una fila RGBA U8 premultiplicada sobre blanco: canal + (255 - alfa),
// saturando en 255.
static void fila_a_rgb_u8(const uint8_t *f, uint8_t *destino, int ancho) {
    int x = 0;
#if RASTER_NEON64
    const uint8x16_t c255 = vdupq_n_u8(255);
    for (; x + 16 <= ancho; x += 16) {
        uint8x16x4_t px = vld4q_u8(f + 4 * x);
        uint8x16_t inv = vsubq_u8(c255, px.val[3]);
        uint8x16x3_t rgb;
        rgb.val[0] = vqaddq_u8(px.val[0], inv);
        rgb.val[1] = vqaddq_u8(px.val[1], inv);
        rgb.val[2] = vqaddq_u8(px.val[2], inv);
        vst3q_u8(destino, rgb);
        destino += 48;
    }
#endif
    for (; x < ancho; x++) {
        int a = f[4 * x + 3];
        int r = f[4 * x] + 255 - a;
        int g = f[4 * x + 1] + 255 - a;
        int b = f[4 * x + 2] + 255 - a;
        destino[0] = (uint8_t)(r > 255 ? 255 : r);
        destino[1] = (uint8_t)(g > 255 ? 255 : g);
        destino[2] = (uint8_t)(b > 255 ? 255 : b);
        destino += 3;
    }
}

// Lo mismo para RGBA en coma flotante: (canal + 1 - alfa) * 255, recortado y
// redondeado. La versión vectorizada hace la cuenta en el mismo orden que la
// escalar para que el redondeo coincida bit a bit.
static void fila_a_rgb_f32(const float *f, uint8_t *destino, int ancho) {
    int x = 0;
#if RASTER_NEON64
    const float32x4_t cero = vdupq_n_f32(0.0f);
    const float32x4_t tope = vdupq_n_f32(255.0f);
    const float32x4_t uno = vdupq_n_f32(1.0f);
    const float32x4_t escala = vdupq_n_f32(255.0f);
    const float32x4_t medio = vdupq_n_f32(0.5f);
    for (; x + 4 <= ancho; x += 4) {
        float32x4x4_t px = vld4q_f32(f + 4 * x);
        float32x4_t r = vmulq_f32(vsubq_f32(vaddq_f32(px.val[0], uno), px.val[3]), escala);
        float32x4_t g = vmulq_f32(vsubq_f32(vaddq_f32(px.val[1], uno), px.val[3]), escala);
        float32x4_t b = vmulq_f32(vsubq_f32(vaddq_f32(px.val[2], uno), px.val[3]), escala);
        r = vaddq_f32(vminq_f32(tope, vmaxq_f32(cero, r)), medio);
        g = vaddq_f32(vminq_f32(tope, vmaxq_f32(cero, g)), medio);
        b = vaddq_f32(vminq_f32(tope, vmaxq_f32(cero, b)), medio);
        uint32_t rr[4], gg[4], bb[4];
        vst1q_u32(rr, vcvtq_u32_f32(r));
        vst1q_u32(gg, vcvtq_u32_f32(g));
        vst1q_u32(bb, vcvtq_u32_f32(b));
        for (int k = 0; k < 4; k++) {
            destino[0] = (uint8_t)rr[k];
            destino[1] = (uint8_t)gg[k];
            destino[2] = (uint8_t)bb[k];
            destino += 3;
        }
    }
#endif
    for (; x < ancho; x++) {
        float a = f[4 * x + 3];
        float r = (f[4 * x] + 1.0f - a) * 255.0f;
        float g = (f[4 * x + 1] + 1.0f - a) * 255.0f;
        float b = (f[4 * x + 2] + 1.0f - a) * 255.0f;
        if (r < 0) r = 0;
        if (r > 255) r = 255;
        if (g < 0) g = 0;
        if (g > 255) g = 255;
        if (b < 0) b = 0;
        if (b > 255) b = 255;
        destino[0] = (uint8_t)(r + 0.5f);
        destino[1] = (uint8_t)(g + 0.5f);
        destino[2] = (uint8_t)(b + 0.5f);
        destino += 3;
    }
}

void lienzo_a_rgb(const Lienzo *l, uint8_t *destino) {
    if (!l || !destino) return;
    for (int y = 0; y < l->alto; y++) {
        if (l->formato == LIENZO_U8) {
            const uint8_t *f = (const uint8_t *)l->datos + (size_t)y * (size_t)l->paso;
            fila_a_rgb_u8(f, destino, l->ancho);
        } else {
            const float *f = (const float *)l->datos + (size_t)y * (size_t)(l->paso / 4);
            fila_a_rgb_f32(f, destino, l->ancho);
        }
        destino += (size_t)l->ancho * 3;
    }
}

// ------------------------------------------------------------------ ruta

enum {
    CMD_MOVER = 0,
    CMD_LINEA = 1,
    CMD_CURVA = 2,
    CMD_CERRAR = 3,
};

#define RUTA_TOPE_PUNTOS (1 << 26)  // 67 M de puntos: tope de seguridad
#define RUTA_COMPACTA 8192         // a partir de aquí los puntos van en simple

struct Ruta {
    union {
        double *d;
        float *f;
    } pts;
    uint8_t *cmd;
    int n, cap;    // comandos
    int np;        // puntos
    int compacta;  // 1: pts.f (simple); 0: pts.d (doble)
    int rota;
    Punto actual, inicio;
    Rect caja;
};

Ruta *ruta_nueva(void) {
    Ruta *r = a_calloc(1, sizeof *r);
    if (!r) return NULL;
    r->caja = rect_vacio();
    return r;
}

void ruta_libre(Ruta *r) {
    if (!r) return;
    if (r->compacta) free(r->pts.f);
    else free(r->pts.d);
    free(r->cmd);
    free(r);
}

void ruta_reiniciar(Ruta *r) {
    if (!r) return;
    r->n = 0;
    r->np = 0;
    r->rota = 0;
    r->actual = (Punto){0, 0};
    r->inicio = (Punto){0, 0};
    r->caja = rect_vacio();
}

// Reserva sitio para `puntos` puntos más y `1` comando más.
static int ruta_reserva(Ruta *r, int puntos) {
    if (r->rota) return 0;
    if (puntos > RUTA_TOPE_PUNTOS - r->np) {
        r->rota = 1;
        return 0;
    }
    int necesarios = r->np + puntos;
    if (necesarios <= r->cap && r->cap > 0) return 1;
    int cap = r->cap ? r->cap : 64;
    while (cap < necesarios) {
        if (cap > INT_MAX / 2) {
            cap = necesarios;
            break;
        }
        cap *= 2;
    }
    uint8_t *c = a_realloc(r->cmd, (size_t)cap);
    if (!c) {
        r->rota = 1;
        return 0;
    }
    r->cmd = c;
    if (!r->compacta && cap > RUTA_COMPACTA) {
        float *f = a_malloc((size_t)cap * 2 * sizeof(float));
        if (f) {
            for (int k = 0; k < r->np; k++) {
                f[2 * k] = (float)r->pts.d[2 * k];
                f[2 * k + 1] = (float)r->pts.d[2 * k + 1];
            }
            free(r->pts.d);
            r->pts.f = f;
            r->compacta = 1;
        }
    }
    if (r->compacta) {
        float *f = a_realloc(r->pts.f, (size_t)cap * 2 * sizeof(float));
        if (!f) {
            r->rota = 1;
            return 0;
        }
        r->pts.f = f;
    } else {
        // Dos dobles por punto (x e y); cap cuenta puntos, no dobles.
        double *d = a_realloc(r->pts.d, (size_t)cap * 2 * sizeof(double));
        if (!d) {
            r->rota = 1;
            return 0;
        }
        r->pts.d = d;
    }
    r->cap = cap;
    return 1;
}

static void ruta_anade(Ruta *r, uint8_t cmd, const Punto *ps, int m) {
    if (!r || !ruta_reserva(r, m)) return;
    for (int i = 0; i < m; i++) {
        if (r->compacta) {
            r->pts.f[2 * (r->np + i)] = (float)ps[i].x;
            r->pts.f[2 * (r->np + i) + 1] = (float)ps[i].y;
        } else {
            r->pts.d[2 * (r->np + i)] = ps[i].x;
            r->pts.d[2 * (r->np + i) + 1] = ps[i].y;
        }
        r->caja = rect_union(r->caja, (Rect){ps[i].x, ps[i].y, ps[i].x, ps[i].y});
    }
    r->cmd[r->n++] = cmd;
    r->np += m;
}

static inline Punto ruta_punto(const Ruta *r, int k) {
    if (r->compacta) return (Punto){r->pts.f[2 * k], r->pts.f[2 * k + 1]};
    return (Punto){r->pts.d[2 * k], r->pts.d[2 * k + 1]};
}

void ruta_mover(Ruta *r, double x, double y) {
    if (!r) return;
    Punto p = {x, y};
    ruta_anade(r, CMD_MOVER, &p, 1);
    r->actual = p;
    r->inicio = p;
}

void ruta_linea(Ruta *r, double x, double y) {
    if (!r) return;
    Punto p = {x, y};
    ruta_anade(r, CMD_LINEA, &p, 1);
    r->actual = p;
}

void ruta_curva(Ruta *r, double x1, double y1, double x2, double y2, double x3, double y3) {
    if (!r) return;
    Punto ps[3] = {{x1, y1}, {x2, y2}, {x3, y3}};
    ruta_anade(r, CMD_CURVA, ps, 3);
    r->actual = ps[2];
}

void ruta_cerrar(Ruta *r) {
    if (!r || r->n == 0) return;
    ruta_anade(r, CMD_CERRAR, NULL, 0);
    r->actual = r->inicio;
}

void ruta_rect(Ruta *r, double x, double y, double ancho, double alto) {
    if (!r) return;
    ruta_mover(r, x, y);
    ruta_linea(r, x + ancho, y);
    ruta_linea(r, x + ancho, y + alto);
    ruta_linea(r, x, y + alto);
    ruta_cerrar(r);
}

int ruta_rota(const Ruta *r) { return r ? r->rota : 1; }
Rect ruta_caja(const Ruta *r) { return r ? r->caja : rect_vacio(); }

// ------------------------------------------------------------------ aplanado

// Tope de subdivisión de una curva: 12 niveles son 4096 hojas como mucho y
// bastan para dejar el polígono a menos de 0,2 px de la curva incluso en una
// página enorme (cada nivel divide el error entre 4). Sin tope, una curva
// degenerada (cuerda corta y puntos de control enormes) nunca se considera
// plana y llega a 2^24 hojas.
#define APLANAR_NIVEL_MAX 12

// Presupuesto de segmentos de curva por ruta dibujada: acota el trabajo total
// aunque la ruta traiga muchas curvas degeneradas. Al agotarse, el aplanado se
// corta y el dibujo se descarta entero, como cuando la ruta se trunca: nunca se
// pinta a medias.
#define APLANAR_SEGMENTOS_TOPE ((int64_t)1 << 20)

// Estado compartido por el aplanado de una ruta: segmentos que quedan por
// entregar y marca de corte. Se gasta un segmento por cada uno que se entrega
// al receptor y el aplanado deja de subdividir en cuanto está cortado.
typedef struct {
    int64_t restante;  // segmentos que se pueden entregar todavía
    int rota;          // el destino se truncó o el presupuesto se agotó
} Presupuesto;

static inline int presupuesto_cortado(const Presupuesto *pr) { return pr->rota; }

// Gasta un segmento; 0 si ya no queda (y deja la ruta marcada como cortada).
static inline int presupuesto_gasta(Presupuesto *pr) {
    if (pr->rota) return 0;
    if (pr->restante <= 0) {
        pr->rota = 1;
        return 0;
    }
    pr->restante--;
    return 1;
}

typedef struct {
    void (*mover)(void *u, Punto p);
    void (*linea)(void *u, Punto p);
    void (*cerrar)(void *u);
    void *u;
} Receptor;

// Banda de filas que se va a rasterizar y holgura para lo que sobresale del
// trazo (inglete, remates). Una curva cuya caja no la toca no se subdivide.
typedef struct {
    double y0, y1;
    double margen;
} Banda;

// La curva cae dentro de la envolvente convexa de sus puntos de control: si esa
// caja no toca la banda, no hay nada que aplanar.
static inline int curva_toca_banda(Punto p0, Punto p1, Punto p2, Punto p3, const Banda *b) {
    double ymin = p0.y, ymax = p0.y;
    const double ys[3] = {p1.y, p2.y, p3.y};
    for (int i = 0; i < 3; i++) {
        if (ys[i] < ymin) ymin = ys[i];
        if (ys[i] > ymax) ymax = ys[i];
    }
    return !(ymax < b->y0 - b->margen || ymin > b->y1 + b->margen);
}

static void aplanar_curva(const Receptor *rec, Punto p0, Punto p1, Punto p2, Punto p3,
                          double tol, int nivel, const Banda *banda, Presupuesto *pr) {
    if (presupuesto_cortado(pr)) return;
    // Un punto no finito (una matriz con inf sobre una coordenada 0 da NaN)
    // haría que la prueba de planitud fuese NaN y no se cumpliese nunca: se
    // entrega la cuerda, si su destino es finito, y se corta aquí.
    if (!isfinite(p0.x) || !isfinite(p0.y) || !isfinite(p1.x) || !isfinite(p1.y) ||
        !isfinite(p2.x) || !isfinite(p2.y) || !isfinite(p3.x) || !isfinite(p3.y)) {
        if (isfinite(p3.x) && isfinite(p3.y) && presupuesto_gasta(pr)) rec->linea(rec->u, p3);
        return;
    }
    // Solo en la curva entera: saltar una subcurva intermedia cambiaría la
    // dirección de la unión (trazo) o la fase del guion.
    if (nivel == 0 && banda && !curva_toca_banda(p0, p1, p2, p3, banda)) return;
    double dx = p3.x - p0.x, dy = p3.y - p0.y;
    double d1 = fabs((p1.x - p0.x) * dy - (p1.y - p0.y) * dx);
    double d2 = fabs((p2.x - p0.x) * dy - (p2.y - p0.y) * dx);
    double dd = d1 + d2;
    if (nivel >= APLANAR_NIVEL_MAX || dd * dd <= tol * tol * (dx * dx + dy * dy)) {
        if (presupuesto_gasta(pr)) rec->linea(rec->u, p3);
        return;
    }
    Punto p01 = {(p0.x + p1.x) * 0.5, (p0.y + p1.y) * 0.5};
    Punto p12 = {(p1.x + p2.x) * 0.5, (p1.y + p2.y) * 0.5};
    Punto p23 = {(p2.x + p3.x) * 0.5, (p2.y + p3.y) * 0.5};
    Punto p012 = {(p01.x + p12.x) * 0.5, (p01.y + p12.y) * 0.5};
    Punto p123 = {(p12.x + p23.x) * 0.5, (p12.y + p23.y) * 0.5};
    Punto pm = {(p012.x + p123.x) * 0.5, (p012.y + p123.y) * 0.5};
    aplanar_curva(rec, p0, p01, p012, pm, tol, nivel + 1, banda, pr);
    aplanar_curva(rec, pm, p123, p23, p3, tol, nivel + 1, banda, pr);
}

// Recorre la ruta transformada por m y avisa al receptor de cada segmento.
static void aplanar_ruta(const Ruta *r, Matriz m, double tol, const Receptor *rec,
                         const Banda *banda, Presupuesto *pr) {
    Punto actual = {0, 0}, inicio = {0, 0};
    int hay = 0;
    int k = 0;
    for (int i = 0; i < r->n; i++) {
        switch (r->cmd[i]) {
        case CMD_MOVER: {
            Punto q = matriz_aplica(m, ruta_punto(r, k++));
            rec->mover(rec->u, q);
            actual = q;
            inicio = q;
            hay = 1;
            break;
        }
        case CMD_LINEA: {
            Punto q = matriz_aplica(m, ruta_punto(r, k++));
            if (!hay) {
                rec->mover(rec->u, actual);
                inicio = actual;
                hay = 1;
            }
            rec->linea(rec->u, q);
            actual = q;
            break;
        }
        case CMD_CURVA: {
            Punto c1 = matriz_aplica(m, ruta_punto(r, k));
            Punto c2 = matriz_aplica(m, ruta_punto(r, k + 1));
            Punto q = matriz_aplica(m, ruta_punto(r, k + 2));
            k += 3;
            if (!hay) {
                rec->mover(rec->u, actual);
                inicio = actual;
                hay = 1;
            }
            aplanar_curva(rec, actual, c1, c2, q, tol, 0, banda, pr);
            actual = q;
            break;
        }
        case CMD_CERRAR:
            if (hay) rec->cerrar(rec->u);
            actual = inicio;
            break;
        }
    }
}

// El mismo recorrido, pero con el receptor concreto: cada segmento llama
// directamente a su función y el compilador puede alinearla. Se instancia para
// los dos receptores calientes (relleno y trazo); los fríos (guion y guion
// microscópico) siguen con la versión de punteros.
//
// ROTA(u) dice si el destino ya se truncó y MARCAR(u) lo marca cuando el
// aplanado se corta: el dibujo incompleto se descarta entero.
#define DEFINE_APLANAR(NOMBRE, TIPO, MOVER, LINEA, CERRAR, CURVA, ROTA, MARCAR)       \
    static void CURVA(TIPO *u, Punto p0, Punto p1, Punto p2, Punto p3, double tol,   \
                      int nivel, const Banda *banda, Presupuesto *pr) {               \
        if (presupuesto_cortado(pr)) return;                                          \
        if (!isfinite(p0.x) || !isfinite(p0.y) || !isfinite(p1.x) || !isfinite(p1.y) || \
            !isfinite(p2.x) || !isfinite(p2.y) || !isfinite(p3.x) || !isfinite(p3.y)) { \
            if (isfinite(p3.x) && isfinite(p3.y) && presupuesto_gasta(pr)) {          \
                LINEA(u, p3);                                                        \
                if (ROTA(u)) pr->rota = 1;                                            \
            }                                                                        \
            return;                                                                  \
        }                                                                            \
        if (nivel == 0 && banda && !curva_toca_banda(p0, p1, p2, p3, banda)) return;  \
        double dx = p3.x - p0.x, dy = p3.y - p0.y;                                    \
        double d1 = fabs((p1.x - p0.x) * dy - (p1.y - p0.y) * dx);                    \
        double d2 = fabs((p2.x - p0.x) * dy - (p2.y - p0.y) * dx);                    \
        double dd = d1 + d2;                                                         \
        if (nivel >= APLANAR_NIVEL_MAX || dd * dd <= tol * tol * (dx * dx + dy * dy)) { \
            if (presupuesto_gasta(pr)) {                                              \
                LINEA(u, p3);                                                        \
                if (ROTA(u)) pr->rota = 1;                                            \
            }                                                                        \
            return;                                                                  \
        }                                                                            \
        Punto p01 = {(p0.x + p1.x) * 0.5, (p0.y + p1.y) * 0.5};                       \
        Punto p12 = {(p1.x + p2.x) * 0.5, (p1.y + p2.y) * 0.5};                       \
        Punto p23 = {(p2.x + p3.x) * 0.5, (p2.y + p3.y) * 0.5};                       \
        Punto p012 = {(p01.x + p12.x) * 0.5, (p01.y + p12.y) * 0.5};                  \
        Punto p123 = {(p12.x + p23.x) * 0.5, (p12.y + p23.y) * 0.5};                  \
        Punto pm = {(p012.x + p123.x) * 0.5, (p012.y + p123.y) * 0.5};                \
        CURVA(u, p0, p01, p012, pm, tol, nivel + 1, banda, pr);                       \
        CURVA(u, pm, p123, p23, p3, tol, nivel + 1, banda, pr);                       \
    }                                                                                \
    static void NOMBRE(const Ruta *r, Matriz m, double tol, TIPO *u,                  \
                       const Banda *banda) {                                         \
        Presupuesto pr = {APLANAR_SEGMENTOS_TOPE, 0};                                \
        Punto actual = {0, 0}, inicio = {0, 0};                                       \
        int hay = 0;                                                                 \
        int k = 0;                                                                   \
        if (ROTA(u)) return;                                                          \
        for (int i = 0; i < r->n; i++) {                                              \
            switch (r->cmd[i]) {                                                     \
            case CMD_MOVER: {                                                        \
                Punto q = matriz_aplica(m, ruta_punto(r, k++));                       \
                MOVER(u, q);                                                         \
                actual = q;                                                          \
                inicio = q;                                                          \
                hay = 1;                                                             \
                break;                                                               \
            }                                                                        \
            case CMD_LINEA: {                                                        \
                Punto q = matriz_aplica(m, ruta_punto(r, k++));                       \
                if (!hay) {                                                          \
                    MOVER(u, actual);                                                \
                    inicio = actual;                                                 \
                    hay = 1;                                                         \
                }                                                                    \
                LINEA(u, q);                                                         \
                actual = q;                                                          \
                break;                                                               \
            }                                                                        \
            case CMD_CURVA: {                                                        \
                Punto c1 = matriz_aplica(m, ruta_punto(r, k));                        \
                Punto c2 = matriz_aplica(m, ruta_punto(r, k + 1));                    \
                Punto q = matriz_aplica(m, ruta_punto(r, k + 2));                     \
                k += 3;                                                              \
                if (!hay) {                                                          \
                    MOVER(u, actual);                                                \
                    inicio = actual;                                                 \
                    hay = 1;                                                         \
                }                                                                    \
                CURVA(u, actual, c1, c2, q, tol, 0, banda, &pr);                      \
                actual = q;                                                          \
                break;                                                               \
            }                                                                        \
            case CMD_CERRAR:                                                         \
                if (hay) CERRAR(u);                                                  \
                actual = inicio;                                                     \
                break;                                                               \
            }                                                                        \
        }                                                                            \
        if (pr.rota && !ROTA(u)) MARCAR(u);                                           \
    }

// ------------------------------------------------------------------ mezcla

static inline uint32_t color_a_8(Color c) {
    int r = (int)(c.r * 255.0f + 0.5f);
    int g = (int)(c.g * 255.0f + 0.5f);
    int b = (int)(c.b * 255.0f + 0.5f);
    int a = (int)(c.a * 255.0f + 0.5f);
    if (r < 0) r = 0;
    if (r > 255) r = 255;
    if (g < 0) g = 0;
    if (g > 255) g = 255;
    if (b < 0) b = 0;
    if (b > 255) b = 255;
    if (a < 0) a = 0;
    if (a > 255) a = 255;
    return (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16) | ((uint32_t)a << 24);
}

// x / 255 exacto para 0 <= x <= 255*255.
static inline int div255(int x) { return (x + 1 + (x >> 8)) >> 8; }

static void mezclar_u8_escalar(uint8_t *d, const uint8_t *a, int n, uint32_t s) {
    int sr = (int)(s & 255), sg = (int)((s >> 8) & 255);
    int sb = (int)((s >> 16) & 255), sa = (int)(s >> 24);
    for (int i = 0; i < n; i++) {
        int aa = a[i];
        int inv = 255 - aa;
        d[0] = (uint8_t)div255(sr * aa + d[0] * inv);
        d[1] = (uint8_t)div255(sg * aa + d[1] * inv);
        d[2] = (uint8_t)div255(sb * aa + d[2] * inv);
        d[3] = (uint8_t)div255(sa * aa + d[3] * inv);
        d += 4;
    }
}

#if RASTER_NEON
// Cuatro píxeles a la vez: la cobertura de cada píxel se replica a sus cuatro
// canales y se mezcla en 16 bits con la misma división exacta por 255.
static void mezclar_u8_neon(uint8_t *d, const uint8_t *a, int n, uint32_t s) {
    uint16x8_t col = vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(s)));
    uint16x8_t c255 = vdupq_n_u16(255);
    uint16x8_t c1 = vdupq_n_u16(1);
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        uint32_t c4 = (uint32_t)a[i] | ((uint32_t)a[i + 1] << 8) |
                      ((uint32_t)a[i + 2] << 16) | ((uint32_t)a[i + 3] << 24);
        uint8x8_t cv = vreinterpret_u8_u32(vdup_n_u32(c4));
        uint8x8x2_t z = vzip_u8(cv, cv);
        uint8x8x2_t zz = vzip_u8(z.val[0], z.val[0]);
        uint16x8_t alo = vmovl_u8(zz.val[0]);
        uint16x8_t ahi = vmovl_u8(zz.val[1]);
        uint16x8_t ilo = vsubq_u16(c255, alo);
        uint16x8_t ihi = vsubq_u16(c255, ahi);
        uint16x8_t dlo = vmovl_u8(vld1_u8(d));
        uint16x8_t dhi = vmovl_u8(vld1_u8(d + 8));
        uint16x8_t tlo = vaddq_u16(vmulq_u16(col, alo), vmulq_u16(dlo, ilo));
        uint16x8_t thi = vaddq_u16(vmulq_u16(col, ahi), vmulq_u16(dhi, ihi));
        tlo = vaddq_u16(tlo, vaddq_u16(c1, vshrq_n_u16(tlo, 8)));
        thi = vaddq_u16(thi, vaddq_u16(c1, vshrq_n_u16(thi, 8)));
        vst1_u8(d, vshrn_n_u16(tlo, 8));
        vst1_u8(d + 8, vshrn_n_u16(thi, 8));
        d += 16;
    }
    if (i < n) mezclar_u8_escalar(d, a + i, n - i, s);
}
#endif

#if !RASTER_NEON
// Color opaco: con cobertura plena no hay nada que mezclar (255*aa + d*(255-aa)
// con aa = 255 es el color), así que se escribe tal cual. Con NEON no se usa:
// mezclar_u8_opaco_neon hace el mismo trabajo.
static void mezclar_u8_opaco_escalar(uint8_t *d, const uint8_t *a, int n, uint32_t s) {
    int sr = (int)(s & 255), sg = (int)((s >> 8) & 255), sb = (int)((s >> 16) & 255);
    for (int i = 0; i < n; i++) {
        int aa = a[i];
        if (aa == 255) {
            d[0] = (uint8_t)sr;
            d[1] = (uint8_t)sg;
            d[2] = (uint8_t)sb;
            d[3] = 255;
        } else {
            int inv = 255 - aa;
            d[0] = (uint8_t)div255(sr * aa + d[0] * inv);
            d[1] = (uint8_t)div255(sg * aa + d[1] * inv);
            d[2] = (uint8_t)div255(sb * aa + d[2] * inv);
            d[3] = (uint8_t)div255(255 * aa + d[3] * inv);
        }
        d += 4;
    }
}
#endif

#if RASTER_NEON
// Cuatro píxeles: si los cuatro son plenos, un almacén vectorial escribe el
// color; si no, se mezcla como siempre.
static void mezclar_u8_opaco_neon(uint8_t *d, const uint8_t *a, int n, uint32_t s) {
    const uint32x4_t col = vdupq_n_u32(s);
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        if (a[i] == 255 && a[i + 1] == 255 && a[i + 2] == 255 && a[i + 3] == 255)
            vst1q_u8(d, vreinterpretq_u8_u32(col));
        else
            mezclar_u8_neon(d, a, 4, s);
        d += 16;
        a += 4;
    }
    if (i < n) mezclar_u8_escalar(d, a, n - i, s);
}
#endif

static void mezclar_u8(uint8_t *d, const uint8_t *a, int n, uint32_t s) {
    if ((s >> 24) == 255) {
#if RASTER_NEON
        mezclar_u8_opaco_neon(d, a, n, s);
#else
        mezclar_u8_opaco_escalar(d, a, n, s);
#endif
        return;
    }
#if RASTER_NEON
    mezclar_u8_neon(d, a, n, s);
#else
    mezclar_u8_escalar(d, a, n, s);
#endif
}

// Escribe el mismo color RGBA en n píxeles seguidos.
static void llenar_u8(uint8_t *d, int n, uint32_t s) {
#if RASTER_NEON
    uint32x4_t col = vdupq_n_u32(s);
    int i = 0;
    for (; i + 4 <= n; i += 4) vst1q_u8(d + 4 * i, vreinterpretq_u8_u32(col));
    for (; i < n; i++) memcpy(d + 4 * i, &s, 4);
#else
    for (int i = 0; i < n; i++) memcpy(d + 4 * i, &s, 4);
#endif
}

static void mezclar_f32(float *d, const uint8_t *a, int n, Color c) {
    for (int i = 0; i < n; i++) {
        float aa = (float)a[i] * (1.0f / 255.0f);
        float inv = 1.0f - aa;
        d[0] = c.r * aa + d[0] * inv;
        d[1] = c.g * aa + d[1] * inv;
        d[2] = c.b * aa + d[2] * inv;
        d[3] = c.a * aa + d[3] * inv;
        d += 4;
    }
}

// ------------------------------------------------------------------ relleno

typedef struct {
    double x0;      // x en y0
    double dxdy;    // pendiente dx/dy
    int32_t y0, y1; // extremos en 16.16, y0 <= y1
    int32_t fila;   // primera fila activa
    int8_t dir;     // +1 si el segmento original baja, -1 si sube
} Arista;

typedef struct {
    int64_t xa, xb;  // x en el borde superior e inferior de la fila, 16.16
    int32_t ya, yb;  // extensión vertical dentro de la fila, 16.16
    int8_t dir;
} Cruce;

// Búferes de trabajo del relleno que se conservan entre rellenos: un fractal o
// una malla hacen millones de rellenos diminutos y no deben reservar y liberar
// cada vez. Vive en el pintor, que no se comparte entre hilos (cada banda usa
// el suyo), así que no hace falta ningún candado.
typedef struct {
    Arista *aristas;
    int cap_aristas;
    int *cabeza;
    int cap_cabeza;
    int *siguiente;
    int cap_siguiente;
    int *activos;
    int cap_activos;
    Cruce *cruces;
    int cap_cruces;
    int64_t *dif;  // área acumulada por columna
    int cap_dif;
    int64_t *dif_neg;  // área de devanado negativo, separada de la positiva
    int cap_dif_neg;
} MemoriaRelleno;

// ------------------------------------------------------------------ pintor

struct Pintor {
    Lienzo *lienzo;
    Matriz m;
    Rect clip;
    int hay_clip;
    struct { Rect r; int hay; } *pila_clip;
    int n_clip, cap_clip;
    const uint8_t *mascara;
    int paso_mascara;
    Color relleno, trazo;
    float opacidad;
    double grosor;
    TipoUnion union_;
    double limite;
    TipoExtremo extremo;
    double *guion;
    int n_guion;
    double fase;
    MemoriaRelleno memoria;  // búferes reutilizables del relleno
};

typedef struct {
    int64_t *dif;      // área acumulada (par-impar: solo los tramos de paridad impar)
    int64_t *dif_neg;  // área de devanado negativo (no nula); NULL si no se usa
    int lim;
    int min, max;
} Acumulador;

typedef struct {
    Lienzo *lienzo;
    Color color;
    uint32_t srgb;
    float opacidad;
    const uint8_t *mascara;
    int paso_mascara;
    int banda0, banda1;
    MemoriaRelleno *memoria;
    int n_aristas;
    int truncado;  // se llegó al tope de aristas o falló una reserva
} Relleno;

// Crece un búfer tipado de la memoria del pintor.
#define DEFINE_CRECE(NOMBRE, CAMPO, CAPACIDAD, TIPO)                              \
    static int NOMBRE(MemoriaRelleno *m, int necesario) {                         \
        if (m->CAPACIDAD >= necesario) return 1;                                  \
        int cap = m->CAPACIDAD ? m->CAPACIDAD : 64;                               \
        while (cap < necesario) {                                                \
            if (cap > INT_MAX / 2) {                                              \
                cap = necesario;                                                 \
                break;                                                           \
            }                                                                    \
            cap *= 2;                                                            \
        }                                                                        \
        if ((size_t)cap > SIZE_MAX / sizeof(TIPO)) return 0;                      \
        TIPO *q = a_realloc(m->CAMPO, (size_t)cap * sizeof(TIPO));                \
        if (!q) return 0;                                                        \
        m->CAMPO = q;                                                            \
        m->CAPACIDAD = cap;                                                      \
        return 1;                                                                \
    }

DEFINE_CRECE(crece_aristas, aristas, cap_aristas, Arista)
DEFINE_CRECE(crece_activos, activos, cap_activos, int)
DEFINE_CRECE(crece_cruces, cruces, cap_cruces, Cruce)
DEFINE_CRECE(crece_cabeza, cabeza, cap_cabeza, int)
DEFINE_CRECE(crece_siguiente, siguiente, cap_siguiente, int)

#undef DEFINE_CRECE

// dif (y dif_neg) guardan diferencias y se leen con suma acumulada: las
// columnas que nadie escribe entre dos tramos también se leen, así que al
// crecer la parte nueva tiene que quedar a cero.
static int crece_dif_buf(int64_t **datos, int *capacidad, int necesario) {
    if (*capacidad >= necesario) return 1;
    int cap = *capacidad ? *capacidad : 64;
    while (cap < necesario) {
        if (cap > INT_MAX / 2) {
            cap = necesario;
            break;
        }
        cap *= 2;
    }
    if ((size_t)cap > SIZE_MAX / sizeof(int64_t)) return 0;
    int64_t *q = a_realloc(*datos, (size_t)cap * sizeof(int64_t));
    if (!q) return 0;
    memset(q + *capacidad, 0, (size_t)(cap - *capacidad) * sizeof(int64_t));
    *datos = q;
    *capacidad = cap;
    return 1;
}

static int crece_dif(MemoriaRelleno *m, int necesario, int con_negativo) {
    if (!crece_dif_buf(&m->dif, &m->cap_dif, necesario)) return 0;
    if (con_negativo && !crece_dif_buf(&m->dif_neg, &m->cap_dif_neg, necesario)) return 0;
    return 1;
}

// Añade una arista en espacio de dispositivo. El recorte de y no depende de la
// banda (las bandas contiguas calculan exactamente lo mismo en cada fila).
static void arista_anade(Relleno *rz, double x0, double y0, double x1, double y1) {
    if (!isfinite(x0) || !isfinite(y0) || !isfinite(x1) || !isfinite(y1)) return;
    if (y0 == y1) return;  // horizontal: no cambia el devanado
    int dir = 1;
    if (y0 > y1) {
        double t = x0;
        x0 = x1;
        x1 = t;
        t = y0;
        y0 = y1;
        y1 = t;
        dir = -1;
    }
    double pendiente = (x1 - x0) / (y1 - y0);
    // Se recorta y al rango representable en 16.16 (16384 px), ajustando x para
    // seguir sobre la misma recta: así el resultado no depende de la banda.
    const double tope = (double)(Y_TOPE / UNO);
    if (y0 < -tope) {
        x0 += (-tope - y0) * pendiente;
        y0 = -tope;
    }
    if (y1 > tope) {
        x1 += (tope - y1) * pendiente;
        y1 = tope;
    }
    if (y1 <= y0) return;
    if (y1 <= (double)rz->banda0 || y0 >= (double)rz->banda1) return;
    if (rz->n_aristas >= ARISTAS_TOPE || !crece_aristas(rz->memoria, rz->n_aristas + 1)) {
        rz->truncado = 1;
        return;
    }
    Arista *a = &rz->memoria->aristas[rz->n_aristas++];
    a->x0 = x0;
    a->dxdy = pendiente;
    a->y0 = (int32_t)llround(y0 * (double)UNO);
    a->y1 = (int32_t)llround(y1 * (double)UNO);
    a->dir = (int8_t)dir;
    int fila = (int)floor(y0);
    if (fila < rz->banda0) fila = rz->banda0;
    if (fila > rz->banda1 - 1) fila = rz->banda1 - 1;
    a->fila = fila;
}

typedef struct {
    Relleno *rz;
    Punto actual, inicio;
    int hay;
} ReceptorRelleno;

static void rr_cerrar(void *u);

static void rr_mover(void *u, Punto p) {
    ReceptorRelleno *x = u;
    if (x->hay) rr_cerrar(u);  // el relleno cierra implícitamente el subcamino anterior
    x->actual = p;
    x->inicio = p;
    x->hay = 1;
}

static void rr_linea(void *u, Punto p) {
    ReceptorRelleno *x = u;
    if (!x->hay) {
        x->inicio = x->actual;
        x->hay = 1;
    }
    arista_anade(x->rz, x->actual.x, x->actual.y, p.x, p.y);
    x->actual = p;
}

static void rr_cerrar(void *u) {
    ReceptorRelleno *x = u;
    if (x->hay) arista_anade(x->rz, x->actual.x, x->actual.y, x->inicio.x, x->inicio.y);
    x->actual = x->inicio;
}

static int rr_rota(ReceptorRelleno *x) { return x->rz->truncado; }
static void rr_marca(ReceptorRelleno *x) { x->rz->truncado = 1; }

DEFINE_APLANAR(aplanar_ruta_relleno, ReceptorRelleno, rr_mover, rr_linea, rr_cerrar,
               aplanar_curva_relleno, rr_rota, rr_marca)

// Añade al acumulador el área de la arista en todas las columnas. `negativo`
// elige el acumulador del devanado negativo (solo se usa con la regla no nula).
static void ac_rango(Acumulador *ac, int a, int b, int64_t v, int negativo) {
    if (v == 0 || a > b) return;
    if (a < 0) a = 0;
    if (b > ac->lim - 1) b = ac->lim - 1;
    if (a > b) return;
    int64_t *dif = negativo ? ac->dif_neg : ac->dif;
    dif[a] += v;
    dif[b + 1] -= v;
    if (a < ac->min) ac->min = a;
    if (b > ac->max) ac->max = b;
}

static void acumular_tramo(Acumulador *ac, int64_t xa, int64_t xb, int64_t ya, int64_t yb,
                           int signo, int negativo) {
    int64_t dy = yb - ya;
    if (dy <= 0) return;
    int64_t lo = xa < xb ? xa : xb;
    int64_t hi = xa < xb ? xb : xa;
    int c0 = (int)piso_div(lo, UNO);
    int c1 = (int)piso_div(hi, UNO);
    if (c0 > 0) ac_rango(ac, 0, c0 - 1, (int64_t)signo * dy * UNO, negativo);
    int p0 = c0 > 0 ? c0 : 0;
    int p1 = c1 < ac->lim - 1 ? c1 : ac->lim - 1;
    for (int c = p0; c <= p1; c++) {
        int64_t v = area_columna(xa, xb, ya, yb, (int64_t)c * UNO);
        if (v) ac_rango(ac, c, c, (int64_t)signo * v, negativo);
    }
}

// Cobertura (0..255) de un área en 16.16 al cuadrado.
static inline int cobertura_area(int64_t v) {
    if (v < 0) v = 0;
    if (v > UNO2) v = UNO2;
    int a = (int)(v >> 24);
    return a > 255 ? 255 : a;
}

// No nula: une las áreas de devanado positivo y negativo como dos manchas,
// a + b - a*b, cada una acotada a un píxel. (a>>16)*(b>>16) cabe en int64.
static inline int cobertura_no_nula(int64_t pos, int64_t neg) {
    if (pos < 0) pos = 0;
    if (neg < 0) neg = 0;
    if (pos > UNO2) pos = UNO2;
    if (neg > UNO2) neg = UNO2;
    int64_t cruce = (pos >> 16) * (neg >> 16);
    int a = (int)((pos + neg - cruce) >> 24);
    return a > 255 ? 255 : a;
}

static int cmp_cruce(const void *pa, const void *pb) {
    const Cruce *a = pa, *b = pb;
    int64_t ka = a->xa + a->xb, kb = b->xa + b->xb;
    if (ka < kb) return -1;
    if (ka > kb) return 1;
    if (a->dir < b->dir) return -1;
    return a->dir > b->dir ? 1 : 0;
}

// Ordena por clave insertando: entre filas la lista llega casi ordenada.
static void ordena_cruces(Cruce *c, int n) {
    for (int i = 1; i < n; i++) {
        Cruce t = c[i];
        int64_t clave = t.xa + t.xb;
        int j = i - 1;
        while (j >= 0 && c[j].xa + c[j].xb > clave) {
            c[j + 1] = c[j];
            j--;
        }
        c[j + 1] = t;
    }
}

// Prepara los cruces de la fila y los ordena por x.
static void prepara_cruces(Relleno *rz, int n_act, int64_t ytop, int64_t ybot) {
    for (int i = 0; i < n_act; i++) {
        const Arista *a = &rz->memoria->aristas[rz->memoria->activos[i]];
        int64_t ya = a->y0 > ytop ? a->y0 : ytop;
        int64_t yb = a->y1 < ybot ? a->y1 : ybot;
        double xa = a->x0 + a->dxdy * ((double)(ya - a->y0) / (double)UNO);
        double xb = a->x0 + a->dxdy * ((double)(yb - a->y0) / (double)UNO);
        Cruce *c = &rz->memoria->cruces[i];
        c->xa = x_a_fijo(xa);
        c->xb = x_a_fijo(xb);
        c->ya = (int32_t)(ya - ytop);
        c->yb = (int32_t)(yb - ytop);
        c->dir = a->dir;
    }
    if (n_act > 512) qsort(rz->memoria->cruces, (size_t)n_act, sizeof(Cruce), cmp_cruce);
    else ordena_cruces(rz->memoria->cruces, n_act);
}

// Mezcla una racha de coberturas consecutivas en el lienzo.
static void mezcla_racha(Lienzo *l, int fila, int x0, const uint8_t *alfas, int n,
                         uint32_t srgb, Color color) {
    if (l->formato == LIENZO_U8) {
        uint8_t *d = (uint8_t *)l->datos + (size_t)fila * (size_t)l->paso + (size_t)x0 * 4;
        mezclar_u8(d, alfas, n, srgb);
    } else {
        float *d = (float *)l->datos + (size_t)fila * (size_t)(l->paso / 4) + (size_t)x0 * 4;
        mezclar_f32(d, alfas, n, color);
    }
}

static void aplicar_fila(Relleno *rz, ReglaRelleno regla, int fila, int c0, int c1,
                         Acumulador *ac) {
    int64_t run = 0, run_neg = 0;
    uint8_t alfas[256];
    int racha0 = 0, nr = 0;
    // El recorrido llega hasta ac->max, no solo hasta la columna recortada, y
    // deja a cero cada diferencia que lee: los búferes se reutilizan entre
    // rellenos y así no hace falta un memset aparte.
    for (int c = ac->min; c <= ac->max; c++) {
        run += ac->dif[c];
        ac->dif[c] = 0;
        if (ac->dif_neg) {
            run_neg += ac->dif_neg[c];
            ac->dif_neg[c] = 0;
        }
        int alfa = 0;
        if (c >= c0 && c <= c1) {
            alfa = regla == REGLA_NO_NULA ? cobertura_no_nula(run, run_neg)
                                          : cobertura_area(run);
            if (alfa) {
                alfa = (int)((float)alfa * rz->opacidad + 0.5f);
                if (alfa > 255) alfa = 255;
                if (alfa && rz->mascara)
                    alfa = div255(alfa * rz->mascara[(size_t)fila * (size_t)rz->paso_mascara + c]);
            }
        }
        if (alfa == 0) {
            if (nr) {
                mezcla_racha(rz->lienzo, fila, racha0, alfas, nr, rz->srgb, rz->color);
                nr = 0;
            }
            continue;
        }
        if (nr == 0) racha0 = c;
        alfas[nr++] = (uint8_t)alfa;
        if (nr == 256) {
            mezcla_racha(rz->lienzo, fila, racha0, alfas, nr, rz->srgb, rz->color);
            nr = 0;
        }
    }
    ac->dif[ac->max + 1] = 0;
    if (ac->dif_neg) ac->dif_neg[ac->max + 1] = 0;
    if (nr) mezcla_racha(rz->lienzo, fila, racha0, alfas, nr, rz->srgb, rz->color);
}

static void barre_fila(Relleno *rz, ReglaRelleno regla, int fila, int c0, int c1, int n_act,
                       int64_t ytop) {
    // No nula: se separan los tramos de devanado positivo y negativo. Par-impar:
    // solo cuentan los tramos de paridad impar, todos con signo positivo.
    Acumulador ac = {rz->memoria->dif,
                     regla == REGLA_NO_NULA ? rz->memoria->dif_neg : NULL,
                     rz->lienzo->ancho, rz->lienzo->ancho, -1};
    int w = 0;
    for (int i = 0; i + 1 < n_act; i++) {
        w += rz->memoria->cruces[i].dir;
        int dentro = regla == REGLA_NO_NULA ? (w != 0) : ((w & 1) != 0);
        if (!dentro) continue;
        const Cruce *iz = &rz->memoria->cruces[i];
        const Cruce *de = &rz->memoria->cruces[i + 1];
        int negativo = regla == REGLA_NO_NULA && w < 0;
        acumular_tramo(&ac, iz->xa, iz->xb, ytop + iz->ya, ytop + iz->yb, -1, negativo);
        acumular_tramo(&ac, de->xa, de->xb, ytop + de->ya, ytop + de->yb, 1, negativo);
    }
    if (ac.max < ac.min) return;
    aplicar_fila(rz, regla, fila, c0, c1, &ac);
}

// Rellena una caja entera de un color (atajo para rectángulos alineados).
static void pinta_caja(Relleno *rz, int rx0, int ry0, int rx1, int ry1, int c0, int c1, int r0,
                      int r1) {
    int x0 = rx0 > c0 ? rx0 : c0;
    int x1 = (rx1 - 1) < c1 ? (rx1 - 1) : c1;
    int yy0 = ry0 > r0 ? ry0 : r0;
    int yy1 = ry1 < r1 ? ry1 : r1;
    if (x0 > x1 || yy0 >= yy1) return;
    int cov = (int)(255.0f * rz->opacidad + 0.5f);
    if (cov <= 0) return;
    if (cov > 255) cov = 255;
    // Cobertura plena y color opaco: no hay nada que mezclar, se escribe el
    // color directamente.
    int opaco = cov == 255 && (rz->srgb >> 24) == 255;
    uint8_t alfas[64];
    for (int i = 0; i < 64; i++) alfas[i] = (uint8_t)cov;
    for (int y = yy0; y < yy1; y++) {
        for (int x = x0; x <= x1;) {
            int n = x1 - x + 1;
            if (n > 64) n = 64;
            if (rz->lienzo->formato == LIENZO_U8) {
                uint8_t *d = (uint8_t *)rz->lienzo->datos + (size_t)y * (size_t)rz->lienzo->paso +
                             (size_t)x * 4;
                if (opaco) llenar_u8(d, n, rz->srgb);
                else mezclar_u8(d, alfas, n, rz->srgb);
            } else {
                float *d = (float *)rz->lienzo->datos +
                           (size_t)y * (size_t)(rz->lienzo->paso / 4) + (size_t)x * 4;
                mezclar_f32(d, alfas, n, rz->color);
            }
            x += n;
        }
    }
}

// Si la ruta es un rectángulo alineado con los píxeles, da sus bordes enteros.
static int rect_alineado(const Ruta *r, Matriz m, int ancho, int alto, int *rx0, int *ry0,
                        int *rx1, int *ry1) {
    if (r->n != 5) return 0;
    if (r->cmd[0] != CMD_MOVER || r->cmd[1] != CMD_LINEA || r->cmd[2] != CMD_LINEA ||
        r->cmd[3] != CMD_LINEA || r->cmd[4] != CMD_CERRAR)
        return 0;
    Punto q[4];
    for (int i = 0; i < 4; i++) q[i] = matriz_aplica(m, ruta_punto(r, i));
    double x0 = q[0].x, y0 = q[0].y, x1 = q[0].x, y1 = q[0].y;
    double area2 = 0;  // suma con signo de x_i*y_{i+1} - y_i*x_{i+1}
    for (int i = 0; i < 4; i++) {
        if (q[i].x != floor(q[i].x) || q[i].y != floor(q[i].y)) return 0;
        Punto s = q[(i + 1) & 3];
        if (q[i].x != s.x && q[i].y != s.y) return 0;
        // Cuatro esquinas distintas: un punto repetido no forma un rectángulo
        // aunque sus lados sigan siendo horizontales y verticales.
        for (int j = 0; j < i; j++)
            if (q[i].x == q[j].x && q[i].y == q[j].y) return 0;
        area2 += q[i].x * s.y - q[i].y * s.x;
        if (q[i].x < x0) x0 = q[i].x;
        if (q[i].y < y0) y0 = q[i].y;
        if (q[i].x > x1) x1 = q[i].x;
        if (q[i].y > y1) y1 = q[i].y;
    }
    if (x1 <= x0 || y1 <= y0) return 0;
    // El área con signo tiene que ser la del rectángulo (el doble de su área):
    // un camino degenerado puede tener la misma caja y no ser el rectángulo.
    if (fabs(area2) != 2.0 * (x1 - x0) * (y1 - y0)) return 0;
    if (x0 < -2 || y0 < -2 || x1 > ancho + 2 || y1 > alto + 2) return 0;
    *rx0 = (int)x0;
    *ry0 = (int)y0;
    *rx1 = (int)x1;
    *ry1 = (int)y1;
    return 1;
}

// Rasteriza la ruta (transformada por m) en las filas [y0, y1) del lienzo.
static void rellenar_banda(Pintor *p, const Ruta *r, ReglaRelleno regla, int y0, int y1,
                           Matriz m, Color color, float alfa_extra) {
    Lienzo *l = p->lienzo;
    // ruta_rota es la marca de truncamiento del camino (tope de puntos o falta
    // de memoria): no se pinta a medias.
    if (!l || !r || r->n == 0 || r->rota || rect_vacio_p(r->caja)) return;
    double cx0 = 0, cy0 = 0, cx1 = (double)l->ancho, cy1 = (double)l->alto;
    if (p->hay_clip) {
        if (p->clip.x0 > cx0) cx0 = p->clip.x0;
        if (p->clip.y0 > cy0) cy0 = p->clip.y0;
        if (p->clip.x1 < cx1) cx1 = p->clip.x1;
        if (p->clip.y1 < cy1) cy1 = p->clip.y1;
    }
    if (cx1 <= cx0 || cy1 <= cy0) return;
    Rect caja = rect_vacio();
    {
        Punto e[4] = {
            matriz_aplica(m, (Punto){r->caja.x0, r->caja.y0}),
            matriz_aplica(m, (Punto){r->caja.x1, r->caja.y0}),
            matriz_aplica(m, (Punto){r->caja.x0, r->caja.y1}),
            matriz_aplica(m, (Punto){r->caja.x1, r->caja.y1}),
        };
        for (int i = 0; i < 4; i++)
            caja = rect_union(caja, (Rect){e[i].x, e[i].y, e[i].x, e[i].y});
    }
    // Se acota en doble antes de convertir a int: la caja puede venir de una
    // matriz con valores enormes y el cast de un doble fuera de rango es
    // indefinido.
    double bx0 = caja.x0 > cx0 ? caja.x0 : cx0;
    double bx1 = caja.x1 < cx1 ? caja.x1 : cx1;
    double by0 = caja.y0 > cy0 ? caja.y0 : cy0;
    double by1 = caja.y1 < cy1 ? caja.y1 : cy1;
    if (bx0 < 0) bx0 = 0;
    if (bx1 > (double)l->ancho) bx1 = (double)l->ancho;
    if (by0 < (double)y0) by0 = (double)y0;
    if (by1 > (double)y1) by1 = (double)y1;
    if (by0 < 0) by0 = 0;
    if (by1 > (double)l->alto) by1 = (double)l->alto;
    if (!(bx0 < bx1) || !(by0 < by1)) return;  // vacío, NaN o invertido
    int r0 = (int)floor(by0);
    int r1 = (int)ceil(by1);
    int c0 = (int)floor(bx0);
    int c1 = (int)ceil(bx1) - 1;
    if (c0 > c1) return;

    Relleno rz;
    memset(&rz, 0, sizeof rz);
    rz.lienzo = l;
    rz.color = color;
    rz.srgb = color_a_8(color);
    rz.opacidad = p->opacidad * alfa_extra;
    rz.mascara = p->mascara;
    rz.paso_mascara = p->paso_mascara;
    rz.banda0 = r0;
    rz.banda1 = r1;
    rz.memoria = &p->memoria;
    if (rz.opacidad <= 0.0f) return;

    int rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0;
    if (!rz.mascara && rect_alineado(r, m, l->ancho, l->alto, &rx0, &ry0, &rx1, &ry1)) {
        pinta_caja(&rz, rx0, ry0, rx1, ry1, c0, c1, r0, r1);
        return;
    }

    ReceptorRelleno rr = {&rz, {0, 0}, {0, 0}, 0};
    Banda banda = {(double)r0, (double)r1, 0.0};
    aplanar_ruta_relleno(r, m, 0.2, &rr, &banda);
    if (rr.hay) rr_cerrar(&rr);
    if (rz.truncado || rz.n_aristas == 0) return;

    int filas = r1 - r0;
    if (!crece_cabeza(rz.memoria, filas) || !crece_siguiente(rz.memoria, rz.n_aristas) ||
        !crece_dif(rz.memoria, l->ancho + 1, regla == REGLA_NO_NULA))
        return;
    for (int i = 0; i < filas; i++) rz.memoria->cabeza[i] = -1;
    for (int i = 0; i < rz.n_aristas; i++) {
        int f = rz.memoria->aristas[i].fila - r0;
        rz.memoria->siguiente[i] = rz.memoria->cabeza[f];
        rz.memoria->cabeza[f] = i;
    }

    int n_act = 0;
    for (int fila = r0; fila < r1; fila++) {
        int64_t ytop = (int64_t)fila * UNO;
        int64_t ybot = ytop + UNO;
        int k = 0;
        for (int i = 0; i < n_act; i++) {
            if (rz.memoria->aristas[rz.memoria->activos[i]].y1 > ytop)
                rz.memoria->activos[k++] = rz.memoria->activos[i];
        }
        n_act = k;
        for (int i = rz.memoria->cabeza[fila - r0]; i >= 0; i = rz.memoria->siguiente[i]) {
            if (!crece_activos(rz.memoria, n_act + 1)) break;
            rz.memoria->activos[n_act++] = i;
        }
        if (n_act == 0) continue;
        if (!crece_activos(rz.memoria, n_act) || !crece_cruces(rz.memoria, n_act)) continue;
        prepara_cruces(&rz, n_act, ytop, ybot);
        barre_fila(&rz, regla, fila, c0, c1, n_act, ytop);
    }
}

// ------------------------------------------------------------------ trazo

typedef struct {
    Ruta *contorno;
    double mitad;
    double limite;
    TipoUnion union_;
    TipoExtremo extremo;
    Punto inicio, actual;
    Punto dir_ant, dir_ini;
    int hay_dir;
    int en_curso;
} Trazador;

static inline Punto pto(double x, double y) { return (Punto){x, y}; }
static inline Punto pto_suma(Punto a, Punto b) { return pto(a.x + b.x, a.y + b.y); }
static inline Punto pto_escala(Punto a, double k) { return pto(a.x * k, a.y * k); }
static inline Punto pto_perp(Punto a) { return pto(-a.y, a.x); }
static inline double pto_punto(Punto a, Punto b) { return a.x * b.x + a.y * b.y; }
static inline double pto_cruz(Punto a, Punto b) { return a.x * b.y - a.y * b.x; }
static inline double pto_largo(Punto a) { return hypot(a.x, a.y); }

// Abanico de arco cerrado: centro, puntos del arco y vuelta al centro.
static void tz_arco(Trazador *t, Punto centro, Punto desde, double radio, double barrido) {
    if (radio <= 0 || barrido == 0) return;
    double a0 = atan2(desde.y - centro.y, desde.x - centro.x);
    double paso = 2.0 * acos(1.0 - 0.1 / radio);
    if (!(paso > 0.01)) paso = 0.01;
    if (paso > 0.5) paso = 0.5;
    int k = (int)ceil(fabs(barrido) / paso);
    if (k < 1) k = 1;
    if (k > 512) k = 512;
    ruta_mover(t->contorno, centro.x, centro.y);
    for (int j = 0; j <= k; j++) {
        double a = a0 + barrido * (double)j / (double)k;
        ruta_linea(t->contorno, centro.x + radio * cos(a), centro.y + radio * sin(a));
    }
    ruta_cerrar(t->contorno);
}

static void tz_bisel(Trazador *t, Punto p, Punto o0, Punto o1) {
    ruta_mover(t->contorno, p.x, p.y);
    ruta_linea(t->contorno, o0.x, o0.y);
    ruta_linea(t->contorno, o1.x, o1.y);
    ruta_cerrar(t->contorno);
}

static void tz_union(Trazador *t, Punto p, Punto d1) {
    if (!t->hay_dir) {
        t->dir_ini = d1;
        return;
    }
    Punto d0 = t->dir_ant;
    double dot = pto_punto(d0, d1);
    double cruz = pto_cruz(d0, d1);
    double h = t->mitad;
    if (dot > 1.0 - 1e-12) return;  // recto
    Punto n0 = pto_perp(d0), n1 = pto_perp(d1);
    if (dot < -1.0 + 1e-6) {
        // giro de 180°: media vuelta alrededor del vértice
        if (t->union_ == UNION_REDONDA) {
            tz_arco(t, p, pto_suma(p, pto_escala(n0, h)), h, PI);
            tz_arco(t, p, pto_suma(p, pto_escala(n0, -h)), h, PI);
        } else {
            Punto o0 = pto_suma(p, pto_escala(n0, h));
            Punto o1 = pto_suma(p, pto_escala(n0, -h));
            Punto e0 = pto_suma(o0, pto_escala(d0, h));
            Punto e1 = pto_suma(o1, pto_escala(d0, h));
            ruta_mover(t->contorno, p.x, p.y);
            ruta_linea(t->contorno, o0.x, o0.y);
            ruta_linea(t->contorno, e0.x, e0.y);
            ruta_linea(t->contorno, e1.x, e1.y);
            ruta_linea(t->contorno, o1.x, o1.y);
            ruta_cerrar(t->contorno);
        }
        return;
    }
    double lado = cruz > 0 ? -1.0 : 1.0;
    Punto o0 = pto_suma(p, pto_escala(n0, lado * h));
    Punto o1 = pto_suma(p, pto_escala(n1, lado * h));
    switch (t->union_) {
    case UNION_BISEL:
        tz_bisel(t, p, o0, o1);
        break;
    case UNION_MITER: {
        double razon = sqrt(2.0 / (1.0 + dot));
        if (razon > t->limite) {
            tz_bisel(t, p, o0, o1);
        } else {
            Punto m = pto(p.x + lado * h * (n0.x + n1.x) / (1.0 + dot),
                          p.y + lado * h * (n0.y + n1.y) / (1.0 + dot));
            ruta_mover(t->contorno, p.x, p.y);
            ruta_linea(t->contorno, o0.x, o0.y);
            ruta_linea(t->contorno, m.x, m.y);
            ruta_linea(t->contorno, o1.x, o1.y);
            ruta_cerrar(t->contorno);
        }
        break;
    }
    case UNION_REDONDA: {
        double barrido = cruz > 0 ? acos(dot) : -acos(dot);
        tz_arco(t, p, o0, h, barrido);
        break;
    }
    }
}

static void tz_cuadro(Trazador *t, Punto a, Punto b, Punto d) {
    Punto n = pto_perp(d);
    double h = t->mitad;
    Punto p0 = pto_suma(a, pto_escala(n, h));
    Punto p1 = pto_suma(b, pto_escala(n, h));
    Punto p2 = pto_suma(b, pto_escala(n, -h));
    Punto p3 = pto_suma(a, pto_escala(n, -h));
    ruta_mover(t->contorno, p0.x, p0.y);
    ruta_linea(t->contorno, p1.x, p1.y);
    ruta_linea(t->contorno, p2.x, p2.y);
    ruta_linea(t->contorno, p3.x, p3.y);
    ruta_cerrar(t->contorno);
}

static void tz_extremo(Trazador *t, Punto p, Punto d) {
    double h = t->mitad;
    if (h <= 0) return;
    Punto n = pto_perp(d);
    switch (t->extremo) {
    case EXTREMO_RECTO:
        break;
    case EXTREMO_CUADRADO: {
        Punto p0 = pto_suma(pto_suma(p, pto_escala(n, h)), pto_escala(d, h));
        Punto p1 = pto_suma(pto_suma(p, pto_escala(n, -h)), pto_escala(d, h));
        Punto p2 = pto_suma(p, pto_escala(n, -h));
        Punto p3 = pto_suma(p, pto_escala(n, h));
        ruta_mover(t->contorno, p0.x, p0.y);
        ruta_linea(t->contorno, p1.x, p1.y);
        ruta_linea(t->contorno, p2.x, p2.y);
        ruta_linea(t->contorno, p3.x, p3.y);
        ruta_cerrar(t->contorno);
        break;
    }
    case EXTREMO_REDONDO: {
        Punto desde = pto_suma(p, pto_escala(n, h));
        double a0 = atan2(desde.y - p.y, desde.x - p.x);
        double barrido = PI;
        if (cos(a0 + barrido / 2) * d.x + sin(a0 + barrido / 2) * d.y < 0) barrido = -PI;
        tz_arco(t, p, desde, h, barrido);
        break;
    }
    }
}

static void tz_punto(Trazador *t, Punto p) {
    double h = t->mitad;
    if (h <= 0) return;
    if (t->extremo == EXTREMO_REDONDO) {
        tz_arco(t, p, pto(p.x + h, p.y), h, 2 * PI);
    } else if (t->extremo == EXTREMO_CUADRADO) {
        ruta_rect(t->contorno, p.x - h, p.y - h, 2 * h, 2 * h);
    }
}

static void tz_empieza(Trazador *t, Punto p) {
    t->inicio = p;
    t->actual = p;
    t->hay_dir = 0;
    t->en_curso = 1;
}

static void tz_linea(Trazador *t, Punto p) {
    Punto a = t->actual;
    Punto delta = pto(p.x - a.x, p.y - a.y);
    double l = pto_largo(delta);
    if (l < 1e-12) return;
    Punto d = pto_escala(delta, 1.0 / l);
    tz_union(t, a, d);
    tz_cuadro(t, a, p, d);
    t->dir_ant = d;
    t->hay_dir = 1;
    t->actual = p;
}

static void tz_cierra(Trazador *t) {
    if (!t->en_curso) return;
    if (t->hay_dir) {
        if (t->actual.x != t->inicio.x || t->actual.y != t->inicio.y) {
            Punto delta = pto(t->inicio.x - t->actual.x, t->inicio.y - t->actual.y);
            double l = pto_largo(delta);
            Punto d = pto_escala(delta, 1.0 / l);
            tz_union(t, t->actual, d);
            tz_cuadro(t, t->actual, t->inicio, d);
            t->dir_ant = d;
            t->actual = t->inicio;
        }
        tz_union(t, t->inicio, t->dir_ini);
    } else {
        tz_punto(t, t->inicio);
    }
    t->en_curso = 0;
    t->hay_dir = 0;
}

static void tz_termina(Trazador *t) {
    if (!t->en_curso) return;
    if (!t->hay_dir) {
        tz_punto(t, t->inicio);
    } else {
        tz_extremo(t, t->inicio, pto(-t->dir_ini.x, -t->dir_ini.y));
        tz_extremo(t, t->actual, t->dir_ant);
    }
    t->en_curso = 0;
    t->hay_dir = 0;
}

typedef struct {
    Trazador tz;
} ReceptorTrazo;

static void rt_mover(void *u, Punto p) {
    ReceptorTrazo *x = u;
    if (x->tz.en_curso) tz_termina(&x->tz);
    tz_empieza(&x->tz, p);
}
static void rt_linea(void *u, Punto p) { tz_linea(&((ReceptorTrazo *)u)->tz, p); }
static void rt_cerrar(void *u) { tz_cierra(&((ReceptorTrazo *)u)->tz); }

static int rt_rota(ReceptorTrazo *x) { return ruta_rota(x->tz.contorno); }
static void rt_marca(ReceptorTrazo *x) { x->tz.contorno->rota = 1; }

DEFINE_APLANAR(aplanar_ruta_trazo, ReceptorTrazo, rt_mover, rt_linea, rt_cerrar,
               aplanar_curva_trazo, rt_rota, rt_marca)

#undef DEFINE_APLANAR

// ---------------------------------------------------- guiones

typedef struct {
    Trazador tz;
    const double *patron;
    int n;
    double total;
    double fase;
    int indice;
    double resto;
    int encendido;
    Punto inicio, actual;
    int en_subcamino;
    Punto *puntos;
    int npts, cap;
    Presupuesto *presupuesto;
} ReceptorGuion;

static void rg_punto(ReceptorGuion *g, Punto p) {
    if (g->npts > 0) {
        Punto u = g->puntos[g->npts - 1];
        if (u.x == p.x && u.y == p.y) return;
    }
    if (g->npts == g->cap) {
        int cap = g->cap ? g->cap * 2 : 64;
        Punto *q = a_realloc(g->puntos, (size_t)cap * sizeof(Punto));
        if (!q) return;
        g->puntos = q;
        g->cap = cap;
    }
    g->puntos[g->npts++] = p;
}

static void rg_cierra(ReceptorGuion *g) {
    if (g->npts >= 2) {
        tz_empieza(&g->tz, g->puntos[0]);
        for (int i = 1; i < g->npts; i++) tz_linea(&g->tz, g->puntos[i]);
        tz_termina(&g->tz);
    }
    g->npts = 0;
}

// Salta al siguiente tramo no vacío del patrón.
static void rg_avanza(ReceptorGuion *g) {
    for (int k = 0; k <= g->n; k++) {
        g->indice = (g->indice + 1) % g->n;
        g->encendido = !g->encendido;
        g->resto = g->patron[g->indice];
        if (g->resto > 1e-12) return;
    }
    g->resto = 1e-12;
}

static void rg_reinicia(ReceptorGuion *g) {
    g->indice = 0;
    g->encendido = 1;
    g->resto = g->patron[0];
    double f = g->fase;
    int guarda = 0;
    while (f > 0 && guarda++ < 1000000) {
        if (f >= g->resto) {
            f -= g->resto;
            rg_avanza(g);
        } else {
            g->resto -= f;
            f = 0;
        }
    }
    if (g->resto <= 1e-12) rg_avanza(g);
}

static void rg_tramo(ReceptorGuion *g, Punto a, Punto b) {
    double dx = b.x - a.x, dy = b.y - a.y;
    double l = hypot(dx, dy);
    if (l <= 0) return;
    double ux = dx / l, uy = dy / l;
    double t = 0;
    int guarda = 0;
    while (t < l && guarda++ < 100000000) {
        double paso = l - t;
        if (paso > g->resto) paso = g->resto;
        if (g->encendido) {
            rg_punto(g, pto(a.x + ux * t, a.y + uy * t));
            rg_punto(g, pto(a.x + ux * (t + paso), a.y + uy * (t + paso)));
        }
        t += paso;
        g->resto -= paso;
        if (g->resto <= 1e-12) {
            if (g->encendido) rg_cierra(g);
            rg_avanza(g);
        }
    }
}

static void rg_mover(void *u, Punto p) {
    ReceptorGuion *g = u;
    if (g->en_subcamino) rg_cierra(g);
    rg_reinicia(g);
    g->inicio = p;
    g->actual = p;
    g->en_subcamino = 1;
}

static void rg_linea(void *u, Punto p) {
    ReceptorGuion *g = u;
    if (!g->en_subcamino) {
        rg_mover(u, g->actual);
    }
    rg_tramo(g, g->actual, p);
    g->actual = p;
    if (ruta_rota(g->tz.contorno)) g->presupuesto->rota = 1;
}

static void rg_cerrar(void *u) {
    ReceptorGuion *g = u;
    if (!g->en_subcamino) return;
    rg_tramo(g, g->actual, g->inicio);
    rg_cierra(g);
    g->en_subcamino = 0;
}

static void rg_fin(void *u) {
    ReceptorGuion *g = u;
    if (g->en_subcamino) {
        rg_cierra(g);
        g->en_subcamino = 0;
    }
}

// ---------------------------------------------- guion microscópico

// Guion con periodo menor de medio píxel: se traza continuo con la opacidad
// media del patrón. Cada subcamino se rellena por separado porque la opacidad
// depende de la proporción de guion de cada uno.
typedef struct {
    Pintor *p;
    Trazador tz;
    int y0, y1;
    float duty;
    Presupuesto *presupuesto;
} ReceptorCorto;

static void rc_vierte(ReceptorCorto *x) {
    if (x->tz.contorno->n == 0) return;
    if (x->presupuesto->rota) x->tz.contorno->rota = 1;  // dibujo incompleto: se descarta
    rellenar_banda(x->p, x->tz.contorno, REGLA_NO_NULA, x->y0, x->y1, matriz_identidad(),
                   x->p->trazo, x->duty);
    ruta_reiniciar(x->tz.contorno);
}

static void rc_mover(void *u, Punto p) {
    ReceptorCorto *x = u;
    if (x->tz.en_curso) tz_termina(&x->tz);
    rc_vierte(x);
    tz_empieza(&x->tz, p);
}

static void rc_linea(void *u, Punto p) {
    ReceptorCorto *x = u;
    tz_linea(&x->tz, p);
    if (ruta_rota(x->tz.contorno)) x->presupuesto->rota = 1;
}

static void rc_cerrar(void *u) {
    ReceptorCorto *x = u;
    tz_cierra(&x->tz);
    rc_vierte(x);
}

static void rc_fin(void *u) {
    ReceptorCorto *x = u;
    if (x->tz.en_curso) {
        tz_termina(&x->tz);
        rc_vierte(x);
    }
}

// ------------------------------------------------------------------ pintor

Pintor *pintor_nuevo(Lienzo *l) {
    if (!l) return NULL;
    Pintor *p = a_calloc(1, sizeof *p);
    if (!p) return NULL;
    p->lienzo = l;
    p->m = matriz_identidad();
    p->relleno = (Color){0, 0, 0, 1};
    p->trazo = (Color){0, 0, 0, 1};
    p->opacidad = 1;
    p->grosor = 1;
    p->union_ = UNION_MITER;
    p->limite = 10;
    p->extremo = EXTREMO_RECTO;
    p->hay_clip = 0;
    return p;
}

void pintor_libre(Pintor *p) {
    if (!p) return;
    free(p->guion);
    free(p->pila_clip);
    free(p->memoria.aristas);
    free(p->memoria.cabeza);
    free(p->memoria.siguiente);
    free(p->memoria.activos);
    free(p->memoria.cruces);
    free(p->memoria.dif);
    free(p->memoria.dif_neg);
    free(p);
}

void pintor_matriz(Pintor *p, Matriz m) {
    if (p) p->m = m;
}

Matriz pintor_matriz_actual(const Pintor *p) {
    return p ? p->m : matriz_identidad();
}

void pintor_clip_rect(Pintor *p, Rect r) {
    if (!p) return;
    if (p->hay_clip) p->clip = rect_interseca(p->clip, r);
    else p->clip = r;
    p->hay_clip = 1;
}

void pintor_clip_reiniciar(Pintor *p) {
    if (p) p->hay_clip = 0;
}

void pintor_clip_guardar(Pintor *p) {
    if (!p) return;
    if (p->n_clip == p->cap_clip) {
        int cap = p->cap_clip ? p->cap_clip * 2 : 16;
        void *q = a_realloc(p->pila_clip, (size_t)cap * sizeof *p->pila_clip);
        if (!q) return;  // sin memoria: se pierde el guardado, no la corrección del dibujo actual
        p->pila_clip = q;
        p->cap_clip = cap;
    }
    p->pila_clip[p->n_clip].r = p->clip;
    p->pila_clip[p->n_clip].hay = p->hay_clip;
    p->n_clip++;
}

void pintor_clip_restaurar(Pintor *p) {
    if (!p || p->n_clip <= 0) return;
    p->n_clip--;
    p->clip = p->pila_clip[p->n_clip].r;
    p->hay_clip = p->pila_clip[p->n_clip].hay;
}

void pintor_clip_mascara(Pintor *p, const uint8_t *mascara, int paso) {
    if (!p) return;
    p->mascara = mascara;
    p->paso_mascara = mascara ? paso : 0;
}

void pintor_color_relleno(Pintor *p, Color c) {
    if (p) p->relleno = c;
}

void pintor_color_trazo(Pintor *p, Color c) {
    if (p) p->trazo = c;
}

void pintor_opacidad(Pintor *p, float o) {
    if (!p) return;
    if (o < 0) o = 0;
    if (o > 1) o = 1;
    p->opacidad = o;
}

// Escala media que aplica la matriz: raíz del determinante (exacta en las
// uniformes y razonable en las demás). Es la única composición de escala que
// hacen el grosor y el guion.
static double escala_matriz(Matriz m) {
    double e = sqrt(fabs(m.a * m.d - m.b * m.c));
    return e > 0 ? e : 1;
}

// Contrato: g llega en unidades de usuario y se guarda ya en el espacio del
// lienzo, componiendo la escala de la matriz una sola vez. Los llamadores
// fijan la matriz antes que el grosor (pincel_preparar, banda_trazar).
void pintor_grosor(Pintor *p, double g) {
    if (p) p->grosor = g * escala_matriz(p->m);
}

void pintor_union(Pintor *p, TipoUnion u) {
    if (p) p->union_ = u;
}

void pintor_limite_miter(Pintor *p, double limite) {
    if (!p) return;
    if (limite < 1) limite = 1;
    p->limite = limite;
}

void pintor_extremo(Pintor *p, TipoExtremo e) {
    if (p) p->extremo = e;
}

void pintor_guion(Pintor *p, const double *patron, int n, double fase) {
    if (!p) return;
    free(p->guion);
    p->guion = NULL;
    p->n_guion = 0;
    p->fase = 0;
    if (!patron || n <= 0) return;
    // Contrato: el patrón y la fase llegan en unidades de usuario; se copian
    // ya escalados (una sola vez) y así el resto del trazo no vuelve a
    // multiplicarlos.
    double escala = escala_matriz(p->m);
    int m = n + (n & 1);  // el patrón impar se repite
    double *copia = a_malloc((size_t)m * sizeof(double));
    if (!copia) return;
    for (int i = 0; i < m; i++) {
        double v = patron[i % n] * escala;
        copia[i] = v > 1e-9 ? v : 1e-9;
    }
    p->guion = copia;
    p->n_guion = m;
    p->fase = fase * escala;
}

void pintor_sin_guion(Pintor *p) {
    if (!p) return;
    free(p->guion);
    p->guion = NULL;
    p->n_guion = 0;
    p->fase = 0;
}

static double guion_total(const Pintor *p) {
    double t = 0;
    for (int i = 0; i < p->n_guion; i++) t += p->guion[i];
    return t;
}

void pintor_rellenar(Pintor *p, const Ruta *r, ReglaRelleno regla) {
    if (!p || !p->lienzo) return;
    pintor_rellenar_rango(p, r, regla, 0, p->lienzo->alto);
}

void pintor_rellenar_rango(Pintor *p, const Ruta *r, ReglaRelleno regla, int y0, int y1) {
    if (!p || !p->lienzo || !r) return;
    rellenar_banda(p, r, regla, y0, y1, p->m, p->relleno, 1.0f);
}

void pintor_trazar(Pintor *p, const Ruta *r) {
    if (!p || !p->lienzo) return;
    pintor_trazar_rango(p, r, 0, p->lienzo->alto);
}

void pintor_trazar_rango(Pintor *p, const Ruta *r, int y0, int y1) {
    if (!p || !p->lienzo || !r || r->n == 0) return;
    if (r->rota) return;  // camino truncado: no se pinta a medias
    // El grosor y el guion ya vienen escalados de pintor_grosor/pintor_guion.
    double ancho = p->grosor;
    if (p->grosor <= 0) ancho = 1.0;
    double mitad = ancho / 2;
    if (mitad <= 0) return;
    // Holgura de la banda: el contorno del trazo sobresale como mucho el
    // inglete (mitad * límite) o el remate (mitad).
    Banda banda = {(double)y0, (double)y1, mitad * p->limite + 1.0};

    Ruta *contorno = ruta_nueva();
    if (!contorno) return;

    double periodo = p->n_guion > 0 ? guion_total(p) : 0;
    int con_guion = p->n_guion > 0 && periodo > 0;

    if (!con_guion) {
        ReceptorTrazo rt;
        memset(&rt, 0, sizeof rt);
        rt.tz.contorno = contorno;
        rt.tz.mitad = mitad;
        rt.tz.limite = p->limite;
        rt.tz.union_ = p->union_;
        rt.tz.extremo = p->extremo;
        aplanar_ruta_trazo(r, p->m, 0.2, &rt, &banda);
        if (rt.tz.en_curso) tz_termina(&rt.tz);
        rellenar_banda(p, contorno, REGLA_NO_NULA, y0, y1, matriz_identidad(), p->trazo, 1.0f);
    } else if (periodo < 0.5) {
        // Guion microscópico: proporción encendida del patrón, con los remates
        // sumando su longitud a cada tramo encendido.
        double encendido = 0;
        int tramos = 0;
        for (int i = 0; i < p->n_guion; i += 2) {
            encendido += p->guion[i];
            tramos++;
        }
        double total = guion_total(p);
        double duty;
        if (p->extremo == EXTREMO_RECTO) {
            duty = encendido / total;
        } else {
            duty = (encendido + ancho * tramos) / total;
        }
        if (duty > 1) duty = 1;
        if (duty < 0) duty = 0;
        ReceptorCorto rc;
        memset(&rc, 0, sizeof rc);
        rc.p = p;
        rc.y0 = y0;
        rc.y1 = y1;
        rc.duty = (float)duty;
        rc.tz.contorno = contorno;
        rc.tz.mitad = mitad;
        rc.tz.limite = p->limite;
        rc.tz.union_ = p->union_;
        rc.tz.extremo = p->extremo;
        Presupuesto pr = {APLANAR_SEGMENTOS_TOPE, 0};
        rc.presupuesto = &pr;
        Receptor rec = {rc_mover, rc_linea, rc_cerrar, &rc};
        aplanar_ruta(r, p->m, 0.2, &rec, &banda, &pr);
        rc_fin(&rc);
    } else {
        ReceptorGuion g;
        memset(&g, 0, sizeof g);
        g.tz.contorno = contorno;
        g.tz.mitad = mitad;
        g.tz.limite = p->limite;
        g.tz.union_ = p->union_;
        g.tz.extremo = p->extremo;
        g.patron = p->guion;
        g.n = p->n_guion;
        g.total = guion_total(p);
        g.fase = fmod(p->fase, g.total);
        if (g.fase < 0) g.fase += g.total;
        // Sin descarte por banda: saltar una curva cambiaría la fase del guion.
        Presupuesto pr = {APLANAR_SEGMENTOS_TOPE, 0};
        g.presupuesto = &pr;
        Receptor rec = {rg_mover, rg_linea, rg_cerrar, &g};
        aplanar_ruta(r, p->m, 0.2, &rec, NULL, &pr);
        rg_fin(&g);
        free(g.puntos);
        if (pr.rota) contorno->rota = 1;  // dibujo incompleto: se descarta
        rellenar_banda(p, contorno, REGLA_NO_NULA, y0, y1, matriz_identidad(), p->trazo, 1.0f);
    }
    ruta_libre(contorno);
}
