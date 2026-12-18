// Tipos y utilidades comunes a todos los módulos de Anacleto.
//
// Anacleto es un lector de PDF propio: analizador, intérprete y rasterizador escritos
// desde cero en C11, sin MuPDF, PDFium ni PDFKit. Cada módulo vive en su propio fichero
// con su cabecera y sus pruebas (ver CONTRATO.md).
#ifndef ANACLETO_H
#define ANACLETO_H

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ANACLETO_VERSION "0.1.0"

// ------------------------------------------------------------------ números y geometría

typedef struct {
    double x, y;
} Punto;

typedef struct {
    double a, b, c, d, e, f;  // x' = a*x + c*y + e, y' = b*x + d*y + f
} Matriz;

static inline Matriz matriz_identidad(void) {
    return (Matriz){1, 0, 0, 1, 0, 0};
}

// m · n con vectores fila: aplica primero m y después n (x·m·n).
static inline Matriz matriz_mul(Matriz m, Matriz n) {
    return (Matriz){
        m.a * n.a + m.b * n.c,
        m.a * n.b + m.b * n.d,
        m.c * n.a + m.d * n.c,
        m.c * n.b + m.d * n.d,
        m.e * n.a + m.f * n.c + n.e,
        m.e * n.b + m.f * n.d + n.f,
    };
}

static inline Punto matriz_aplica(Matriz m, Punto p) {
    return (Punto){m.a * p.x + m.c * p.y + m.e, m.b * p.x + m.d * p.y + m.f};
}

typedef struct {
    double x0, y0, x1, y1;  // x0 <= x1, y0 <= y1
} Rect;

static inline Rect rect_vacio(void) {
    return (Rect){INFINITY, INFINITY, -INFINITY, -INFINITY};
}

static inline int rect_vacio_p(Rect r) {
    return !(r.x0 <= r.x1) || !(r.y0 <= r.y1);
}

static inline Rect rect_union(Rect a, Rect b) {
    if (rect_vacio_p(a)) return b;
    if (rect_vacio_p(b)) return a;
    return (Rect){fmin(a.x0, b.x0), fmin(a.y0, b.y0), fmax(a.x1, b.x1), fmax(a.y1, b.y1)};
}

static inline Rect rect_interseca(Rect a, Rect b) {
    return (Rect){fmax(a.x0, b.x0), fmax(a.y0, b.y0), fmin(a.x1, b.x1), fmin(a.y1, b.y1)};
}

// ------------------------------------------------------------------ color e imagen

typedef struct {
    float r, g, b, a;  // 0..1, premultiplicado si a < 1
} Color;

typedef struct {
    int ancho, alto;
    uint8_t *datos;  // RGB de 8 bits, filas de ancho*3
} Imagen;

// ------------------------------------------------------------------ errores

typedef enum {
    A_OK = 0,
    A_ERR_FORMATO,   // el PDF no sigue la especificación
    A_ERR_MEMORIA,
    A_ERR_IO,
    A_ERR_LIMITE,    // el documento pide más de lo que se puede dar
    A_ERR_PAGINA,
} AEstado;

// ------------------------------------------------------------------ memoria y tiempo

static inline void *a_malloc(size_t n) {
    return malloc(n ? n : 1);
}

static inline void *a_calloc(size_t n, size_t tam) {
    return calloc(n ? n : 1, tam ? tam : 1);
}

static inline void *a_realloc(void *p, size_t n) {
    return realloc(p, n ? n : 1);
}

static inline double ahora(void) {
    struct timespec t;
    timespec_get(&t, TIME_UTC);  // C11: no necesita macros de POSIX y vale en macOS y Linux
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

#endif  // ANACLETO_H
