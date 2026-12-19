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

// Con -std=c11 estricto, Linux esconde las declaraciones de pthreads; hilos.c
// hace lo mismo para poder usar su cerrojo.
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "raster.h"

#include <float.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <sys/sysctl.h>
#include <sys/types.h>
#endif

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

// Caché del aplanado en espacio de dispositivo (se define con el relleno, más
// abajo): las bandas de una misma operación la comparten.
typedef struct CacheAristas CacheAristas;

typedef struct {
    float ax, ay, dx, dy;
    float inv_dx, inv_dy, factor;
    float xmin, xmax, ymin, ymax;
    int8_t step_x, step_y;
} Aguja;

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
    CacheAristas *cache;      // aplanados compartibles de esta ruta
    Aguja *agujas;            // triángulos aguja pretransformados (compartidos)
    int agujas_n;
    int agujas_ok;            // 0 sin probar, 1 listo, -1 no es agujas
    int agujas_usos;
    Matriz agujas_m;
    unsigned long agujas_gen;
    pthread_mutex_t cache_cerrojo;
    _Atomic int cache_estado;  // 0 sin cerrojo, 1 creándolo, 2 listo, 3 falló
    unsigned long generacion;  // sube con cada cambio de la ruta
};

static void cache_ruta_libre(Ruta *r);

Ruta *ruta_nueva(void) {
    Ruta *r = a_calloc(1, sizeof *r);
    if (!r) return NULL;
    r->caja = rect_vacio();
    r->generacion = 1;
    atomic_init(&r->cache_estado, 0);
    return r;
}

void ruta_libre(Ruta *r) {
    if (!r) return;
    if (r->compacta) free(r->pts.f);
    else free(r->pts.d);
    free(r->cmd);
    cache_ruta_libre(r);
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
    r->generacion++;
}

// Reserva sitio previo para `capacidad` comandos/puntos sin reallocaciones repetidas.
void ruta_reservar(Ruta *r, int capacidad) {
    if (!r || r->rota || capacidad <= r->cap || capacidad <= 0) return;
    if (capacidad > RUTA_TOPE_PUNTOS) return;
    int cap = capacidad;
    uint8_t *c = a_realloc(r->cmd, (size_t)cap);
    if (!c) return;
    r->cmd = c;
    if (!r->compacta && cap > RUTA_COMPACTA && r->np == 0) {
        float *f = a_malloc((size_t)cap * 2 * sizeof(float));
        if (!f) return;
        free(r->pts.d);
        r->pts.f = f;
        r->compacta = 1;
        r->cap = cap;
        return;
    }
    if (r->compacta) {
        float *f = a_realloc(r->pts.f, (size_t)cap * 2 * sizeof(float));
        if (!f) return;
        r->pts.f = f;
    } else {
        double *d = a_realloc(r->pts.d, (size_t)cap * 2 * sizeof(double));
        if (!d) return;
        r->pts.d = d;
    }
    r->cap = cap;
}

// Reserva sitio para `puntos` puntos más y `1` comando más.
static int ruta_reserva(Ruta *r, int puntos) {
    if (r->rota) return 0;
    if (puntos > RUTA_TOPE_PUNTOS - r->np) {
        r->rota = 1;
        return 0;
    }
    // cap vale a la vez para los puntos y para los comandos, y un comando
    // puede no traer punto (CMD_CERRAR): la reserva tiene que cubrir n + 1.
    int necesarios = r->np + puntos;
    if (r->n + 1 > necesarios) necesarios = r->n + 1;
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
        // Un punto no finito no puede caer dentro del lienzo y contamina la
        // caja para siempre: el aplanado ya decide qué hacer con él (cuerda al
        // destino si es finito), así que la caja solo crece con lo finito.
        if (isfinite(ps[i].x) && isfinite(ps[i].y))
            r->caja = rect_union(r->caja, (Rect){ps[i].x, ps[i].y, ps[i].x, ps[i].y});
    }
    r->cmd[r->n++] = cmd;
    r->np += m;
    r->generacion++;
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

// Prueba exacta de planitud de una Bézier cúbica: cota superior de
// max_t |B(t) - lerp(p0, p3, t)| (incluye sobrepasos y bucles sobre la cuerda).
// Como es lineal en coordenadas, no desborda ni con valores del orden de 1e150.
static inline int curva_plana(Punto p0, Punto p1, Punto p2, Punto p3, double tol) {
    double ux = 3.0 * p1.x - 2.0 * p0.x - p3.x;
    double uy = 3.0 * p1.y - 2.0 * p0.y - p3.y;
    double vx = 3.0 * p2.x - 2.0 * p3.x - p0.x;
    double vy = 3.0 * p2.y - 2.0 * p3.y - p0.y;
    double limite = 4.0 * tol;
    return fabs(ux) <= limite && fabs(uy) <= limite && fabs(vx) <= limite && fabs(vy) <= limite;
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
    if (nivel >= APLANAR_NIVEL_MAX || curva_plana(p0, p1, p2, p3, tol)) {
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
        if (nivel >= APLANAR_NIVEL_MAX || curva_plana(p0, p1, p2, p3, tol)) {         \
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
            mezclar_u8_neon(d, a + i, 4, s);
        d += 16;
    }
    if (i < n) mezclar_u8_escalar(d, a + i, n - i, s);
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
    int32_t *ys;       // cortes verticales de subfranjas en barre_fila
    int cap_ys;
    Cruce *sub;        // cruces recortados a una subfranja en barre_fila
    int cap_sub;
} MemoriaRelleno;

// ------------------------------------------------------------------ pintor

struct Pintor {
    Lienzo *lienzo;
    Matriz m;
    Rect clip;
    int hay_clip;
    struct {
        Rect r;
        int hay;
        uint8_t *propia;  // copia de la máscara propia al guardar; NULL si no la había
        size_t cap_propia;
        const uint8_t *mascara;
        int paso_mascara;
    } *pila_clip;
    int n_clip, cap_clip;
    const uint8_t *mascara;
    int paso_mascara;
    uint8_t *mascara_propia;  // máscara propia activa (la apunta mascara); NULL si no hay
    size_t cap_mascara_propia;
    uint8_t *mascara_temp;  // temporal al rasterizar un recorte por camino
    size_t cap_mascara_temp;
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
    uint8_t *destino;     // si no es NULL, la cobertura va aquí (máscara de recorte)
    int paso_destino;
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
DEFINE_CRECE(crece_ys, ys, cap_ys, int32_t)
DEFINE_CRECE(crece_sub, sub, cap_sub, Cruce)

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

// Prepara la arista (x0,y0)-(x1,y1) para el relleno: la orienta de arriba
// abajo, recorta y al rango representable en 16.16 (ajustando x para seguir
// sobre la misma recta) y deja los campos en *a, salvo fila. *fy0 y *fy1 son
// los extremos ya recortados en píxeles. Devuelve 0 si no aporta (coordenada no
// finita, horizontal o de altura nula tras el recorte).
static int arista_prepara(double x0, double y0, double x1, double y1, Arista *a, double *fy0,
                          double *fy1) {
    if (!isfinite(x0) || !isfinite(y0) || !isfinite(x1) || !isfinite(y1)) return 0;
    if (y0 == y1) return 0;  // horizontal: no cambia el devanado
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
    const double tope = (double)(Y_TOPE / UNO);
    if (y0 < -tope) {
        x0 += (-tope - y0) * pendiente;
        y0 = -tope;
    }
    if (y1 > tope) {
        x1 += (tope - y1) * pendiente;
        y1 = tope;
    }
    if (y1 <= y0) return 0;
    a->x0 = x0;
    a->dxdy = pendiente;
    a->y0 = (int32_t)llround(y0 * (double)UNO);
    a->y1 = (int32_t)llround(y1 * (double)UNO);
    a->dir = (int8_t)dir;
    *fy0 = y0;
    *fy1 = y1;
    return 1;
}

// Añade una arista en espacio de dispositivo. El recorte de y no depende de la
// banda (las bandas contiguas calculan exactamente lo mismo en cada fila).
static void arista_anade(Relleno *rz, double x0, double y0, double x1, double y1) {
    Arista a;
    double fy0, fy1;
    if (!arista_prepara(x0, y0, x1, y1, &a, &fy0, &fy1)) return;
    if (fy1 <= (double)rz->banda0 || fy0 >= (double)rz->banda1) return;
    if (rz->n_aristas >= ARISTAS_TOPE || !crece_aristas(rz->memoria, rz->n_aristas + 1)) {
        rz->truncado = 1;
        return;
    }
    int fila = (int)floor(fy0);
    if (fila < rz->banda0) fila = rz->banda0;
    if (fila > rz->banda1 - 1) fila = rz->banda1 - 1;
    a.fila = fila;
    rz->memoria->aristas[rz->n_aristas++] = a;
}

// -------------------------------------------------- caché de aplanado

// Una operación de relleno se reparte en bandas (dispositivo.c crea un pintor
// por banda). Sin caché, cada banda recorre y aplana la ruta entera: en el
// abismo, un nivel del quadtree es un único camino de millones de segmentos y
// se aplanaba una vez por banda (hasta 16). Aquí el aplanado se hace una sola
// vez por ruta, matriz y tolerancia, y se guarda en la propia Ruta; cada banda
// solo filtra por filas: siembra su lista activa con las aristas que empezaron
// antes de su primera fila y recorre su tramo del índice.
//
// Memoria: el peor caso guarda todas las aristas del camino a la vez, no la
// fracción de una banda. ARISTAS_COMPARTIDAS_TOPE (8 M de aristas, unos 256 MB
// más el índice) acota ese gasto; si se alcanza, o si falta memoria, el
// aplanado compartido se descarta y cada banda aplana su tramo como antes (con
// el tope ARISTAS_TOPE por banda). Una banda suelta de un camino enorme con
// recorte estrecho también paga el aplanado entero: el tope acota ese caso y
// el uso normal es con la forma partida en bandas.
//
// Concurrencia: las bandas corren en hilos distintos y comparten la Ruta. El
// cerrojo se crea perezosamente (la mayoría de las rutas nunca se reparten) y
// el primer hilo aplana mientras los demás esperan; después todos leen la
// misma lista, que ya no cambia hasta que ruta_libre la suelte.
#define ARISTAS_COMPARTIDAS_TOPE (1 << 23)

// Comandos mínimos de una ruta para compartir su aplanado: por debajo, repetir
// el aplanado es más barato que el cerrojo y el índice.
#define RUTA_COMPARTIDA_MIN 512

enum {
    CACHE_LISTO = 0,   // aplanado completo
    CACHE_CORTADA,     // se agotó el presupuesto de segmentos: no se pinta
    CACHE_SIN_SITIO,   // tope o falta de memoria: cada banda aplana la suya
};

struct CacheAristas {
    Arista *aristas;
    int n_aristas, cap_aristas;
    int *cabeza;  // índice por fila: cabeza[fila - fila0]
    int *siguiente;
    int fila0, fila1;  // filas que cubre el índice
    int estado;
    Matriz m;
    double tol;
    unsigned long generacion;
    int usos;      // bandas leyéndolo ahora
    int retirado;  // ya no se busca: se libera cuando usos llega a 0
    CacheAristas *siguiente_cache;
};

#ifdef ANACLETO_PRUEBAS
// Aplanados de relleno hechos (compartidos o por banda). Las pruebas
// comprueban que una operación en bandas aplana una sola vez.
static _Atomic long pruebas_aplanados;
long raster_pruebas_aplanados(void) { return atomic_load(&pruebas_aplanados); }
void raster_pruebas_reiniciar(void) { atomic_store(&pruebas_aplanados, 0); }
#endif

static void cache_libre(CacheAristas *c) {
    if (!c) return;
    free(c->aristas);
    free(c->cabeza);
    free(c->siguiente);
    free(c);
}

// Suelta los datos de un aplanado que no se va a usar (cortado o sin sitio):
// la entrada se queda para que las demás bandas vean el mismo estado sin
// repetir el trabajo, pero sin retener la memoria.
static void cache_suelta_datos(CacheAristas *c) {
    free(c->aristas);
    free(c->cabeza);
    free(c->siguiente);
    c->aristas = NULL;
    c->cabeza = NULL;
    c->siguiente = NULL;
    c->n_aristas = 0;
    c->cap_aristas = 0;
}

// Desenlaza y libera las entradas retiradas que ya nadie lee.
static void cache_poda(Ruta *r) {
    CacheAristas **p = &r->cache;
    while (*p) {
        CacheAristas *c = *p;
        if (c->retirado && c->usos <= 0) {
            *p = c->siguiente_cache;
            cache_libre(c);
        } else {
            p = &c->siguiente_cache;
        }
    }
}

static int cache_crece(CacheAristas *c, int necesario) {
    if (c->cap_aristas >= necesario) return 1;
    int cap = c->cap_aristas ? c->cap_aristas : 64;
    while (cap < necesario) {
        if (cap > INT_MAX / 2) {
            cap = necesario;
            break;
        }
        cap *= 2;
    }
    if (cap > ARISTAS_COMPARTIDAS_TOPE) cap = ARISTAS_COMPARTIDAS_TOPE;
    if (cap < necesario) return 0;
    Arista *q = a_realloc(c->aristas, (size_t)cap * sizeof *q);
    if (!q) return 0;
    c->aristas = q;
    c->cap_aristas = cap;
    return 1;
}

typedef struct {
    CacheAristas *c;
    Punto actual, inicio;
    int hay;
    int sin_sitio;  // se llegó al tope o falló una reserva
    int fila_min, fila_max;
} ReceptorCache;

static void cache_arista(ReceptorCache *x, Punto a, Punto b) {
    if (x->sin_sitio) return;
    Arista ar;
    double fy0, fy1;
    if (!arista_prepara(a.x, a.y, b.x, b.y, &ar, &fy0, &fy1)) return;
    (void)fy1;
    CacheAristas *c = x->c;
    if (c->n_aristas >= ARISTAS_COMPARTIDAS_TOPE || !cache_crece(c, c->n_aristas + 1)) {
        x->sin_sitio = 1;
        return;
    }
    ar.fila = (int)floor(fy0);
    c->aristas[c->n_aristas++] = ar;
    if (ar.fila < x->fila_min) x->fila_min = ar.fila;
    if (ar.fila > x->fila_max) x->fila_max = ar.fila;
}

static void ca_cerrar(void *u);

static void ca_mover(void *u, Punto p) {
    ReceptorCache *x = u;
    if (x->hay) ca_cerrar(u);  // el relleno cierra implícitamente el subcamino anterior
    x->actual = p;
    x->inicio = p;
    x->hay = 1;
}

static void ca_linea(void *u, Punto p) {
    ReceptorCache *x = u;
    if (!x->hay) {
        x->inicio = x->actual;
        x->hay = 1;
    }
    cache_arista(x, x->actual, p);
    x->actual = p;
}

static void ca_cerrar(void *u) {
    ReceptorCache *x = u;
    if (x->hay) cache_arista(x, x->actual, x->inicio);
    x->actual = x->inicio;
}

// Aplana la ruta entera en la entrada (ya enlazada y con el cerrojo tomado) e
// indexa las aristas por fila.
static void cache_construye(Ruta *r, CacheAristas *c) {
    ReceptorCache x;
    memset(&x, 0, sizeof x);
    x.c = c;
    x.fila_min = INT_MAX;
    x.fila_max = INT_MIN;
    Presupuesto pr = {APLANAR_SEGMENTOS_TOPE, 0};
    Receptor rec = {ca_mover, ca_linea, ca_cerrar, &x};
#ifdef ANACLETO_PRUEBAS
    atomic_fetch_add(&pruebas_aplanados, 1);
#endif
    if (r->n >= 1024 && r->n <= (1 << 21))
        (void)cache_crece(c, r->n);
    aplanar_ruta(r, c->m, c->tol, &rec, NULL, &pr);
    if (x.hay) ca_cerrar(&x);
    if (pr.rota) {
        c->estado = CACHE_CORTADA;
        cache_suelta_datos(c);
        return;
    }
    if (x.sin_sitio) {
        c->estado = CACHE_SIN_SITIO;
        cache_suelta_datos(c);
        return;
    }
    if (c->n_aristas == 0) {
        c->fila0 = c->fila1 = 0;
        c->estado = CACHE_LISTO;
        return;
    }
    c->fila0 = x.fila_min;
    c->fila1 = x.fila_max + 1;
    int filas = c->fila1 - c->fila0;
    c->cabeza = a_malloc((size_t)filas * sizeof *c->cabeza);
    c->siguiente = a_malloc((size_t)c->n_aristas * sizeof *c->siguiente);
    if (!c->cabeza || !c->siguiente) {
        c->estado = CACHE_SIN_SITIO;
        cache_suelta_datos(c);
        return;
    }
    for (int i = 0; i < filas; i++) c->cabeza[i] = -1;
    for (int i = 0; i < c->n_aristas; i++) {
        int f = c->aristas[i].fila - c->fila0;
        c->siguiente[i] = c->cabeza[f];
        c->cabeza[f] = i;
    }
    c->estado = CACHE_LISTO;
}

// Devuelve el aplanado compartido de la ruta para esta matriz y tolerancia,
// construyéndolo si es el primero: los demás hilos esperan al cerrojo.
static int ruta_asegurar_cerrojo(Ruta *r) {
    int e = atomic_load(&r->cache_estado);
    if (e == 0) {
        int esperado = 0;
        if (atomic_compare_exchange_strong(&r->cache_estado, &esperado, 1)) {
            e = pthread_mutex_init(&r->cache_cerrojo, NULL) == 0 ? 2 : 3;
            atomic_store(&r->cache_estado, e);
        } else {
            while ((e = atomic_load(&r->cache_estado)) == 1) {
            }
        }
    }
    return e == 2;
}

static CacheAristas *cache_toma(Ruta *r, Matriz m, double tol) {
    if (!ruta_asegurar_cerrojo(r)) return NULL;
    pthread_mutex_lock(&r->cache_cerrojo);
    CacheAristas *c = r->cache;
    while (c) {
        if (!c->retirado && c->generacion == r->generacion && c->tol == tol &&
            memcmp(&c->m, &m, sizeof m) == 0) {
            c->usos++;
            pthread_mutex_unlock(&r->cache_cerrojo);
            return c;
        }
        c = c->siguiente_cache;
    }
    c = a_calloc(1, sizeof *c);
    if (!c) {
        pthread_mutex_unlock(&r->cache_cerrojo);
        return NULL;
    }
    c->m = m;
    c->tol = tol;
    c->generacion = r->generacion;
    c->siguiente_cache = r->cache;
    r->cache = c;
    for (CacheAristas *v = c->siguiente_cache; v; v = v->siguiente_cache) v->retirado = 1;
    cache_construye(r, c);
    c->usos = 1;
    cache_poda(r);
    pthread_mutex_unlock(&r->cache_cerrojo);
    return c;
}

static void cache_suelta(Ruta *r, CacheAristas *c) {
    if (!c) return;
    pthread_mutex_lock(&r->cache_cerrojo);
    if (c->usos > 0) c->usos--;
    if (c->retirado && c->usos == 0) cache_poda(r);
    pthread_mutex_unlock(&r->cache_cerrojo);
}

// Suelta todo lo de la ruta al liberarla: no queda ningún dibujo en curso.
static void cache_ruta_libre(Ruta *r) {
    if (atomic_load(&r->cache_estado) == 2) pthread_mutex_destroy(&r->cache_cerrojo);
    CacheAristas *c = r->cache;
    while (c) {
        CacheAristas *s = c->siguiente_cache;
        cache_libre(c);
        c = s;
    }
    r->cache = NULL;
    free(r->agujas);
    r->agujas = NULL;
    r->agujas_n = 0;
    r->agujas_ok = 0;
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
static void prepara_cruces(Relleno *rz, const Arista *aristas, int n_act, int64_t ytop,
                          int64_t ybot) {
    for (int i = 0; i < n_act; i++) {
        const Arista *a = &aristas[rz->memoria->activos[i]];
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

// Vierte una racha de coberturas: al lienzo mezclando, o cruda al destino
// cuando se está rasterizando una máscara de recorte.
static void vierte_racha(Relleno *rz, int fila, int x0, const uint8_t *alfas, int n) {
    if (rz->destino) {
        memcpy(rz->destino + (size_t)fila * (size_t)rz->paso_destino + (size_t)x0, alfas,
               (size_t)n);
    } else {
        mezcla_racha(rz->lienzo, fila, x0, alfas, n, rz->srgb, rz->color);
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
                vierte_racha(rz, fila, racha0, alfas, nr);
                nr = 0;
            }
            continue;
        }
        // Vaciar antes de escribir: nr nunca llega a 256 al escribir, y la
        // lectura de la racha nunca pasa del tamaño del búfer.
        if (nr == (int)sizeof alfas) {
            vierte_racha(rz, fila, racha0, alfas, nr);
            nr = 0;
        }
        if (nr == 0) racha0 = c;
        alfas[nr++] = (uint8_t)alfa;
    }
    ac->dif[ac->max + 1] = 0;
    if (ac->dif_neg) ac->dif_neg[ac->max + 1] = 0;
    if (nr) vierte_racha(rz, fila, racha0, alfas, nr);
}

#ifdef ANACLETO_PRUEBAS
// Cruces de una fila para las pruebas: se pide una fila y barre_fila copia los
// suyos. Diagnóstico; no forma parte de la API.
static int pruebas_fila_pedida = -1;
static Cruce pruebas_cruces[4096];
static int pruebas_n_cruces;

void raster_pruebas_pedir_fila(int fila) {
    pruebas_fila_pedida = fila;
    pruebas_n_cruces = 0;
}

int raster_pruebas_cruces(double *xa, double *xb, int *ya, int *yb, int *dir, int max) {
    int n = pruebas_n_cruces < max ? pruebas_n_cruces : max;
    for (int i = 0; i < n; i++) {
        if (xa) xa[i] = (double)pruebas_cruces[i].xa / (double)UNO;
        if (xb) xb[i] = (double)pruebas_cruces[i].xb / (double)UNO;
        if (ya) ya[i] = pruebas_cruces[i].ya;
        if (yb) yb[i] = pruebas_cruces[i].yb;
        if (dir) dir[i] = pruebas_cruces[i].dir;
    }
    return n;
}
#endif

static int cmp_int32(const void *pa, const void *pb) {
    int32_t a = *(const int32_t *)pa;
    int32_t b = *(const int32_t *)pb;
    return (a > b) - (a < b);
}

static void ordena_int32(int32_t *v, int n) {
    if (n > 64) {
        qsort(v, (size_t)n, sizeof *v, cmp_int32);
        return;
    }
    for (int i = 1; i < n; i++) {
        int32_t t = v[i];
        int j = i - 1;
        while (j >= 0 && v[j] > t) {
            v[j + 1] = v[j];
            j--;
        }
        v[j + 1] = t;
    }
}

static int64_t interp_x_en_y(const Cruce *c, int32_t y) {
    int32_t dy = c->yb - c->ya;
    if (dy <= 0) return c->xa;
    if (y <= c->ya) return c->xa;
    if (y >= c->yb) return c->xb;
    int32_t t = y - c->ya;
    double x = (double)c->xa + ((double)(c->xb - c->xa) * (double)t) / (double)dy;
    const double lim = (double)X_TOPE;
    if (x > lim) x = lim;
    else if (x < -lim) x = -lim;
    else if (isnan(x)) x = 0;
    return llround(x);
}

static void barre_franja(Acumulador *ac, ReglaRelleno regla, const Cruce *cruces, int n,
                         int64_t ytop, int32_t sy0, int32_t sy1) {
    int w = 0;
    for (int i = 0; i + 1 < n; i++) {
        w += cruces[i].dir;
        int dentro = regla == REGLA_NO_NULA ? (w != 0) : ((w & 1) != 0);
        if (!dentro) continue;
        const Cruce *iz = &cruces[i];
        const Cruce *de = &cruces[i + 1];
        int negativo = regla == REGLA_NO_NULA && w < 0;
        acumular_tramo(ac, iz->xa, iz->xb, ytop + sy0, ytop + sy1, -1, negativo);
        acumular_tramo(ac, de->xa, de->xb, ytop + sy0, ytop + sy1, 1, negativo);
    }
}

static void barre_fila(Relleno *rz, ReglaRelleno regla, int fila, int c0, int c1, int n_act,
                       int64_t ytop) {
#ifdef ANACLETO_PRUEBAS
    // Volcado de cruces pedido por las pruebas: copia los de esta fila.
    if (fila == pruebas_fila_pedida) {
        pruebas_n_cruces = n_act < (int)(sizeof pruebas_cruces / sizeof pruebas_cruces[0])
                               ? n_act
                               : (int)(sizeof pruebas_cruces / sizeof pruebas_cruces[0]);
        memcpy(pruebas_cruces, rz->memoria->cruces,
               sizeof(Cruce) * (size_t)pruebas_n_cruces);
    }
#endif
    // No nula: se separan los tramos de devanado positivo y negativo. Par-impar:
    // solo cuentan los tramos de paridad impar, todos con signo positivo.
    Acumulador ac = {rz->memoria->dif,
                     regla == REGLA_NO_NULA ? rz->memoria->dif_neg : NULL,
                     rz->lienzo->ancho, rz->lienzo->ancho, -1};
    const Cruce *cruces = rz->memoria->cruces;

    // Camino rápido: todas las aristas cruzan la fila entera [0, UNO].
    int todos_enteros = 1;
    for (int i = 0; i < n_act; i++) {
        if (cruces[i].ya != 0 || cruces[i].yb != UNO) {
            todos_enteros = 0;
            break;
        }
    }
    if (todos_enteros) {
        barre_franja(&ac, regla, cruces, n_act, ytop, 0, UNO);
        if (ac.max < ac.min) return;
        aplicar_fila(rz, regla, fila, c0, c1, &ac);
        return;
    }

    // Camino exacto: si alguna arista empieza o termina dentro de la fila, se
    // parte verticalmente en subfranjas donde el conjunto de aristas activas es
    // constante y se interpola/ordena x en cada subfranja. Así no se emparejan
    // nunca aristas de alturas distintas ni se pierde/filtra área en vértices.
    int32_t ys_pila[128];
    int32_t *ys = ys_pila;
    int max_ys = n_act * 2 + 2;
    if (max_ys > (int)(sizeof ys_pila / sizeof ys_pila[0])) {
        if (!crece_ys(rz->memoria, max_ys)) return;
        ys = rz->memoria->ys;
    }
    int nys = 0;
    for (int i = 0; i < n_act; i++) {
        if (cruces[i].ya >= 0 && cruces[i].ya <= UNO) ys[nys++] = cruces[i].ya;
        if (cruces[i].yb >= 0 && cruces[i].yb <= UNO) ys[nys++] = cruces[i].yb;
    }
    ordena_int32(ys, nys);
    int u = 0;
    for (int i = 0; i < nys; i++) {
        if (u == 0 || ys[i] != ys[u - 1]) ys[u++] = ys[i];
    }
    // Con muchísimos vértices dentro de la misma fila, usar 16 subfranjas
    // uniformes evita coste cuadrático O(n_act^2) manteniendo suavizado exacto.
    if (n_act > 128 && u > 32) {
        u = 17;
        for (int s = 0; s < u; s++) ys[s] = (int32_t)((s * UNO) / 16);
    }

    Cruce sub_pila[128];
    Cruce *sub = sub_pila;
    if (n_act > (int)(sizeof sub_pila / sizeof sub_pila[0])) {
        if (!crece_sub(rz->memoria, n_act)) return;
        sub = rz->memoria->sub;
    }

    for (int s = 0; s + 1 < u; s++) {
        int32_t sy0 = ys[s], sy1 = ys[s + 1];
        if (sy1 <= sy0) continue;
        int ns = 0;
        for (int i = 0; i < n_act; i++) {
            const Cruce *c = &cruces[i];
            if (c->ya <= sy0 && c->yb >= sy1) {
                Cruce sc;
                sc.xa = interp_x_en_y(c, sy0);
                sc.xb = interp_x_en_y(c, sy1);
                sc.ya = sy0;
                sc.yb = sy1;
                sc.dir = c->dir;
                sub[ns++] = sc;
            }
        }
        if (ns < 2) continue;
        if (ns > 512) qsort(sub, (size_t)ns, sizeof(Cruce), cmp_cruce);
        else ordena_cruces(sub, ns);
        barre_franja(&ac, regla, sub, ns, ytop, sy0, sy1);
    }

    if (ac.max < ac.min) return;
    aplicar_fila(rz, regla, fila, c0, c1, &ac);
}

// Recorre las filas [r0, r1) con la lista de aristas y su índice de filas.
// `sembrar` arranca la lista activa con las aristas que empezaron antes de r0:
// así una banda llega a su primera fila en el mismo estado (mismo orden de
// activos) que el rango completo y el dibujo sale byte a byte igual.
static void barre_rango(Relleno *rz, ReglaRelleno regla, int r0, int r1, int c0, int c1,
                        const Arista *aristas, const int *cabeza, const int *siguiente,
                        int fila0, int filas, int sembrar) {
    int n_act = 0;
    if (sembrar) {
        int tope = r0 < fila0 + filas ? r0 : fila0 + filas;
        for (int f = fila0; f < tope; f++) {
            int lleno = 0;
            for (int i = cabeza[f - fila0]; i >= 0; i = siguiente[i]) {
                if (aristas[i].y1 <= (int64_t)r0 * UNO) continue;
                if (!crece_activos(rz->memoria, n_act + 1)) {
                    lleno = 1;
                    break;
                }
                rz->memoria->activos[n_act++] = i;
            }
            if (lleno) break;
        }
    }
    for (int fila = r0; fila < r1; fila++) {
        int64_t ytop = (int64_t)fila * UNO;
        int64_t ybot = ytop + UNO;
        int k = 0;
        for (int i = 0; i < n_act; i++) {
            if (aristas[rz->memoria->activos[i]].y1 > ytop)
                rz->memoria->activos[k++] = rz->memoria->activos[i];
        }
        n_act = k;
        int cab = (fila >= fila0 && fila < fila0 + filas) ? cabeza[fila - fila0] : -1;
        for (int i = cab; i >= 0; i = siguiente[i]) {
            if (!crece_activos(rz->memoria, n_act + 1)) break;
            rz->memoria->activos[n_act++] = i;
        }
        if (n_act == 0) continue;
        if (!crece_activos(rz->memoria, n_act) || !crece_cruces(rz->memoria, n_act)) continue;
        prepara_cruces(rz, aristas, n_act, ytop, ybot);
        barre_fila(rz, regla, fila, c0, c1, n_act, ytop);
    }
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

// Tope de la tabla de devanados del atajo de rectángulos, en entradas de 4
// bytes: 8 M son 32 MB por banda. Si una banda no cabe, se usa el camino
// general, que dibuja exactamente lo mismo.
#define RECTS_TABLA_TOPE (1 << 23)

// Por debajo de este número de rectángulos el camino general es más barato
// que recorrer el área con la tabla.
#define RECTS_MIN 8

// Un subcamino que empieza en el comando i y es un rectángulo alineado con los
// píxeles, como los que escribe ruta_rect: MOVER, tres LINEA y CERRAR con las
// cuatro esquinas enteras y distintas. Si lo es, avanza *k a la forma
// siguiente, deja sus bordes enteros en [*rx0,*rx1)x[*ry0,*ry1) y el devanado
// de su interior en *dir (+1 o -1), y devuelve los comandos que ocupa; si no,
// devuelve 0 sin tocar nada.
static int rect_subcamino(const Ruta *r, int i, int *k, Matriz m, int *rx0, int *ry0,
                          int *rx1, int *ry1, int *dir) {
    if (i + 5 > r->n) return 0;
    if (r->cmd[i] != CMD_MOVER || r->cmd[i + 1] != CMD_LINEA || r->cmd[i + 2] != CMD_LINEA ||
        r->cmd[i + 3] != CMD_LINEA || r->cmd[i + 4] != CMD_CERRAR)
        return 0;
    Punto q[4];
    for (int j = 0; j < 4; j++) q[j] = matriz_aplica(m, ruta_punto(r, *k + j));
    double x0 = q[0].x, y0 = q[0].y, x1 = q[0].x, y1 = q[0].y;
    double area2 = 0;  // suma con signo de x_i*y_{i+1} - y_i*x_{i+1}
    for (int j = 0; j < 4; j++) {
        if (q[j].x != floor(q[j].x) || q[j].y != floor(q[j].y)) return 0;
        Punto s = q[(j + 1) & 3];
        if (q[j].x != s.x && q[j].y != s.y) return 0;
        // Cuatro esquinas distintas: un punto repetido no forma un rectángulo
        // aunque sus lados sigan siendo horizontales y verticales.
        for (int t = 0; t < j; t++)
            if (q[j].x == q[t].x && q[j].y == q[t].y) return 0;
        area2 += q[j].x * s.y - q[j].y * s.x;
        if (q[j].x < x0) x0 = q[j].x;
        if (q[j].y < y0) y0 = q[j].y;
        if (q[j].x > x1) x1 = q[j].x;
        if (q[j].y > y1) y1 = q[j].y;
    }
    if (x1 <= x0 || y1 <= y0) return 0;
    // El área con signo tiene que ser la del rectángulo (el doble de su área):
    // un camino degenerado puede tener la misma caja y no ser el rectángulo.
    if (fabs(area2) != 2.0 * (x1 - x0) * (y1 - y0)) return 0;
    *rx0 = (int)x0;
    *ry0 = (int)y0;
    *rx1 = (int)x1;
    *ry1 = (int)y1;
    // El devanado del interior es el del borde izquierdo; con el sentido de
    // ruta_rect (área positiva con la y hacia abajo) baja: -1.
    if (dir) *dir = area2 > 0 ? -1 : 1;
    *k += 4;
    return 5;
}

// Si la ruta es un rectángulo alineado con los píxeles, da sus bordes enteros.
static int rect_alineado(const Ruta *r, Matriz m, int ancho, int alto, int *rx0, int *ry0,
                         int *rx1, int *ry1) {
    if (r->n != 5) return 0;
    int k = 0;
    if (!rect_subcamino(r, 0, &k, m, rx0, ry0, rx1, ry1, NULL)) return 0;
    if (*rx0 < -2 || *ry0 < -2 || *rx1 > ancho + 2 || *ry1 > alto + 2) return 0;
    return 1;
}

// Atajo para un camino hecho solo de rectángulos alineados (el abismo trae
// millones en un mismo path): en vez de mezclar cada rectángulo por su cuenta,
// se apunta su devanado en una tabla de diferencias 2D de la banda (+d al
// entrar por el borde izquierdo y -d al salir por el derecho, al revés al
// acabar el rectángulo), se suma hacia abajo y hacia la derecha, y se compone
// una sola vez por fila. La regla se mantiene: no nula pinta si el devanado no
// es 0 y par-impar si es impar, que es lo que da el camino general al acumular
// el área de cada tramo (un píxel entero vale UNO2 por vuelta y las coberturas
// se saturan a un píxel).
// Devuelve 1 si ha dibujado; 0 si el camino no es todo de rectángulos
// alineados o si la tabla no cabe (entonces manda el camino general).
static int rects_alineados_banda(Relleno *rz, ReglaRelleno regla, const Ruta *r, Matriz m,
                                int r0, int r1, int c0, int c1) {
    // Primera pasada: ¿todo son rectángulos alineados? Todavía sin reservar.
    int k = 0, n = 0;
    for (int i = 0; i < r->n; n++) {
        int rx0, ry0, rx1, ry1;
        int pasos = rect_subcamino(r, i, &k, m, &rx0, &ry0, &rx1, &ry1, NULL);
        if (!pasos) return 0;
        i += pasos;
    }
    if (n < RECTS_MIN) return 0;
    int filas = r1 - r0;
    int columnas = c1 - c0 + 2;  // de c0 a c1 y el borde de cierre
    if (filas <= 0 || columnas <= 0) return 0;
    if ((int64_t)filas * (int64_t)columnas > RECTS_TABLA_TOPE) return 0;
    int32_t *tabla = a_calloc((size_t)filas * (size_t)columnas, sizeof *tabla);
    if (!tabla) return 0;

    // Segunda pasada (ya validada: cada forma ocupa 5 comandos y 4 puntos):
    // sucesos de cada rectángulo recortado a la banda y a las columnas del
    // recorte. Recortar por los lados no cambia el devanado dentro de la
    // ventana: el borde desplazado vale lo mismo.
    k = 0;
    const int y_tope = (int)(Y_TOPE / UNO);
    for (int i = 0; i < r->n; i += 5) {
        int x0, y0, x1, y1, d;
        rect_subcamino(r, i, &k, m, &x0, &y0, &x1, &y1, &d);
        // El camino general acota las aristas a ±y_tope; con un rectángulo
        // más alto, aquí hay que acotar igual para dibujar lo mismo.
        if (y0 < -y_tope) y0 = -y_tope;
        if (y1 > y_tope) y1 = y_tope;
        if (x0 < c0) x0 = c0;
        if (x1 > c1 + 1) x1 = c1 + 1;
        if (y0 < r0) y0 = r0;
        if (y1 > r1) y1 = r1;
        if (x0 >= x1 || y0 >= y1) continue;
        int32_t *alta = tabla + (size_t)(y0 - r0) * (size_t)columnas;
        alta[x0 - c0] += d;
        alta[x1 - c0] -= d;
        if (y1 < r1) {
            int32_t *baja = tabla + (size_t)(y1 - r0) * (size_t)columnas;
            baja[x0 - c0] -= d;
            baja[x1 - c0] += d;
        }
    }

    // Prefijo vertical: al sumar cada fila la de arriba queda el devanado
    // acumulado por columna.
    for (int y = 1; y < filas; y++) {
        int32_t *fila = tabla + (size_t)y * (size_t)columnas;
        const int32_t *ant = fila - columnas;
        for (int x = 0; x < columnas; x++) fila[x] += ant[x];
    }

    int cov = (int)(255.0f * rz->opacidad + 0.5f);
    if (cov > 255) cov = 255;
    // Prefijo horizontal y composición de cada fila en una pasada, con rachas
    // como aplicar_fila.
    uint8_t alfas[256];
    for (int y = 0; y < filas && cov > 0; y++) {
        const int32_t *fila = tabla + (size_t)y * (size_t)columnas;
        int run = 0;
        int nr = 0, racha0 = 0;
        for (int x = 0; x < columnas - 1; x++) {
            run += fila[x];
            int dentro = regla == REGLA_NO_NULA ? run != 0 : (run & 1) != 0;
            if (!dentro) {
                if (nr) {
                    mezcla_racha(rz->lienzo, r0 + y, racha0, alfas, nr, rz->srgb, rz->color);
                    nr = 0;
                }
                continue;
            }
            if (nr == (int)sizeof alfas) {
                mezcla_racha(rz->lienzo, r0 + y, racha0, alfas, nr, rz->srgb, rz->color);
                nr = 0;
            }
            if (nr == 0) racha0 = c0 + x;
            alfas[nr++] = (uint8_t)cov;
        }
        if (nr) mezcla_racha(rz->lienzo, r0 + y, racha0, alfas, nr, rz->srgb, rz->color);
    }
    free(tabla);
    return 1;
}

// --------------------------------------------------- agujas subpíxel
//
// Un camino hecho de miles de triángulos finísimos (anchura media menor de
// medio píxel y muy alargados) no gana nada pasando por el ordenador de aristas:
// millones de aristas subpíxel tardan decenas de segundos y sufren cancelación
// de devanados. Aquí cada aguja se proyecta a espacio de dispositivo y su área
// esperada se acumula por DDA en una malla flotante recortada a la banda, con
// cobertura de solapamiento aleatorio 1 - exp(-área / área_píxel). Es un modelo
// puramente geométrico: no mira nombres, semillas ni tamaños de página.
#define AGUJAS_MIN 1000
#define AGUJAS_GROSOR_MAX 0.5
#define AGUJAS_ASPECTO_MIN 4.0

// Si el subcamino i es un triángulo (MOVER, LINEA, LINEA[, CERRAR]), devuelve
// sus tres puntos transformados, avanza *k y devuelve 3 o 4 comandos consumidos.
static int tri_subcamino(const Ruta *r, int i, int *k, Matriz m, Punto q[3]) {
    if (i + 3 > r->n) return 0;
    if (r->cmd[i] != CMD_MOVER || r->cmd[i + 1] != CMD_LINEA || r->cmd[i + 2] != CMD_LINEA)
        return 0;
    int paso = 3;
    if (i + 3 < r->n && r->cmd[i + 3] == CMD_CERRAR) paso = 4;
    for (int j = 0; j < 3; j++) q[j] = matriz_aplica(m, ruta_punto(r, *k + j));
    *k += 3;
    return paso;
}

// Convierte un triángulo fino en su segmento eje (base -> vértice opuesto) y el
// ancho de su base en píxeles. Devuelve 0 si no es válido o no es alargado.
static int aguja_de_triangulo(const Punto q[3], Punto *a, Punto *b, double *ancho_base) {
    double dx01 = q[1].x - q[0].x, dy01 = q[1].y - q[0].y;
    double dx12 = q[2].x - q[1].x, dy12 = q[2].y - q[1].y;
    double dx20 = q[0].x - q[2].x, dy20 = q[0].y - q[2].y;
    double s01 = dx01 * dx01 + dy01 * dy01;
    double s12 = dx12 * dx12 + dy12 * dy12;
    double s20 = dx20 * dx20 + dy20 * dy20;
    double base_s;
    Punto b0, b1, punta;
    if (s01 <= s12 && s01 <= s20) {
        base_s = s01;
        b0 = q[0]; b1 = q[1]; punta = q[2];
    } else if (s12 <= s20) {
        base_s = s12;
        b0 = q[1]; b1 = q[2]; punta = q[0];
    } else {
        base_s = s20;
        b0 = q[2]; b1 = q[0]; punta = q[1];
    }
    Punto base = {(b0.x + b1.x) * 0.5, (b0.y + b1.y) * 0.5};
    double lx = punta.x - base.x, ly = punta.y - base.y;
    double largo_s = lx * lx + ly * ly;
    if (!isfinite(largo_s) || !isfinite(base_s) || largo_s <= 0.0 || base_s <= 0.0) return 0;
    double largo = sqrt(largo_s);
    double area2 = fabs(dx01 * (-dy20) - dy01 * (-dx20));
    double w = area2 / largo;  // altura respecto al eje = ancho de base perpendicular
    if (w >= AGUJAS_GROSOR_MAX || largo < AGUJAS_ASPECTO_MIN * w) return 0;
    *a = base;
    *b = punta;
    *ancho_base = w;
    return 1;
}

// Acumula una aguja precalculada en punto flotante sobre las filas [r0, r1) y
// columnas [c0, c1] mediante recorrido DDA exacto por celdas.
static void aguja_acumula_f(float *area, int ancho_buf, int r0, int r1, int c0, int c1,
                            const Aguja *a) {
    float t0 = 0.0f, t1 = 1.0f;
    if (a->step_y == 0) {
        if (a->ay < (float)r0 || a->ay >= (float)r1) return;
    } else {
        float ty0 = ((float)r0 - a->ay) * a->inv_dy;
        float ty1 = ((float)r1 - a->ay) * a->inv_dy;
        if (ty0 > ty1) { float tmp = ty0; ty0 = ty1; ty1 = tmp; }
        if (ty0 > t0) t0 = ty0;
        if (ty1 < t1) t1 = ty1;
        if (t0 >= t1) return;
    }
    if (a->step_x == 0) {
        if (a->ax < (float)c0 || a->ax >= (float)(c1 + 1)) return;
    } else {
        float tx0 = ((float)c0 - a->ax) * a->inv_dx;
        float tx1 = ((float)(c1 + 1) - a->ax) * a->inv_dx;
        if (tx0 > tx1) { float tmp = tx0; tx0 = tx1; tx1 = tmp; }
        if (tx0 > t0) t0 = tx0;
        if (tx1 < t1) t1 = tx1;
        if (t0 >= t1) return;
    }

    float sx = a->ax + a->dx * t0;
    float sy = a->ay + a->dy * t0;
    int ix = (int)floorf(sx);
    int iy = (int)floorf(sy);
    if (ix < c0) ix = c0;
    else if (ix > c1) ix = c1;
    if (iy < r0) iy = r0;
    else if (iy >= r1) iy = r1 - 1;

    float tdx = a->step_x ? fabsf(a->inv_dx) : 1e30f;
    float tdy = a->step_y ? fabsf(a->inv_dy) : 1e30f;
    float tnx = a->step_x > 0 ? ((float)(ix + 1) - a->ax) * a->inv_dx
              : (a->step_x < 0 ? ((float)ix - a->ax) * a->inv_dx : 1e30f);
    float tny = a->step_y > 0 ? ((float)(iy + 1) - a->ay) * a->inv_dy
              : (a->step_y < 0 ? ((float)iy - a->ay) * a->inv_dy : 1e30f);
    if (tnx < t0) tnx = t0;
    if (tny < t0) tny = t0;

    float t = t0;
    float factor = a->factor;
    int max_pasos = (r1 - r0) + (c1 - c0 + 1) + 4;
    for (int paso = 0; paso < max_pasos && t < t1; paso++) {
        float tsig = tnx < tny ? tnx : tny;
        if (tsig > t1) tsig = t1;
        float dt = tsig - t;
        if (dt > 0.0f && ix >= c0 && ix <= c1 && iy >= r0 && iy < r1) {
            float peso = 1.0f - 0.5f * (t + tsig);
            if (peso > 0.0f)
                area[(size_t)(iy - r0) * (size_t)ancho_buf + (size_t)(ix - c0)] +=
                    factor * dt * peso;
        }
        t = tsig;
        if (tnx <= tny) {
            ix += a->step_x;
            tnx += tdx;
        } else {
            iy += a->step_y;
            tny += tdy;
        }
    }
}

// Núcleos disponibles, sin caché: nada de estado global mutable compartido
// entre hilos (un static con pereza sería una carrera). 1 si no se puede saber.
static int nucleos_sistema(void) {
#if defined(__APPLE__)
    int n = 0;
    size_t tam = sizeof n;
    if (sysctlbyname("hw.ncpu", &n, &tam, NULL, 0) == 0 && n > 0) return n;
#else
#ifdef _SC_NPROCESSORS_ONLN
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 0) return (int)n;
#endif
#endif
    return 1;
}

// Construcción de agujas repartida entre hilos. Cada tramo escribe solo sus
// índices de ag[] (disjuntos) y lee la ruta y la matriz, inmutables.
typedef struct {
    const Ruta *r;
    Matriz m;
    Aguja *ag;
} TareaConstruir;

typedef struct {
    TareaConstruir *t;
    int cmd0;
    int t0, t1;
} TramoConstruir;

// Construye las agujas de los triángulos [t0, t1) de un camino ya validado,
// empezando en su primer comando cmd0 y en el punto t0 * 3. En ag[idx] deja la
// aguja o, si el triángulo no vale, factor = 0 para compactar.
static void agujas_tramo(TareaConstruir *t, int cmd0, int t0, int t1) {
    const Ruta *r = t->r;
    int cmd_idx = cmd0;
    int pt_idx = t0 * 3;
    for (int idx = t0; idx < t1; idx++) {
        Punto q[3], a, b;
        double w;
        t->ag[idx].factor = 0.0f;  // por defecto, omitida
        int paso = tri_subcamino(r, cmd_idx, &pt_idx, t->m, q);
        if (!paso) break;  // la validación previa lo impide dentro del tramo
        cmd_idx += paso;
        if (!aguja_de_triangulo(q, &a, &b, &w)) continue;
        double dx = b.x - a.x, dy = b.y - a.y;
        double largo = sqrt(dx * dx + dy * dy);
        double factor = largo * w;
        if (!(factor > 0.0) || !isfinite(factor)) continue;
        float ax = (float)a.x, ay = (float)a.y;
        float bx = (float)b.x, by = (float)b.y;
        float wf = (float)w;
        Aguja item;
        item.ax = ax; item.ay = ay;
        item.dx = (float)dx; item.dy = (float)dy;
        item.step_x = fabs(dx) < 1e-12 ? 0 : (dx > 0 ? 1 : -1);
        item.step_y = fabs(dy) < 1e-12 ? 0 : (dy > 0 ? 1 : -1);
        item.inv_dx = item.step_x ? (float)(1.0 / dx) : 0.0f;
        item.inv_dy = item.step_y ? (float)(1.0 / dy) : 0.0f;
        item.factor = (float)factor;
        item.xmin = (ax < bx ? ax : bx) - wf;
        item.xmax = (ax > bx ? ax : bx) + wf;
        item.ymin = (ay < by ? ay : by) - wf;
        item.ymax = (ay > by ? ay : by) + wf;
        t->ag[idx] = item;
    }
}

static void *agujas_tramo_hilo(void *u) {
    TramoConstruir *tr = u;
    agujas_tramo(tr->t, tr->cmd0, tr->t0, tr->t1);
    return NULL;
}

static int agujas_construir(const Ruta *r, Matriz m, Aguja **out, int *out_n) {
    *out = NULL;
    *out_n = 0;
    if (r->np < AGUJAS_MIN * 3 || (r->np % 3) != 0) return -1;
    int ntri = r->np / 3;
    if (r->n < ntri * 3 || r->n > ntri * 4) return -1;
    int n_h = ntri >= 32768 ? nucleos_sistema() : 1;
    if (n_h > 16) n_h = 16;
    int seg_cmd[17] = {0};
    int seg_tri[17] = {0};
    int prox_s = 0;
    int vista = 0;
    for (int i = 0; i < r->n; ) {
        while (prox_s < n_h && vista == (int)(((int64_t)prox_s * ntri) / n_h)) {
            seg_cmd[prox_s] = i;
            seg_tri[prox_s] = vista;
            prox_s++;
        }
        if (i + 3 > r->n || r->cmd[i] != CMD_MOVER || r->cmd[i + 1] != CMD_LINEA ||
            r->cmd[i + 2] != CMD_LINEA)
            return -1;
        i += 3;
        if (i < r->n && r->cmd[i] == CMD_CERRAR) i++;
        vista++;
    }
    if (vista != ntri) return -1;
    while (prox_s <= n_h) {
        seg_cmd[prox_s] = r->n;
        seg_tri[prox_s] = ntri;
        prox_s++;
    }
    int muestras = ntri < 64 ? ntri : 64;
    int paso_m = ntri / muestras;
    if (paso_m < 1) paso_m = 1;
    int validas = 0;
    int k = 0, idx_tri = 0, sig_m = 0;
    for (int i = 0; i < r->n && sig_m < muestras; ) {
        Punto q[3], a, b;
        double w;
        if (idx_tri == sig_m * paso_m) {
            int paso = tri_subcamino(r, i, &k, m, q);
            if (!paso) return -1;
            if (aguja_de_triangulo(q, &a, &b, &w)) validas++;
            sig_m++;
            i += paso;
        } else {
            k += 3;
            i += 3;
            if (i < r->n && r->cmd[i] == CMD_CERRAR) i++;
        }
        idx_tri++;
    }
    if (validas * 10 < muestras * 9) return -1;
    if ((size_t)ntri > SIZE_MAX / sizeof(Aguja)) return -1;
    Aguja *ag = a_malloc((size_t)ntri * sizeof(Aguja));
    if (!ag) return -1;
    int n_ag = 0;
    // Camino grande: se construye en paralelo por tramos disjuntos (uno por
    // hilo) y se compacta en orden. Si no, el bucle secuencial de siempre.
    if (ntri >= 32768 && n_h > 1) {
        TareaConstruir t;
        t.r = r;
        t.m = m;
        t.ag = ag;
        TramoConstruir tramos[16];
        pthread_t hilos[16] = {0};
        int creados[16] = {0};
        for (int h = 0; h < n_h; h++) {
            tramos[h].t = &t;
            tramos[h].cmd0 = seg_cmd[h];
            tramos[h].t0 = seg_tri[h];
            tramos[h].t1 = seg_tri[h + 1];
            creados[h] = pthread_create(&hilos[h], NULL, agujas_tramo_hilo, &tramos[h]) == 0;
            // Sin hilo nuevo, el tramo se hace aquí: es disjunto de los demás.
            if (!creados[h]) agujas_tramo(&t, tramos[h].cmd0, tramos[h].t0, tramos[h].t1);
        }
        for (int h = 0; h < n_h; h++)
            if (creados[h]) pthread_join(hilos[h], NULL);
        for (int idx = 0; idx < ntri; idx++)
            if (ag[idx].factor > 0.0f) ag[n_ag++] = ag[idx];
        *out = ag;
        *out_n = n_ag;
        return 1;
    }
    k = 0;
    for (int i = 0; i < r->n; ) {
        Punto q[3], a, b;
        double w;
        int paso = tri_subcamino(r, i, &k, m, q);
        if (!paso) break;
        i += paso;
        if (aguja_de_triangulo(q, &a, &b, &w)) {
            double dx = b.x - a.x, dy = b.y - a.y;
            double largo = sqrt(dx * dx + dy * dy);
            double factor = largo * w;
            if (!(factor > 0.0) || !isfinite(factor)) continue;
            float ax = (float)a.x, ay = (float)a.y;
            float bx = (float)b.x, by = (float)b.y;
            float wf = (float)w;
            Aguja item;
            item.ax = ax; item.ay = ay;
            item.dx = (float)dx; item.dy = (float)dy;
            item.step_x = fabs(dx) < 1e-12 ? 0 : (dx > 0 ? 1 : -1);
            item.step_y = fabs(dy) < 1e-12 ? 0 : (dy > 0 ? 1 : -1);
            item.inv_dx = item.step_x ? (float)(1.0 / dx) : 0.0f;
            item.inv_dy = item.step_y ? (float)(1.0 / dy) : 0.0f;
            item.factor = (float)factor;
            item.xmin = (ax < bx ? ax : bx) - wf;
            item.xmax = (ax > bx ? ax : bx) + wf;
            item.ymin = (ay < by ? ay : by) - wf;
            item.ymax = (ay > by ? ay : by) + wf;
            ag[n_ag++] = item;
        }
    }
    *out = ag;
    *out_n = n_ag;
    return 1;
}

// Datos compartidos de solo lectura por las franjas de agujas de una banda.
typedef struct {
    const Aguja *ag;
    int n_ag;
    int ancho;
    int c0, c1;
    Lienzo *lienzo;
    float opacidad;
    uint32_t srgb;
    Color color;
} TareaAgujas;

// Una franja horizontal disjunta [by0, by1) y su área propia.
typedef struct {
    TareaAgujas *t;
    int by0, by1;
    float *area;
} FranjaAgujas;

// Acumula en area (ancho columnas por by1-by0 filas) las agujas que tocan la
// franja [by0, by1) y mezcla solo esas filas en el lienzo. Cada franja escribe
// únicamente sus filas, así que varias franjas corren a la vez sin carreras.
static void agujas_franja(const Aguja *ag, int n_ag, int ancho, int c0, int c1,
                          int by0, int by1, float *area, Lienzo *lienzo, float opacidad,
                          uint32_t srgb, Color color, const uint8_t *mascara,
                          int paso_mascara) {
    float fy0 = (float)by0, fy1 = (float)by1;
    float fx0 = (float)c0, fx1 = (float)(c1 + 1);
    for (int i = 0; i < n_ag; i++) {
        const Aguja *a = &ag[i];
        if (a->ymax < fy0 || a->ymin >= fy1 || a->xmax < fx0 || a->xmin >= fx1) continue;
        aguja_acumula_f(area, ancho, by0, by1, c0, c1, a);
    }

    uint8_t alfas[256];
    for (int y = 0; y < by1 - by0; y++) {
        const float *fila = area + (size_t)y * (size_t)ancho;
        int nr = 0, racha0 = 0;
        for (int x = 0; x < ancho; x++) {
            float ar = fila[x];
            int alfa = 0;
            if (ar > 0.0f) {
                float cov = 1.0f - expf(-ar);
                alfa = (int)(cov * 255.0f * opacidad + 0.5f);
                if (alfa > 255) alfa = 255;
                if (alfa && mascara)
                    alfa = div255(alfa * mascara[(size_t)(by0 + y) * (size_t)paso_mascara +
                                                (size_t)(c0 + x)]);
            }
            if (alfa == 0) {
                if (nr) {
                    mezcla_racha(lienzo, by0 + y, racha0, alfas, nr, srgb, color);
                    nr = 0;
                }
                continue;
            }
            if (nr == (int)sizeof alfas) {
                mezcla_racha(lienzo, by0 + y, racha0, alfas, nr, srgb, color);
                nr = 0;
            }
            if (nr == 0) racha0 = c0 + x;
            alfas[nr++] = (uint8_t)alfa;
        }
        if (nr) mezcla_racha(lienzo, by0 + y, racha0, alfas, nr, srgb, color);
    }
}

static void *agujas_franja_hilo(void *u) {
    FranjaAgujas *f = u;
    TareaAgujas *t = f->t;
    agujas_franja(t->ag, t->n_ag, t->ancho, t->c0, t->c1, f->by0, f->by1, f->area,
                  t->lienzo, t->opacidad, t->srgb, t->color, NULL, 0);
    return NULL;
}

static int agujas_banda(Relleno *rz, const Ruta *r, Matriz m, int r0, int r1, int c0, int c1,
                        int pagina_entera) {
    if (rz->destino) return 0;
    if (r->np < AGUJAS_MIN * 3 || (r->np % 3) != 0) return 0;

    Ruta *rc = (Ruta *)r;
    const Aguja *ag = NULL;
    int n_ag = 0;
    int prestado = 0;
    Aguja *propio = NULL;
    if (ruta_asegurar_cerrojo(rc)) {
        pthread_mutex_lock(&rc->cache_cerrojo);
        if (rc->agujas_ok == -1 && rc->agujas_gen == rc->generacion &&
            memcmp(&rc->agujas_m, &m, sizeof m) == 0) {
            pthread_mutex_unlock(&rc->cache_cerrojo);
            return 0;
        }
        if (rc->agujas_ok == 1 && rc->agujas_gen == rc->generacion &&
            memcmp(&rc->agujas_m, &m, sizeof m) == 0) {
            ag = rc->agujas;
            n_ag = rc->agujas_n;
            rc->agujas_usos++;
            prestado = 1;
            pthread_mutex_unlock(&rc->cache_cerrojo);
        } else if (rc->agujas_usos == 0) {
            free(rc->agujas);
            rc->agujas = NULL;
            rc->agujas_n = 0;
            int est = agujas_construir(r, m, &rc->agujas, &rc->agujas_n);
            rc->agujas_ok = est;
            rc->agujas_gen = rc->generacion;
            rc->agujas_m = m;
            if (est != 1) {
                pthread_mutex_unlock(&rc->cache_cerrojo);
                return 0;
            }
            ag = rc->agujas;
            n_ag = rc->agujas_n;
            rc->agujas_usos++;
            prestado = 1;
            pthread_mutex_unlock(&rc->cache_cerrojo);
        } else {
            pthread_mutex_unlock(&rc->cache_cerrojo);
        }
    }
    if (!prestado) {
        if (agujas_construir(r, m, &propio, &n_ag) != 1) {
            free(propio);
            return 0;
        }
        ag = propio;
    }

    int ancho = c1 - c0 + 1;
    int alto = r1 - r0;
    if (ancho <= 0 || alto <= 0) {
        if (prestado) {
            pthread_mutex_lock(&rc->cache_cerrojo);
            rc->agujas_usos--;
            pthread_mutex_unlock(&rc->cache_cerrojo);
        }
        free(propio);
        return 1;
    }
    if ((size_t)ancho > SIZE_MAX / (size_t)alto / sizeof(float)) {
        if (prestado) {
            pthread_mutex_lock(&rc->cache_cerrojo);
            rc->agujas_usos--;
            pthread_mutex_unlock(&rc->cache_cerrojo);
        }
        free(propio);
        return 0;
    }
    // Muchas agujas y banda alta: se reparte en franjas horizontales disjuntas.
    // Cada franja acumula en su área (en total, la misma memoria que el área
    // única) y mezcla solo sus filas, así que no hay carreras ni atomics. Si la
    // reserva falla antes de mezclar nada, se sigue por el camino secuencial.
    if (n_ag >= 16384 && alto >= 64 && !rz->mascara && pagina_entera) {
        int n_franjas = nucleos_sistema();
        if (alto / 16 < n_franjas) n_franjas = alto / 16;
        if (n_franjas > 16) n_franjas = 16;
        if (n_franjas > 1) {
            FranjaAgujas franjas[16];
            pthread_t hilos[16] = {0};
            int creados[16] = {0};
            memset(franjas, 0, sizeof franjas);
            TareaAgujas t;
            t.ag = ag;
            t.n_ag = n_ag;
            t.ancho = ancho;
            t.c0 = c0;
            t.c1 = c1;
            t.lienzo = rz->lienzo;
            t.opacidad = rz->opacidad;
            t.srgb = rz->srgb;
            t.color = rz->color;
            int reservado = 1;
            for (int i = 0; i < n_franjas; i++) {
                franjas[i].t = &t;
                franjas[i].by0 = r0 + (int)(((int64_t)i * alto) / n_franjas);
                franjas[i].by1 = r0 + (int)(((int64_t)(i + 1) * alto) / n_franjas);
                franjas[i].area = a_calloc(
                    (size_t)ancho * (size_t)(franjas[i].by1 - franjas[i].by0), sizeof(float));
                if (!franjas[i].area) {
                    reservado = 0;
                    break;
                }
            }
            if (reservado) {
                for (int i = 0; i < n_franjas; i++) {
                    creados[i] =
                        pthread_create(&hilos[i], NULL, agujas_franja_hilo, &franjas[i]) == 0;
                    // Sin hilo nuevo, la franja se hace aquí: es disjunta de las
                    // demás y el resultado no cambia.
                    if (!creados[i]) agujas_franja_hilo(&franjas[i]);
                }
                for (int i = 0; i < n_franjas; i++)
                    if (creados[i]) pthread_join(hilos[i], NULL);
            }
            for (int i = 0; i < n_franjas; i++) free(franjas[i].area);
            if (reservado) {
                // Agujas prestadas o propias solo se sueltan con todas las
                // franjas terminadas: los hilos las leían.
                if (prestado) {
                    pthread_mutex_lock(&rc->cache_cerrojo);
                    rc->agujas_usos--;
                    pthread_mutex_unlock(&rc->cache_cerrojo);
                }
                free(propio);
                return 1;
            }
        }
    }

    float *area = a_calloc((size_t)ancho * (size_t)alto, sizeof(float));
    if (!area) {
        if (prestado) {
            pthread_mutex_lock(&rc->cache_cerrojo);
            rc->agujas_usos--;
            pthread_mutex_unlock(&rc->cache_cerrojo);
        }
        free(propio);
        return 0;
    }

    agujas_franja(ag, n_ag, ancho, c0, c1, r0, r1, area, rz->lienzo, rz->opacidad, rz->srgb,
                  rz->color, rz->mascara, rz->paso_mascara);

    if (prestado) {
        pthread_mutex_lock(&rc->cache_cerrojo);
        rc->agujas_usos--;
        pthread_mutex_unlock(&rc->cache_cerrojo);
    }
    free(propio);
    free(area);
    return 1;
}

// Rasteriza la ruta (transformada por m) en las filas [y0, y1) del lienzo.
// Con destino no es NULL no mezcla en el lienzo: escribe la cobertura cruda
// (sin opacidad ni máscara anterior) en destino, fila a fila.
static void rellenar_banda(Pintor *p, const Ruta *r, ReglaRelleno regla, int y0, int y1,
                           Matriz m, Color color, float alfa_extra, uint8_t *destino,
                           int paso_destino) {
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
    rz.opacidad = destino ? 1.0f : p->opacidad * alfa_extra;
    rz.mascara = destino ? NULL : p->mascara;
    rz.paso_mascara = destino ? 0 : p->paso_mascara;
    rz.destino = destino;
    rz.paso_destino = paso_destino;
    rz.banda0 = r0;
    rz.banda1 = r1;
    rz.memoria = &p->memoria;
    if (rz.opacidad <= 0.0f) return;

    if (!rz.mascara && !rz.destino) {
        int rx0 = 0, ry0 = 0, rx1 = 0, ry1 = 0;
        if (rect_alineado(r, m, l->ancho, l->alto, &rx0, &ry0, &rx1, &ry1)) {
            pinta_caja(&rz, rx0, ry0, rx1, ry1, c0, c1, r0, r1);
            return;
        }
        if (rects_alineados_banda(&rz, regla, r, m, r0, r1, c0, c1)) return;
    }
    if (!rz.destino && regla == REGLA_NO_NULA &&
        agujas_banda(&rz, r, m, r0, r1, c0, c1, y0 <= 0 && y1 >= l->alto))
        return;

    // Con la forma partida en bandas, el aplanado se comparte entre todas: se
    // hace una vez y cada banda filtra sus filas. Solo se hace con caminos
    // grandes: en un relleno diminuto (las rosetas del fractal son millones)
    // el cerrojo y el índice costarían más que repetir el aplanado, y una
    // banda solo existe para formas que cubren muchas filas. Si no cabe en el
    // tope o falta memoria, se sigue con el aplanado por banda de siempre.
    if (r->n >= RUTA_COMPARTIDA_MIN &&
        !(r->n > 524288 && r0 == 0 && r1 == l->alto)) {
        // La caché es estado mutable de la ruta aunque dibujar no la cambie.
        Ruta *rc = (Ruta *)r;
        CacheAristas *c = cache_toma(rc, m, 0.08);
        if (c) {
            int estado = c->estado;
            if (estado == CACHE_LISTO &&
                crece_dif(rz.memoria, l->ancho + 1, regla == REGLA_NO_NULA))
                barre_rango(&rz, regla, r0, r1, c0, c1, c->aristas, c->cabeza, c->siguiente,
                            c->fila0, c->fila1 - c->fila0, 1);
            cache_suelta(rc, c);
            if (estado == CACHE_LISTO || estado == CACHE_CORTADA) return;
        }
    }

    ReceptorRelleno rr = {&rz, {0, 0}, {0, 0}, 0};
    Banda banda = {(double)r0, (double)r1, 0.0};
    aplanar_ruta_relleno(r, m, 0.08, &rr, &banda);
#ifdef ANACLETO_PRUEBAS
    atomic_fetch_add(&pruebas_aplanados, 1);
#endif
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
    barre_rango(&rz, regla, r0, r1, c0, c1, rz.memoria->aristas, rz.memoria->cabeza,
                rz.memoria->siguiente, r0, filas, 0);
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
    // Con radio < 0.05 el argumento de acos sale por debajo de -1 y da NaN:
    // el barrido se queda en medio radián.
    double c = 1.0 - 0.1 / radio;
    double paso = c <= -1.0 ? 0.5 : 2.0 * acos(c);
    if (!(paso > 0.01)) paso = 0.01;
    if (paso > 0.5) paso = 0.5;
    // Un remate redondo de menos de un cuarto de píxel no gana nada con 314
    // segmentos por vuelta: unos pocos tramos gruesos bastan.
    if (radio < 0.25 && paso < 1.0) paso = 1.0;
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
                   x->p->trazo, x->duty, NULL, 0);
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
    free(p->mascara_propia);
    free(p->mascara_temp);
    for (int i = 0; i < p->n_clip; i++) free(p->pila_clip[i].propia);
    free(p->pila_clip);
    free(p->memoria.aristas);
    free(p->memoria.cabeza);
    free(p->memoria.siguiente);
    free(p->memoria.activos);
    free(p->memoria.cruces);
    free(p->memoria.dif);
    free(p->memoria.dif_neg);
    free(p->memoria.ys);
    free(p->memoria.sub);
    free(p);
}

void pintor_matriz(Pintor *p, Matriz m) {
    if (p) p->m = m;
}

Matriz pintor_matriz_actual(const Pintor *p) {
    return p ? p->m : matriz_identidad();
}

// Quita la máscara activa: libera la propia si la hay y despega cualquiera
// (la prestada no se libera). El temporal de rasterizado queda intacto.
static void mascara_quita(Pintor *p) {
    free(p->mascara_propia);
    p->mascara_propia = NULL;
    p->cap_mascara_propia = 0;
    p->mascara = NULL;
    p->paso_mascara = 0;
}

void pintor_clip_rect(Pintor *p, Rect r) {
    if (!p) return;
    if (p->hay_clip) p->clip = rect_interseca(p->clip, r);
    else p->clip = r;
    p->hay_clip = 1;
}

void pintor_clip_reiniciar(Pintor *p) {
    if (!p) return;
    p->hay_clip = 0;
    mascara_quita(p);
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
    // La máscara propia se guarda por copia: la activa sigue siendo la propia
    // y puede cambiar al intersecar otro recorte sin tocar la guardada. La
    // prestada se guarda tal cual (no es suya). Copia imposible (sin memoria o
    // tamaño desbordado): se quita la máscara y la entrada queda sin ella.
    int i = p->n_clip;
    p->pila_clip[i].r = p->clip;
    p->pila_clip[i].hay = p->hay_clip;
    p->pila_clip[i].propia = NULL;
    p->pila_clip[i].cap_propia = 0;
    p->pila_clip[i].mascara = NULL;
    p->pila_clip[i].paso_mascara = 0;
    if (p->mascara_propia) {
        size_t bytes = 0;
        if (p->lienzo && p->lienzo->ancho > 0 && p->lienzo->alto > 0 &&
            (size_t)p->lienzo->ancho <= SIZE_MAX / (size_t)p->lienzo->alto)
            bytes = (size_t)p->lienzo->ancho * (size_t)p->lienzo->alto;
        uint8_t *copia = bytes ? a_malloc(bytes) : NULL;
        if (copia) {
            memcpy(copia, p->mascara_propia, bytes);
            p->pila_clip[i].propia = copia;
            p->pila_clip[i].cap_propia = bytes;
            p->pila_clip[i].mascara = copia;
            p->pila_clip[i].paso_mascara = p->lienzo->ancho;
        } else {
            mascara_quita(p);
        }
    } else {
        p->pila_clip[i].mascara = p->mascara;
        p->pila_clip[i].paso_mascara = p->paso_mascara;
    }
    p->n_clip++;
}

void pintor_clip_restaurar(Pintor *p) {
    if (!p || p->n_clip <= 0) return;
    p->n_clip--;
    // La máscara activa actual se descarta (su propia se libera) y vuelve la
    // guardada, que pasa a ser la activa sin copiar.
    mascara_quita(p);
    if (p->pila_clip[p->n_clip].propia) {
        p->mascara_propia = p->pila_clip[p->n_clip].propia;
        p->cap_mascara_propia = p->pila_clip[p->n_clip].cap_propia;
    }
    p->mascara = p->pila_clip[p->n_clip].mascara;
    p->paso_mascara = p->pila_clip[p->n_clip].paso_mascara;
    p->clip = p->pila_clip[p->n_clip].r;
    p->hay_clip = p->pila_clip[p->n_clip].hay;
    p->pila_clip[p->n_clip].propia = NULL;
    p->pila_clip[p->n_clip].cap_propia = 0;
    p->pila_clip[p->n_clip].mascara = NULL;
    p->pila_clip[p->n_clip].paso_mascara = 0;
}

void pintor_clip_mascara(Pintor *p, const uint8_t *mascara, int paso) {
    if (!p) return;
    mascara_quita(p);
    p->mascara = mascara;
    p->paso_mascara = mascara ? paso : 0;
}

int pintor_clip_ruta(Pintor *p, const Ruta *r, ReglaRelleno regla) {
    if (!p || !p->lienzo || !r || ruta_rota(r)) return 0;
    int ancho = p->lienzo->ancho, alto = p->lienzo->alto;
    if (ancho <= 0 || alto <= 0) return 0;
    if ((size_t)ancho > SIZE_MAX / (size_t)alto) return 0;
    size_t bytes = (size_t)ancho * (size_t)alto;
    if (p->cap_mascara_temp < bytes) {
        uint8_t *q = a_realloc(p->mascara_temp, bytes);
        if (!q) return 0;  // el recorte anterior queda como estaba
        p->mascara_temp = q;
        p->cap_mascara_temp = bytes;
    }
    // El camino vacío deja la máscara a cero: rellenar_banda no escribe nada y
    // el recorte resultante no deja pasar nada, que es su cobertura.
    memset(p->mascara_temp, 0, bytes);
    rellenar_banda(p, r, regla, 0, alto, p->m, p->relleno, 1.0f, p->mascara_temp, ancho);
    // Intersección con la máscara anterior, si la había (propia o prestada).
    const uint8_t *ant = p->mascara;
    int paso_ant = p->paso_mascara;
    if (ant) {
        for (int y = 0; y < alto; y++) {
            uint8_t *f = p->mascara_temp + (size_t)y * (size_t)ancho;
            const uint8_t *a = ant + (size_t)y * (size_t)paso_ant;
            for (int x = 0; x < ancho; x++) f[x] = (uint8_t)div255(f[x] * a[x]);
        }
    }
    // Instalación por intercambio: la temporal pasa a ser la propia activa y
    // la propia anterior (si la había) queda de temporal para la próxima vez,
    // sin liberar ni reservar nada.
    uint8_t *buf = p->mascara_temp;
    size_t cap = p->cap_mascara_temp;
    p->mascara_temp = p->mascara_propia;
    p->cap_mascara_temp = p->cap_mascara_propia;
    p->mascara_propia = buf;
    p->cap_mascara_propia = cap;
    p->mascara = buf;
    p->paso_mascara = ancho;
    return 1;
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
    rellenar_banda(p, r, regla, y0, y1, p->m, p->relleno, 1.0f, NULL, 0);
}

void pintor_trazar(Pintor *p, const Ruta *r) {
    if (!p || !p->lienzo) return;
    pintor_trazar_rango(p, r, 0, p->lienzo->alto);
}

static void mezclar_u8_const(uint8_t *d, int n, uint32_t s, int aa) {
    if (aa <= 0 || n <= 0) return;
    if (aa >= 255 && (s >> 24) == 255) {
        llenar_u8(d, n, s);
        return;
    }
    int inv = 255 - aa;
    int sr = (int)(s & 255) * aa;
    int sg = (int)((s >> 8) & 255) * aa;
    int sb = (int)((s >> 16) & 255) * aa;
    int sa = (int)((s >> 24) & 255) * aa;
#if RASTER_NEON
    uint16x8_t pre = vmulq_u16(vmovl_u8(vreinterpret_u8_u32(vdup_n_u32(s))), vdupq_n_u16((uint16_t)aa));
    uint16x8_t vinv = vdupq_n_u16((uint16_t)inv);
    uint16x8_t c1 = vdupq_n_u16(1);
    int i = 0;
    for (; i + 4 <= n; i += 4) {
        uint16x8_t dlo = vmovl_u8(vld1_u8(d));
        uint16x8_t dhi = vmovl_u8(vld1_u8(d + 8));
        uint16x8_t tlo = vaddq_u16(pre, vmulq_u16(dlo, vinv));
        uint16x8_t thi = vaddq_u16(pre, vmulq_u16(dhi, vinv));
        tlo = vaddq_u16(tlo, vaddq_u16(c1, vshrq_n_u16(tlo, 8)));
        thi = vaddq_u16(thi, vaddq_u16(c1, vshrq_n_u16(thi, 8)));
        vst1_u8(d, vshrn_n_u16(tlo, 8));
        vst1_u8(d + 8, vshrn_n_u16(thi, 8));
        d += 16;
    }
    for (; i < n; i++) {
        d[0] = (uint8_t)div255(sr + d[0] * inv);
        d[1] = (uint8_t)div255(sg + d[1] * inv);
        d[2] = (uint8_t)div255(sb + d[2] * inv);
        d[3] = (uint8_t)div255(sa + d[3] * inv);
        d += 4;
    }
#else
    for (int i = 0; i < n; i++) {
        d[0] = (uint8_t)div255(sr + d[0] * inv);
        d[1] = (uint8_t)div255(sg + d[1] * inv);
        d[2] = (uint8_t)div255(sb + d[2] * inv);
        d[3] = (uint8_t)div255(sa + d[3] * inv);
        d += 4;
    }
#endif
}

// Restringe el intervalo [x0, x1] de x tal que a*x + k >= umbral.
// Devuelve 0 si el intervalo queda vacío.
static inline int semiplano_x(double a, double k, double umbral, double *x0, double *x1) {
    double rhs = umbral - k;
    if (a > 1e-12) {
        double v = rhs / a;
        if (v > *x0) *x0 = v;
    } else if (a < -1e-12) {
        double v = rhs / a;
        if (v < *x1) *x1 = v;
    } else if (k < umbral) {
        return 0;
    }
    return *x0 <= *x1;
}

// Relleno analítico directo de un segmento recto con extremos rectos en RGBA8:
// evita construir contornos, listas de aristas y ordenación de cruces.
static int trazo_recto_u8(Pintor *p, const Ruta *r, int y0, int y1, double mitad, float duty) {
    if (r->n != 2 || r->np < 2 || r->cmd[0] != CMD_MOVER || r->cmd[1] != CMD_LINEA) return 0;
    if (p->extremo != EXTREMO_RECTO || p->lienzo->formato != LIENZO_U8 || p->mascara) return 0;
    float op = p->opacidad * duty;
    if (op <= 0.0f) return 1;
    if (op > 1.0f) op = 1.0f;

    Punto p0 = matriz_aplica(p->m, ruta_punto(r, 0));
    Punto p1 = matriz_aplica(p->m, ruta_punto(r, 1));
    if (!isfinite(p0.x) || !isfinite(p0.y) || !isfinite(p1.x) || !isfinite(p1.y)) return 0;
    double dx = p1.x - p0.x, dy = p1.y - p0.y;
    double len = hypot(dx, dy);
    if (!(len > 0.0) || !isfinite(len) || !isfinite(mitad) || !(mitad > 0.0)) return 0;
    double ux = dx / len, uy = dy / len;
    double nx = -uy, ny = ux;

    Lienzo *l = p->lienzo;
    double cx0 = 0.0, cy0 = 0.0, cx1 = (double)l->ancho, cy1 = (double)l->alto;
    if (p->hay_clip) {
        if (p->clip.x0 > cx0) cx0 = p->clip.x0;
        if (p->clip.y0 > cy0) cy0 = p->clip.y0;
        if (p->clip.x1 < cx1) cx1 = p->clip.x1;
        if (p->clip.y1 < cy1) cy1 = p->clip.y1;
    }
    if (cy0 < (double)y0) cy0 = (double)y0;
    if (cy1 > (double)y1) cy1 = (double)y1;
    if (!(cx0 < cx1) || !(cy0 < cy1)) return 1;

    double ex = fabs(nx) * mitad, ey = fabs(ny) * mitad;
    double bx0 = (p0.x < p1.x ? p0.x : p1.x) - ex;
    double bx1 = (p0.x > p1.x ? p0.x : p1.x) + ex;
    double by0 = (p0.y < p1.y ? p0.y : p1.y) - ey;
    double by1 = (p0.y > p1.y ? p0.y : p1.y) + ey;
    if (bx0 > cx0) cx0 = bx0;
    if (bx1 < cx1) cx1 = bx1;
    if (by0 > cy0) cy0 = by0;
    if (by1 < cy1) cy1 = by1;
    if (!(cx0 < cx1) || !(cy0 < cy1)) return 1;

    int r0 = (int)floor(cy0);
    int r1 = (int)ceil(cy1);
    int c0 = (int)floor(cx0);
    int c1 = (int)ceil(cx1) - 1;
    if (r0 < 0) r0 = 0;
    if (r1 > l->alto) r1 = l->alto;
    if (c0 < 0) c0 = 0;
    if (c1 >= l->ancho) c1 = l->ancho - 1;
    if (r0 >= r1 || c0 > c1) return 1;

    // Cuatro semiplanos unitarios a[k]*x + b[k]*y + c[k] >= 0 dentro del rectángulo.
    double a0 = ux, b0 = uy, k0_c = -(ux * p0.x + uy * p0.y);
    double a1 = -ux, b1 = -uy, k1_c = len + (ux * p0.x + uy * p0.y);
    double a2 = -nx, b2 = -ny, k2_c = mitad + (nx * p0.x + ny * p0.y);
    double a3 = nx, b3 = ny, k3_c = mitad - (nx * p0.x + ny * p0.y);

    uint32_t srgb = color_a_8(p->trazo);
    int alfa_lleno = (int)(255.0f * op + 0.5f);
    if (alfa_lleno > 255) alfa_lleno = 255;
    uint8_t *datos = (uint8_t *)l->datos;
    int paso = l->paso;
    int sr = (int)(srgb & 255), sg = (int)((srgb >> 8) & 255);
    int sb = (int)((srgb >> 16) & 255), sa = (int)((srgb >> 24) & 255);

    // Camino rápido alineado a ejes: con dy o dx nulos el trazo es el
    // rectángulo [bx0, bx1] x [by0, by1] y la cobertura es separable,
    // cov = min(cov_x, cov_y): sin semiplanos ni productos escalares por píxel.
    // Se calculan las mismas cotas que el camino general (una operación de
    // menos y un min en vez de cuatro productos y tres min), así que la
    // cobertura coincide también en los bordes y en trazos de menos de 1 px.
    if (fabs(dy) < 1e-9 || fabs(dx) < 1e-9) {
        int horizontal = fabs(dy) < 1e-9;
        for (int y = r0; y < r1; y++) {
            double py = (double)y + 0.5;
            // La coordenada transversal: min de sus dos semiplanos, como en el
            // camino general pero constante en la fila.
            double my;
            if (horizontal) {
                double v2 = b2 * py + k2_c;
                double v3 = b3 * py + k3_c;
                my = v2 < v3 ? v2 : v3;
            } else {
                double v0 = b0 * py + k0_c;
                double v1 = b1 * py + k1_c;
                my = v0 < v1 ? v0 : v1;
            }
            if (my <= -0.5) continue;
            float cov_y = my >= 0.5 ? 1.0f : (float)(my + 0.5);
            int aa_int = (int)(cov_y * 255.0f * op + 0.5f);
            if (aa_int > 255) aa_int = 255;
            if (aa_int <= 0) continue;

            // Intervalo de x con cobertura no nula y tramo interior (cov_x = 1).
            double xmin = (double)c0 + 0.5, xmax = (double)c1 + 0.5;
            double v = bx0 - 0.5;
            if (v > xmin) xmin = v;
            v = bx1 + 0.5;
            if (v < xmax) xmax = v;
            if (xmin > xmax) continue;
            int ix0 = (int)ceil(xmin - 0.5);
            int ix1 = (int)floor(xmax - 0.5);
            if (ix0 < c0) ix0 = c0;
            if (ix1 > c1) ix1 = c1;
            if (ix0 > ix1) continue;

            double fmin = (double)ix0 + 0.5, fmax = (double)ix1 + 0.5;
            v = bx0 + 0.5;
            if (v > fmin) fmin = v;
            v = bx1 - 0.5;
            if (v < fmax) fmax = v;
            int hay_lleno = fmin <= fmax;
            int fx0 = ix1 + 1, fx1 = ix0 - 1;
            if (hay_lleno) {
                fx0 = (int)ceil(fmin - 0.5);
                fx1 = (int)floor(fmax - 0.5);
                if (fx0 < ix0) fx0 = ix0;
                if (fx1 > ix1) fx1 = ix1;
                if (fx0 > fx1) hay_lleno = 0;
            }

            uint8_t *fila = datos + (size_t)y * (size_t)paso;
            int fin = hay_lleno ? fx0 : ix1 + 1;
            for (int x = ix0; x < fin; x++) {
                double px = (double)x + 0.5;
                double mx0 = px - bx0, mx1 = bx1 - px;
                double mx = mx0 < mx1 ? mx0 : mx1;
                double m = mx < my ? mx : my;
                if (m <= -0.5) continue;
                float cov = m >= 0.5 ? 1.0f : (float)(m + 0.5);
                int aa = (int)(cov * 255.0f * op + 0.5f);
                if (aa <= 0) continue;
                if (aa > 255) aa = 255;
                mezclar_u8_const(fila + (size_t)x * 4u, 1, srgb, aa);
            }
            if (hay_lleno)
                mezclar_u8_const(fila + (size_t)fx0 * 4u, fx1 - fx0 + 1, srgb, aa_int);
            for (int x = fx1 + 1; hay_lleno && x <= ix1; x++) {
                double px = (double)x + 0.5;
                double mx0 = px - bx0, mx1 = bx1 - px;
                double mx = mx0 < mx1 ? mx0 : mx1;
                double m = mx < my ? mx : my;
                if (m <= -0.5) continue;
                float cov = m >= 0.5 ? 1.0f : (float)(m + 0.5);
                int aa = (int)(cov * 255.0f * op + 0.5f);
                if (aa <= 0) continue;
                if (aa > 255) aa = 255;
                mezclar_u8_const(fila + (size_t)x * 4u, 1, srgb, aa);
            }
        }
        return 1;
    }

    for (int y = r0; y < r1; y++) {
        double py = (double)y + 0.5;
        double k0 = b0 * py + k0_c;
        double k1 = b1 * py + k1_c;
        double k2 = b2 * py + k2_c;
        double k3 = b3 * py + k3_c;
        double xmin = (double)c0 + 0.5, xmax = (double)c1 + 0.5;
        if (!semiplano_x(a0, k0, -0.5, &xmin, &xmax) ||
            !semiplano_x(a1, k1, -0.5, &xmin, &xmax) ||
            !semiplano_x(a2, k2, -0.5, &xmin, &xmax) ||
            !semiplano_x(a3, k3, -0.5, &xmin, &xmax))
            continue;
        int ix0 = (int)ceil(xmin - 0.5);
        int ix1 = (int)floor(xmax - 0.5);
        if (ix0 < c0) ix0 = c0;
        if (ix1 > c1) ix1 = c1;
        if (ix0 > ix1) continue;

        double fmin = (double)ix0 + 0.5, fmax = (double)ix1 + 0.5;
        int hay_lleno = semiplano_x(a0, k0, 0.5, &fmin, &fmax) &&
                        semiplano_x(a1, k1, 0.5, &fmin, &fmax) &&
                        semiplano_x(a2, k2, 0.5, &fmin, &fmax) &&
                        semiplano_x(a3, k3, 0.5, &fmin, &fmax);
        int fx0 = ix1 + 1, fx1 = ix0 - 1;
        if (hay_lleno) {
            fx0 = (int)ceil(fmin - 0.5);
            fx1 = (int)floor(fmax - 0.5);
            if (fx0 < ix0) fx0 = ix0;
            if (fx1 > ix1) fx1 = ix1;
            if (fx0 > fx1) hay_lleno = 0;
        }

        uint8_t *fila = datos + (size_t)y * (size_t)paso;
        int izq_fin = hay_lleno ? fx0 : (ix1 + 1);
        for (int x = ix0; x < izq_fin; x++) {
            double px = (double)x + 0.5;
            double m = a0 * px + k0;
            double v1 = a1 * px + k1; if (v1 < m) m = v1;
            double v2 = a2 * px + k2; if (v2 < m) m = v2;
            double v3 = a3 * px + k3; if (v3 < m) m = v3;
            if (m <= -0.5) continue;
            float cov = m >= 0.5 ? 1.0f : (float)(m + 0.5);
            int aa = (int)(cov * 255.0f * op + 0.5f);
            if (aa <= 0) continue;
            if (aa > 255) aa = 255;
            int inv = 255 - aa;
            uint8_t *d = fila + (size_t)x * 4u;
            d[0] = (uint8_t)div255(sr * aa + d[0] * inv);
            d[1] = (uint8_t)div255(sg * aa + d[1] * inv);
            d[2] = (uint8_t)div255(sb * aa + d[2] * inv);
            d[3] = (uint8_t)div255(sa * aa + d[3] * inv);
        }
        if (hay_lleno) {
            mezclar_u8_const(fila + (size_t)fx0 * 4u, fx1 - fx0 + 1, srgb, alfa_lleno);
            for (int x = fx1 + 1; x <= ix1; x++) {
                double px = (double)x + 0.5;
                double m = a0 * px + k0;
                double v1 = a1 * px + k1; if (v1 < m) m = v1;
                double v2 = a2 * px + k2; if (v2 < m) m = v2;
                double v3 = a3 * px + k3; if (v3 < m) m = v3;
                if (m <= -0.5) continue;
                float cov = m >= 0.5 ? 1.0f : (float)(m + 0.5);
                int aa = (int)(cov * 255.0f * op + 0.5f);
                if (aa <= 0) continue;
                if (aa > 255) aa = 255;
                int inv = 255 - aa;
                uint8_t *d = fila + (size_t)x * 4u;
                d[0] = (uint8_t)div255(sr * aa + d[0] * inv);
                d[1] = (uint8_t)div255(sg * aa + d[1] * inv);
                d[2] = (uint8_t)div255(sb * aa + d[2] * inv);
                d[3] = (uint8_t)div255(sa * aa + d[3] * inv);
            }
        }
    }
    return 1;
}

static inline void cov_seg_h(float *cov, int w, int r0, int r1, int c0, int c1,
                             double x0, double x1, double y, float ancho) {
    int iy = (int)floor(y);
    if (iy < r0 || iy >= r1) return;
    if (x1 < x0) { double t = x0; x0 = x1; x1 = t; }
    if (x1 <= (double)c0 || x0 >= (double)(c1 + 1)) return;
    if (x0 < (double)c0) x0 = (double)c0;
    if (x1 > (double)(c1 + 1)) x1 = (double)(c1 + 1);
    int ix0 = (int)floor(x0);
    int ix1 = (int)floor(x1);
    if (ix1 > c1) ix1 = c1;
    float *fila = cov + (size_t)(iy - r0) * (size_t)w;
    if (ix0 == ix1) {
        fila[ix0 - c0] += (float)(x1 - x0) * ancho;
    } else {
        fila[ix0 - c0] += (float)((double)(ix0 + 1) - x0) * ancho;
        for (int x = ix0 + 1; x < ix1; x++) fila[x - c0] += ancho;
        if (ix1 > ix0 && ix1 <= c1)
            fila[ix1 - c0] += (float)(x1 - (double)ix1) * ancho;
    }
}

static inline void cov_seg_v(float *cov, int w, int r0, int r1, int c0, int c1,
                             double x, double y0, double y1, float ancho) {
    int ix = (int)floor(x);
    if (ix < c0 || ix > c1) return;
    if (y1 < y0) { double t = y0; y0 = y1; y1 = t; }
    if (y1 <= (double)r0 || y0 >= (double)r1) return;
    if (y0 < (double)r0) y0 = (double)r0;
    if (y1 > (double)r1) y1 = (double)r1;
    int iy0 = (int)floor(y0);
    int iy1 = (int)floor(y1);
    if (iy1 >= r1) iy1 = r1 - 1;
    int col = ix - c0;
    if (iy0 == iy1) {
        cov[(size_t)(iy0 - r0) * (size_t)w + (size_t)col] += (float)(y1 - y0) * ancho;
    } else {
        cov[(size_t)(iy0 - r0) * (size_t)w + (size_t)col] += (float)((double)(iy0 + 1) - y0) * ancho;
        for (int y = iy0 + 1; y < iy1; y++)
            cov[(size_t)(y - r0) * (size_t)w + (size_t)col] += ancho;
        if (iy1 > iy0 && iy1 < r1)
            cov[(size_t)(iy1 - r0) * (size_t)w + (size_t)col] += (float)(y1 - (double)iy1) * ancho;
    }
}

// Camino rápido analítico para trazos muy finos (<= 0,5 px) sobre rutas largas
// formadas exclusivamente por segmentos alineados con los ejes: acumula cobertura
// exacta en la banda sin generar millones de contornos ni aristas.
static int trazo_segs_eje_finos_u8(Pintor *p, const Ruta *r, int y0, int y1, double ancho) {
    if (r->n < 256 || ancho > 0.5 || p->lienzo->formato != LIENZO_U8 || p->mascara) return 0;
    if (fabs(p->m.b) > 1e-9 || fabs(p->m.c) > 1e-9) return 0;
    Lienzo *l = p->lienzo;
    int r0 = y0 < 0 ? 0 : y0;
    int r1 = y1 > l->alto ? l->alto : y1;
    int c0 = 0, c1 = l->ancho - 1;
    if (p->hay_clip) {
        int cr0 = (int)floor(p->clip.y0), cr1 = (int)ceil(p->clip.y1);
        int cc0 = (int)floor(p->clip.x0), cc1 = (int)ceil(p->clip.x1) - 1;
        if (cr0 > r0) r0 = cr0;
        if (cr1 < r1) r1 = cr1;
        if (cc0 > c0) c0 = cc0;
        if (cc1 < c1) c1 = cc1;
    }
    if (r0 >= r1 || c0 > c1) return 1;

    // Verifica rápidamente que toda la ruta son segmentos eje-alineados (M/L/H/V/CERRAR).
    Punto ini = {0, 0}, act = {0, 0};
    int ip = 0;
    for (int i = 0; i < r->n; i++) {
        uint8_t cmd = r->cmd[i];
        if (cmd == CMD_MOVER) {
            ini = act = ruta_punto(r, ip++);
        } else if (cmd == CMD_LINEA) {
            Punto q = ruta_punto(r, ip++);
            if (fabs(q.x - act.x) > 1e-6 && fabs(q.y - act.y) > 1e-6) return 0;
            act = q;
        } else if (cmd == CMD_CERRAR) {
            if (fabs(ini.x - act.x) > 1e-6 && fabs(ini.y - act.y) > 1e-6) return 0;
            act = ini;
        } else {
            return 0;
        }
    }

    int w = c1 - c0 + 1, h = r1 - r0;
    size_t n = (size_t)w * (size_t)h;
    if (n > (16u << 20)) return 0;
    float *cov = a_calloc(n, sizeof(float));
    if (!cov) return 0;

    double ma = p->m.a, md = p->m.d, me = p->m.e, mf = p->m.f;
    float aw = (float)ancho;
    ip = 0;
    ini = act = (Punto){0, 0};
    for (int i = 0; i < r->n; i++) {
        uint8_t cmd = r->cmd[i];
        if (cmd == CMD_MOVER) {
            Punto q = ruta_punto(r, ip++);
            ini = act = (Punto){ma * q.x + me, md * q.y + mf};
        } else if (cmd == CMD_LINEA) {
            Punto q = ruta_punto(r, ip++);
            Punto qd = {ma * q.x + me, md * q.y + mf};
            if (fabs(qd.y - act.y) <= fabs(qd.x - act.x))
                cov_seg_h(cov, w, r0, r1, c0, c1, act.x, qd.x, act.y, aw);
            else
                cov_seg_v(cov, w, r0, r1, c0, c1, act.x, act.y, qd.y, aw);
            act = qd;
        } else if (cmd == CMD_CERRAR) {
            if (fabs(ini.y - act.y) <= fabs(ini.x - act.x))
                cov_seg_h(cov, w, r0, r1, c0, c1, act.x, ini.x, act.y, aw);
            else
                cov_seg_v(cov, w, r0, r1, c0, c1, act.x, act.y, ini.y, aw);
            act = ini;
        }
    }

    uint32_t srgb = color_a_8(p->trazo);
    int sr = (int)(srgb & 255), sg = (int)((srgb >> 8) & 255);
    int sb = (int)((srgb >> 16) & 255), sa = (int)((srgb >> 24) & 255);
    float op = p->opacidad;
    if (op > 1.0f) op = 1.0f;
    if (op > 0.0f) {
        uint8_t *datos = (uint8_t *)l->datos;
        int paso = l->paso;
        for (int y = r0; y < r1; y++) {
            const float *cf = cov + (size_t)(y - r0) * (size_t)w;
            uint8_t *df = datos + (size_t)y * (size_t)paso + (size_t)c0 * 4u;
            for (int x = 0; x < w; x++, df += 4) {
                float c = cf[x];
                if (c <= 0.0f) continue;
                if (c > 1.0f) c = 1.0f;
                int aa = (int)(c * 255.0f * op + 0.5f);
                if (aa <= 0) continue;
                if (aa > 255) aa = 255;
                int inv = 255 - aa;
                df[0] = (uint8_t)div255(sr * aa + df[0] * inv);
                df[1] = (uint8_t)div255(sg * aa + df[1] * inv);
                df[2] = (uint8_t)div255(sb * aa + df[2] * inv);
                df[3] = (uint8_t)div255(sa * aa + df[3] * inv);
            }
        }
    }
    free(cov);
    return 1;
}

void pintor_trazar_rango(Pintor *p, const Ruta *r, int y0, int y1) {
    if (!p || !p->lienzo || !r || r->n == 0) return;
    if (r->rota) return;  // camino truncado: no se pinta a medias
    // El grosor y el guion ya vienen escalados de pintor_grosor/pintor_guion.
    double ancho = p->grosor;
    if (p->grosor <= 0) ancho = 1.0;
    double mitad = ancho / 2;
    if (mitad <= 0) return;
    double periodo = p->n_guion > 0 ? guion_total(p) : 0;
    int con_guion = p->n_guion > 0 && periodo > 0;
    if (con_guion && periodo < 0.5) {
        double encendido = 0;
        int tramos = 0;
        for (int i = 0; i < p->n_guion; i += 2) {
            encendido += p->guion[i];
            tramos++;
        }
        double duty = (p->extremo == EXTREMO_RECTO)
                          ? encendido / periodo
                          : (encendido + ancho * tramos) / periodo;
        if (duty > 1) duty = 1;
        if (duty < 0) duty = 0;
        if (trazo_recto_u8(p, r, y0, y1, mitad, (float)duty)) return;
    }
    if (!con_guion && ancho <= 0.5 && trazo_segs_eje_finos_u8(p, r, y0, y1, ancho)) return;
    // Holgura de la banda: el contorno del trazo sobresale como mucho el
    // inglete (mitad * límite) o el remate (mitad).
    Banda banda = {(double)y0, (double)y1, mitad * p->limite + 1.0};

    Ruta *contorno = ruta_nueva();
    if (!contorno) return;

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
        rellenar_banda(p, contorno, REGLA_NO_NULA, y0, y1, matriz_identidad(), p->trazo, 1.0f, NULL, 0);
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
        rellenar_banda(p, contorno, REGLA_NO_NULA, y0, y1, matriz_identidad(), p->trazo, 1.0f, NULL, 0);
    }
    ruta_libre(contorno);
}
