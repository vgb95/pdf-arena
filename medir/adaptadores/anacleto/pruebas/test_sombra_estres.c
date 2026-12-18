// test_sombra_estres.c: estrés de los sombreados sin depender de PDFs.
//
// Se compila y ejecuta con:
//   cc -std=c11 -Wall -Wextra -O2 -I include -I src \
//      pruebas/test_sombra_estres.c src/sombra.c -lm -o prueba_sombra_estres
//   ./prueba_sombra_estres
//
// Cubre lo que test_sombra.c no intenta:
// - tipo 1: celda adaptativa contra evaluación píxel a píxel en una rejilla
//   pequeña, con función suave (vía por celdas) y función con salto
//   (repliegue a píxel), con tolerancia explícita en niveles de 8 bits;
// - tipos 2 y 3 con /Extend [true true] y [false false]: píxeles fuera del
//   segmento, del círculo y del cono (laterales y por detrás del ápice);
// - tipo 5: malla de 2 columnas por N filas con coordenada de 16 bits,
//   interpolación en los bordes, pliegue con orden de pintado (gana la
//   última cara), alineación de filas y bits extremos válidos (32/16 y 16/1);
// - matriz singular o no finita, dominio invertido o degenerado, bits por
//   componente raros, flujo truncado, lienzos y recortes inválidos: nada cae
//   y el lienzo queda intacto o con el error esperado;
// - lienzos de 1, 3 y 4 canales con el mismo sombreado.
//
// Tiempo acotado: un vigilante SIGALRM de 20 s convierte un cuelgue en un
// fallo avisado, y cada sección debe tardar menos de 5 s.
//
// Sin frameworks: main() y la macro COMPROBAR.
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "sombra.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fallos;
static int comprobaciones;

#define COMPROBAR(cond, ...)                     \
    do {                                         \
        comprobaciones++;                        \
        if (!(cond)) {                           \
            fallos++;                            \
            printf("FALLO linea %d: ", __LINE__); \
            printf(__VA_ARGS__);                 \
            printf("\n");                        \
        }                                        \
    } while (0)

// ------------------------------------------------------------------ vigilante

// Si un caso degenerado entrara en un bucle infinito, la prueba se quedaría
// colgada para siempre. Este manejador la corta y deja un fallo claro.
static void al_agotarse(int sig) {
    (void)sig;
    static const char aviso[] = "test_sombra_estres: TIEMPO AGOTADO (posible cuelgue)\n";
    ssize_t escrito = write(STDERR_FILENO, aviso, sizeof aviso - 1);
    (void)escrito;
    _Exit(2);
}

// ------------------------------------------------------------------ lienzos

static LienzoSombra *lienzo_nuevo(int ancho, int alto, int canales) {
    LienzoSombra *l = a_calloc(1, sizeof *l);
    if (!l) return NULL;
    l->ancho = ancho;
    l->alto = alto;
    l->canales = canales;
    l->datos = a_calloc((size_t)ancho * (size_t)alto * (size_t)canales, 1);
    if (!l->datos) {
        free(l);
        return NULL;
    }
    return l;
}

static void lienzo_libre(LienzoSombra *l) {
    if (!l) return;
    free(l->datos);
    free(l);
}

static void pixel(const LienzoSombra *l, int x, int y, int *r, int *g, int *b) {
    const unsigned char *p =
        l->datos + ((size_t)y * (size_t)l->ancho + (size_t)x) * (size_t)l->canales;
    if (l->canales == 1) {
        *r = *g = *b = p[0];
    } else {
        *r = p[0];
        *g = p[1];
        *b = p[2];
    }
}

static void comprobar_pixel(const LienzoSombra *l, int x, int y, int r, int g, int b,
                            int tol) {
    int pr, pg, pb;
    pixel(l, x, y, &pr, &pg, &pb);
    COMPROBAR(abs(pr - r) <= tol && abs(pg - g) <= tol && abs(pb - b) <= tol,
              "pixel (%d,%d) = (%d,%d,%d), se esperaba (%d,%d,%d) +-%d", x, y, pr, pg, pb,
              r, g, b, tol);
}

static void rellenar(LienzoSombra *l, unsigned char v) {
    memset(l->datos, v, (size_t)l->ancho * (size_t)l->alto * (size_t)l->canales);
}

static int lienzo_todo(const LienzoSombra *l, unsigned char v) {
    size_t n = (size_t)l->ancho * (size_t)l->alto * (size_t)l->canales;
    for (size_t i = 0; i < n; i++)
        if (l->datos[i] != v) return 0;
    return 1;
}

// Cuenta los píxeles que difieren entre dos lienzos en más que `tol`.
static void comparar_lienzos(const LienzoSombra *a, const LienzoSombra *b, int tol,
                             const char *que) {
    int distintos = 0, peor = 0;
    for (int y = 0; y < a->alto; y++) {
        for (int x = 0; x < a->ancho; x++) {
            int ra, ga, ba, rb, gb, bb;
            pixel(a, x, y, &ra, &ga, &ba);
            pixel(b, x, y, &rb, &gb, &bb);
            int d = abs(ra - rb);
            if (abs(ga - gb) > d) d = abs(ga - gb);
            if (abs(ba - bb) > d) d = abs(ba - bb);
            if (d > tol) {
                distintos++;
                if (d > peor) peor = d;
            }
        }
    }
    COMPROBAR(distintos == 0, "%s: %d píxeles con diferencia >%d (peor %d)", que, distintos,
              tol, peor);
}

// ------------------------------------------------------------------ funciones

typedef struct {
    int llamadas;
} CtxFn;

static void cuenta(void *ctx) {
    CtxFn *c = (CtxFn *)ctx;
    if (c) c->llamadas++;
}

// Tipos 2 y 3: t -> (t, 0, 1-t).
static void fn_rampa(void *ctx, const double *in, double *out) {
    cuenta(ctx);
    out[0] = in[0];
    out[1] = 0.0;
    out[2] = 1.0 - in[0];
}

// Tipo 1 suave: cuadrática leve con variación por celda de 16 px por debajo
// de la tolerancia de la celda (0,25/255 ≈ 0,00098 en el peor caso), así que
// el sombreado interpola por celdas. El error de la interpolación bilineal
// de esta cuadrática en una celda es ≈ 56,25 * 3e-7 ≈ 1,7e-5 (0,004 niveles),
// muy por debajo de la tolerancia de 2 niveles con la que se compara.
static void fn_suave(void *ctx, const double *in, double *out) {
    cuenta(ctx);
    out[0] = 0.30 + in[0] * 2.5e-5 + in[0] * in[0] * 3.0e-7;
    out[1] = 0.30 + in[1] * 2.5e-5 + in[1] * in[1] * 3.0e-7;
    out[2] = 0.5;
}

// Tipo 1 con salto en x = 40: las celdas que lo cruzan varían de 0 a 1 y el
// sombreado debe replegarse a evaluar píxel a píxel, sin difuminar el borde.
static void fn_salto(void *ctx, const double *in, double *out) {
    cuenta(ctx);
    double s = in[0] >= 40.0 ? 1.0 : 0.0;
    out[0] = s;
    out[1] = s;
    out[2] = s;
}

// Tipo 1 sobre el dominio [0 100]²: (x, y) -> (x/100, y/100, 0.5).
static void fn_cuadrado(void *ctx, const double *in, double *out) {
    cuenta(ctx);
    out[0] = in[0] / 100.0;
    out[1] = in[1] / 100.0;
    out[2] = 0.5;
}

// Un componente (gris) sobre el dominio [0 100]².
static void fn_gris(void *ctx, const double *in, double *out) {
    cuenta(ctx);
    out[0] = in[0] / 100.0;
}

// ------------------------------------------------------- referencia del tipo 1

static unsigned char ref_byte(float v) {
    if (!(v > 0.0f)) return 0;
    if (v >= 1.0f) return 255;
    return (unsigned char)(v * 255.0f + 0.5f);
}

static void ref_poner(LienzoSombra *l, int x, int y, const float rgb[3]) {
    unsigned char *p =
        l->datos + ((size_t)y * (size_t)l->ancho + (size_t)x) * (size_t)l->canales;
    if (l->canales == 1) {
        p[0] = ref_byte(0.299f * rgb[0] + 0.587f * rgb[1] + 0.114f * rgb[2]);
    } else {
        p[0] = ref_byte(rgb[0]);
        p[1] = ref_byte(rgb[1]);
        p[2] = ref_byte(rgb[2]);
        if (l->canales == 4) p[3] = 255;
    }
}

// Evaluación píxel a píxel del tipo 1 con matriz identidad: la referencia
// independiente de la vía por celdas del sombreado.
static void referencia_tipo1(LienzoSombra *esperado, const SombraDef *def, FuncEval fn) {
    double xmin = fmin(def->dominio[0], def->dominio[1]);
    double xmax = fmax(def->dominio[0], def->dominio[1]);
    double ymin = fmin(def->dominio[2], def->dominio[3]);
    double ymax = fmax(def->dominio[2], def->dominio[3]);
    double comp[SOMBRA_MAX_COMP];
    float rgb[3];
    for (int y = 0; y < esperado->alto; y++) {
        for (int x = 0; x < esperado->ancho; x++) {
            double px = x + 0.5, py = y + 0.5;
            if (px < xmin || px > xmax || py < ymin || py > ymax) continue;
            double in[2] = {px, py};
            fn(NULL, in, comp);
            if (!def->a_rgb && def->ncomp == 3) {
                for (int k = 0; k < 3; k++) {
                    float v = (float)comp[k];
                    rgb[k] = v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
                }
            } else {
                if (def->a_rgb) def->a_rgb(def->ctx_color, comp, rgb);
                else sombra_color_estandar((void *)(intptr_t)def->ncomp, comp, rgb);
                for (int k = 0; k < 3; k++) {
                    if (!(rgb[k] > 0.0f)) rgb[k] = 0.0f;
                    else if (rgb[k] > 1.0f) rgb[k] = 1.0f;
                }
            }
            ref_poner(esperado, x, y, rgb);
        }
    }
}

// ------------------------------------------------------------------ tipo 1

// Rejilla pequeña de 64x64 (celdas de 16x16). Con la función suave todas las
// celdas interpolan: 16 celdas x 9 sondeos = 144 llamadas, frente a las 4096
// de la evaluación píxel a píxel. Se exige la comparación completa con
// tolerancia de 2 niveles y que el número de llamadas delate la vía por
// celdas. Con el salto, las 4 celdas de la franja del salto se repliegan
// (9 sondeos + 256 píxeles cada una): 1168 llamadas en total.
static void prueba_tipo1_suave(void) {
    LienzoSombra *l = lienzo_nuevo(64, 64, 3);
    LienzoSombra *esp = lienzo_nuevo(64, 64, 3);
    COMPROBAR(l != NULL && esp != NULL, "tipo1 suave: lienzos");
    if (!l || !esp) {
        lienzo_libre(l);
        lienzo_libre(esp);
        return;
    }
    SombraDef def = {0};
    def.tipo = SOMBRA_FUNCION;
    def.dominio[0] = 0;
    def.dominio[1] = 64;
    def.dominio[2] = 0;
    def.dominio[3] = 64;
    def.ncomp = 3;
    CtxFn ctx = {0};
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 64, 64}, fn_suave,
                                 &ctx);
    COMPROBAR(est == A_OK, "tipo1 suave: devolvió %d", (int)est);
    COMPROBAR(ctx.llamadas > 0 && ctx.llamadas < 1000,
              "tipo1 suave: %d llamadas; la vía por celdas debería quedar muy por "
              "debajo de los 4096 píxeles",
              ctx.llamadas);
    rellenar(esp, 7);
    referencia_tipo1(esp, &def, fn_suave);
    comparar_lienzos(l, esp, 2, "tipo1 suave: celda contra píxel");
    lienzo_libre(l);
    lienzo_libre(esp);
}

static void prueba_tipo1_salto(void) {
    LienzoSombra *l = lienzo_nuevo(64, 64, 3);
    LienzoSombra *esp = lienzo_nuevo(64, 64, 3);
    COMPROBAR(l != NULL && esp != NULL, "tipo1 salto: lienzos");
    if (!l || !esp) {
        lienzo_libre(l);
        lienzo_libre(esp);
        return;
    }
    SombraDef def = {0};
    def.tipo = SOMBRA_FUNCION;
    def.dominio[0] = 0;
    def.dominio[1] = 64;
    def.dominio[2] = 0;
    def.dominio[3] = 64;
    def.ncomp = 3;
    CtxFn ctx = {0};
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 64, 64}, fn_salto,
                                 &ctx);
    COMPROBAR(est == A_OK, "tipo1 salto: devolvió %d", (int)est);
    COMPROBAR(ctx.llamadas >= 1000,
              "tipo1 salto: %d llamadas; las celdas del salto deberían replegarse a "
              "píxel a píxel",
              ctx.llamadas);
    // El borde del salto queda nítido: si se interpolara, habría grises
    // intermedios a uno y otro lado de x = 40.
    comprobar_pixel(l, 39, 10, 0, 0, 0, 0);
    comprobar_pixel(l, 40, 10, 255, 255, 255, 0);
    comprobar_pixel(l, 39, 63, 0, 0, 0, 0);
    comprobar_pixel(l, 40, 0, 255, 255, 255, 0);
    rellenar(esp, 7);
    referencia_tipo1(esp, &def, fn_salto);
    comparar_lienzos(l, esp, 1, "tipo1 salto: celda contra píxel");
    lienzo_libre(l);
    lienzo_libre(esp);
}

// Dominio invertido: el sombreado pliega los extremos, así que [100 0 100 0]
// y [100 0 0 100] dibujan lo mismo que [0 100 0 100], byte a byte. Dominio
// degenerado en x (ancho cero en x = 50,5): solo pinta la columna cuyo centro
// cae exactamente en el dominio. Dominio fuera del lienzo: no pinta nada.
static void prueba_tipo1_dominio(void) {
    LienzoSombra *normal = lienzo_nuevo(100, 100, 3);
    LienzoSombra *otro = lienzo_nuevo(100, 100, 3);
    COMPROBAR(normal != NULL && otro != NULL, "tipo1 dominio: lienzos");
    if (!normal || !otro) {
        lienzo_libre(normal);
        lienzo_libre(otro);
        return;
    }
    SombraDef def = {0};
    def.tipo = SOMBRA_FUNCION;
    def.ncomp = 3;
    double dom_norm[4] = {0, 100, 0, 100};
    double dom_inv[4] = {100, 0, 100, 0};
    double dom_mix[4] = {100, 0, 0, 100};
    memcpy(def.dominio, dom_norm, sizeof dom_norm);
    rellenar(normal, 7);
    AEstado est = sombra_dibujar(normal, &def, matriz_identidad(), (Rect){0, 0, 100, 100},
                                 fn_cuadrado, NULL);
    COMPROBAR(est == A_OK, "tipo1 dominio normal: devolvió %d", (int)est);
    memcpy(def.dominio, dom_inv, sizeof dom_inv);
    rellenar(otro, 7);
    est = sombra_dibujar(otro, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, fn_cuadrado,
                         NULL);
    COMPROBAR(est == A_OK, "tipo1 dominio invertido: devolvió %d", (int)est);
    COMPROBAR(memcmp(normal->datos, otro->datos, (size_t)100 * 100 * 3) == 0,
              "tipo1 dominio invertido en ambos ejes: la imagen difiere de la normal");
    comprobar_pixel(otro, 50, 50, 129, 129, 128, 2);
    memcpy(def.dominio, dom_mix, sizeof dom_mix);
    rellenar(otro, 7);
    est = sombra_dibujar(otro, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, fn_cuadrado,
                         NULL);
    COMPROBAR(est == A_OK && memcmp(normal->datos, otro->datos, (size_t)100 * 100 * 3) == 0,
              "tipo1 dominio invertido solo en x: est %d o imagen distinta", (int)est);

    // Degenerado: x0 == x1 == 50,5.
    double dom_deg[4] = {50.5, 50.5, 0, 100};
    memcpy(def.dominio, dom_deg, sizeof dom_deg);
    rellenar(otro, 7);
    est = sombra_dibujar(otro, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, fn_cuadrado,
                         NULL);
    COMPROBAR(est == A_OK, "tipo1 dominio degenerado: devolvió %d", (int)est);
    comprobar_pixel(otro, 50, 10, 129, 27, 128, 1);
    comprobar_pixel(otro, 50, 99, 129, 254, 128, 1);
    comprobar_pixel(otro, 49, 10, 7, 7, 7, 0);
    comprobar_pixel(otro, 51, 10, 7, 7, 7, 0);

    // Fuera del lienzo.
    double dom_fuera[4] = {200, 300, 200, 300};
    memcpy(def.dominio, dom_fuera, sizeof dom_fuera);
    rellenar(otro, 7);
    est = sombra_dibujar(otro, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, fn_cuadrado,
                         NULL);
    COMPROBAR(est == A_OK && lienzo_todo(otro, 7),
              "tipo1 dominio fuera: est %d o el lienzo se tocó", (int)est);
    lienzo_libre(normal);
    lienzo_libre(otro);
}

// ------------------------------------------------------------------ tipos 2 y 3

// Eje horizontal (20,10)-(100,10) en un lienzo de 120x20. Sin /Extend, los
// píxeles con el centro a cada lado del segmento quedan intactos; con
// /Extend se pintan con t recortado a 0 o a 1. El gradiente no decae en
// perpendicular: un píxel lejos del eje pero entre los extremos sí se pinta.
// Se repite con el eje vertical y con el eje degenerado (extremos iguales),
// que pinta t = 0 en todas partes.
static void prueba_tipo2_extend(void) {
    LienzoSombra *l = lienzo_nuevo(120, 20, 3);
    COMPROBAR(l != NULL, "tipo2: lienzo");
    if (!l) return;
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[0] = 20;
    def.coords[1] = 10;
    def.coords[2] = 100;
    def.coords[3] = 10;
    def.ncomp = 3;
    // [false false]
    rellenar(l, 7);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 120, 20}, fn_rampa,
                                 NULL);
    COMPROBAR(est == A_OK, "tipo2 sin extender: devolvió %d", (int)est);
    comprobar_pixel(l, 19, 10, 7, 7, 7, 0);      // t < 0: intacto
    comprobar_pixel(l, 0, 10, 7, 7, 7, 0);
    comprobar_pixel(l, 20, 10, 2, 0, 253, 1);    // t = 0,00625
    comprobar_pixel(l, 99, 10, 253, 0, 2, 1);    // t = 0,99375
    comprobar_pixel(l, 100, 10, 7, 7, 7, 0);     // t > 1: intacto
    comprobar_pixel(l, 119, 0, 7, 7, 7, 0);
    comprobar_pixel(l, 60, 0, 129, 0, 126, 1);   // lejos del eje, entre extremos
    comprobar_pixel(l, 60, 19, 129, 0, 126, 1);
    // [true true]
    def.extender[0] = 1;
    def.extender[1] = 1;
    rellenar(l, 7);
    est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 120, 20}, fn_rampa, NULL);
    COMPROBAR(est == A_OK, "tipo2 con extender: devolvió %d", (int)est);
    comprobar_pixel(l, 19, 10, 0, 0, 255, 0);    // t recortado a 0
    comprobar_pixel(l, 0, 0, 0, 0, 255, 0);
    comprobar_pixel(l, 20, 10, 2, 0, 253, 1);
    comprobar_pixel(l, 99, 10, 253, 0, 2, 1);
    comprobar_pixel(l, 100, 10, 255, 0, 0, 0);   // t recortado a 1
    comprobar_pixel(l, 119, 19, 255, 0, 0, 0);
    comprobar_pixel(l, 60, 0, 129, 0, 126, 1);

    // Eje vertical (50,20)-(50,100) en un lienzo de 100x120.
    LienzoSombra *v = lienzo_nuevo(100, 120, 3);
    COMPROBAR(v != NULL, "tipo2 vertical: lienzo");
    if (!v) {
        lienzo_libre(l);
        return;
    }
    SombraDef dv = {0};
    dv.tipo = SOMBRA_AXIAL;
    dv.coords[0] = 50;
    dv.coords[1] = 20;
    dv.coords[2] = 50;
    dv.coords[3] = 100;
    dv.ncomp = 3;
    rellenar(v, 7);
    est = sombra_dibujar(v, &dv, matriz_identidad(), (Rect){0, 0, 100, 120}, fn_rampa, NULL);
    COMPROBAR(est == A_OK, "tipo2 vertical sin extender: devolvió %d", (int)est);
    comprobar_pixel(v, 50, 19, 7, 7, 7, 0);
    comprobar_pixel(v, 50, 110, 7, 7, 7, 0);
    comprobar_pixel(v, 50, 60, 129, 0, 126, 1);
    comprobar_pixel(v, 0, 60, 129, 0, 126, 1);
    dv.extender[0] = 1;
    dv.extender[1] = 1;
    rellenar(v, 7);
    est = sombra_dibujar(v, &dv, matriz_identidad(), (Rect){0, 0, 100, 120}, fn_rampa, NULL);
    COMPROBAR(est == A_OK, "tipo2 vertical con extender: devolvió %d", (int)est);
    comprobar_pixel(v, 50, 19, 0, 0, 255, 0);
    comprobar_pixel(v, 50, 110, 255, 0, 0, 0);
    lienzo_libre(v);

    // Eje degenerado: los dos extremos coinciden y t vale 0 en todas partes,
    // con o sin /Extend.
    SombraDef deg = {0};
    deg.tipo = SOMBRA_AXIAL;
    deg.coords[0] = 50;
    deg.coords[1] = 50;
    deg.coords[2] = 50;
    deg.coords[3] = 50;
    deg.ncomp = 3;
    rellenar(l, 9);
    est = sombra_dibujar(l, &deg, matriz_identidad(), (Rect){0, 0, 120, 20}, fn_rampa, NULL);
    COMPROBAR(est == A_OK, "tipo2 eje degenerado: devolvió %d", (int)est);
    comprobar_pixel(l, 0, 0, 0, 0, 255, 0);
    comprobar_pixel(l, 119, 19, 0, 0, 255, 0);
    lienzo_libre(l);
}

// Concéntrico (50,50,r=0)-(50,50,r=50): fuera del círculo grande manda
// /Extend. Cono desplazado (20,25,5)-(80,25,25): por detrás del primer
// círculo manda extender[0] si hay raíz con radio no negativo; más atrás no
// hay raíz ninguna y el píxel queda intacto en ambos modos. Fuera del flanco
// del cono tampoco hay raíz y queda intacto en ambos modos. Y dos círculos
// de radio cero se comportan como el axial.
static void prueba_tipo3_extend(void) {
    LienzoSombra *l = lienzo_nuevo(100, 100, 3);
    COMPROBAR(l != NULL, "tipo3: lienzo");
    if (!l) return;
    SombraDef def = {0};
    def.tipo = SOMBRA_RADIAL;
    def.coords[0] = 50;
    def.coords[1] = 50;
    def.coords[2] = 0;
    def.coords[3] = 50;
    def.coords[4] = 50;
    def.coords[5] = 50;
    def.ncomp = 3;
    rellenar(l, 7);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, fn_rampa,
                                 NULL);
    COMPROBAR(est == A_OK, "tipo3 concéntrico sin extender: devolvió %d", (int)est);
    comprobar_pixel(l, 0, 0, 7, 7, 7, 0);        // t = 1,4: intacto
    comprobar_pixel(l, 99, 99, 7, 7, 7, 0);
    comprobar_pixel(l, 50, 50, 4, 0, 251, 1);    // distancia 0,707: t = 0,0141
    comprobar_pixel(l, 99, 50, 252, 0, 3, 1);    // distancia 49,5: t = 0,99
    def.extender[0] = 1;
    def.extender[1] = 1;
    rellenar(l, 7);
    est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, fn_rampa, NULL);
    COMPROBAR(est == A_OK, "tipo3 concéntrico con extender: devolvió %d", (int)est);
    comprobar_pixel(l, 0, 0, 255, 0, 0, 0);      // t recortado a 1
    comprobar_pixel(l, 99, 99, 255, 0, 0, 0);
    comprobar_pixel(l, 50, 50, 4, 0, 251, 1);
    comprobar_pixel(l, 99, 50, 252, 0, 3, 1);
    lienzo_libre(l);

    // Cono desplazado en un lienzo de 120x50.
    LienzoSombra *c = lienzo_nuevo(120, 50, 3);
    COMPROBAR(c != NULL, "tipo3 cono: lienzo");
    if (!c) return;
    SombraDef cono = {0};
    cono.tipo = SOMBRA_RADIAL;
    cono.coords[0] = 20;
    cono.coords[1] = 25;
    cono.coords[2] = 5;
    cono.coords[3] = 80;
    cono.coords[4] = 25;
    cono.coords[5] = 25;
    cono.ncomp = 3;
    rellenar(c, 7);
    est = sombra_dibujar(c, &cono, matriz_identidad(), (Rect){0, 0, 120, 50}, fn_rampa, NULL);
    COMPROBAR(est == A_OK, "tipo3 cono sin extender: devolvió %d", (int)est);
    comprobar_pixel(c, 10, 25, 7, 7, 7, 0);      // por detrás: t ≈ -0,114
    comprobar_pixel(c, 119, 25, 7, 7, 7, 0);     // más allá del final: t > 1
    comprobar_pixel(c, 0, 25, 7, 7, 7, 0);       // sin raíz con radio >= 0
    comprobar_pixel(c, 50, 0, 7, 7, 7, 0);       // fuera del flanco: sin raíz
    comprobar_pixel(c, 50, 10, 185, 0, 70, 2);   // dentro del cono, t ≈ 0,726
    {
        int r, g, b;
        pixel(c, 26, 25, &r, &g, &b);
        COMPROBAR(r != 7 || g != 7 || b != 7, "tipo3 cono: (26,25) debería pintarse");
    }
    cono.extender[0] = 1;
    cono.extender[1] = 1;
    rellenar(c, 7);
    est = sombra_dibujar(c, &cono, matriz_identidad(), (Rect){0, 0, 120, 50}, fn_rampa, NULL);
    COMPROBAR(est == A_OK, "tipo3 cono con extender: devolvió %d", (int)est);
    comprobar_pixel(c, 10, 25, 0, 0, 255, 0);    // t recortado a 0
    comprobar_pixel(c, 119, 25, 255, 0, 0, 0);   // t recortado a 1
    comprobar_pixel(c, 0, 25, 7, 7, 7, 0);       // sigue sin raíz: intacto
    comprobar_pixel(c, 50, 0, 7, 7, 7, 0);       // sigue fuera del cono: intacto
    comprobar_pixel(c, 50, 10, 185, 0, 70, 2);
    lienzo_libre(c);

    // Dos círculos de radio cero: el axial disfrazado de radial.
    LienzoSombra *ax = lienzo_nuevo(120, 60, 3);
    COMPROBAR(ax != NULL, "tipo3 axial: lienzo");
    if (!ax) return;
    SombraDef d3 = {0};
    d3.tipo = SOMBRA_RADIAL;
    d3.coords[0] = 20;
    d3.coords[1] = 30;
    d3.coords[2] = 0;
    d3.coords[3] = 100;
    d3.coords[4] = 30;
    d3.coords[5] = 0;
    d3.ncomp = 3;
    rellenar(ax, 7);
    est = sombra_dibujar(ax, &d3, matriz_identidad(), (Rect){0, 0, 120, 60}, fn_rampa, NULL);
    COMPROBAR(est == A_OK, "tipo3 de radios cero sin extender: devolvió %d", (int)est);
    comprobar_pixel(ax, 10, 30, 7, 7, 7, 0);
    comprobar_pixel(ax, 60, 0, 129, 0, 126, 1);
    d3.extender[0] = 1;
    d3.extender[1] = 1;
    rellenar(ax, 7);
    est = sombra_dibujar(ax, &d3, matriz_identidad(), (Rect){0, 0, 120, 60}, fn_rampa, NULL);
    COMPROBAR(est == A_OK, "tipo3 de radios cero con extender: devolvió %d", (int)est);
    comprobar_pixel(ax, 10, 30, 0, 0, 255, 0);
    comprobar_pixel(ax, 60, 0, 129, 0, 126, 1);
    lienzo_libre(ax);
}

// ------------------------------------------------------------------ flujo de bits

typedef struct {
    unsigned char datos[4096];
    size_t bits;
} FlujoBits;

static void flujo_init(FlujoBits *f) {
    memset(f, 0, sizeof *f);
}

static void flujo_bits(FlujoBits *f, unsigned valor, int n) {
    for (int i = n - 1; i >= 0; i--) {
        if ((valor >> i) & 1u)
            f->datos[f->bits / 8] |= (unsigned char)(0x80u >> (f->bits % 8));
        f->bits++;
    }
}

static size_t flujo_bytes(const FlujoBits *f) {
    return (f->bits + 7) / 8;
}

static void flujo_alinear(FlujoBits *f) {
    while (f->bits % 8 != 0) flujo_bits(f, 0, 1);
}

// Vértice de malla con los valores ya en crudo (sin decodificar).
typedef struct {
    unsigned x, y, r, g, b;
} Vertice;

static void construir_malla(FlujoBits *f, const Vertice *v, int filas, int columnas, int bc,
                            int bm, int alinear) {
    for (int fila = 0; fila < filas; fila++) {
        for (int col = 0; col < columnas; col++) {
            const Vertice *vt = &v[fila * columnas + col];
            flujo_bits(f, vt->x, bc);
            flujo_bits(f, vt->y, bc);
            flujo_bits(f, vt->r, bm);
            flujo_bits(f, vt->g, bm);
            flujo_bits(f, vt->b, bm);
        }
        if (alinear) flujo_alinear(f);
    }
}

static const double DEC_0_65535[10] = {0, 65535, 0, 65535, 0, 1, 0, 1, 0, 1};
static const double DEC_0_100[10] = {0, 100, 0, 100, 0, 1, 0, 1, 0, 1};
static const double DEC_0_255[10] = {0, 255, 0, 255, 0, 1, 0, 1, 0, 1};

static SombraDef def_tipo5(const FlujoBits *f, int bc, int bm, int columnas, int alinear,
                           const double *dec) {
    SombraDef def = {0};
    def.tipo = SOMBRA_MALLA_RETICULA;
    def.ncomp = 3;
    def.datos = f->datos;
    def.datos_len = flujo_bytes(f);
    def.bits_coord = bc;
    def.bits_comp = bm;
    def.bits_flag = 0;
    def.columnas = columnas;
    def.alinear_filas = alinear;
    memcpy(def.decode, dec, 10 * sizeof(double));
    return def;
}

// ------------------------------------------------------------------ tipo 5

// Malla de 2x3 con coordenada de 16 bits (decodificada de 0 a 65535, así que
// el crudo ya es la coordenada en píxeles). Cada fila tiene un color puro y
// el color no depende de x: la interpolación es lineal en y y debe dar lo
// mismo en el borde izquierdo, en el derecho y en el centro de cada banda.
// Tolerancia de 2 niveles: las aritméticas del rasterizador y de este cálculo
// a mano difieren como mucho en redondeos.
static void prueba_tipo5_lineal(void) {
    static const Vertice verts[6] = {
        {0, 0, 0, 0, 0},       {100, 0, 0, 0, 0},
        {0, 50, 255, 0, 0},    {100, 50, 255, 0, 0},
        {0, 100, 255, 255, 255}, {100, 100, 255, 255, 255},
    };
    FlujoBits f;
    flujo_init(&f);
    construir_malla(&f, verts, 3, 2, 16, 8, 1);
    LienzoSombra *l = lienzo_nuevo(100, 100, 3);
    COMPROBAR(l != NULL, "tipo5 lineal: lienzo");
    if (!l) return;
    SombraDef def = def_tipo5(&f, 16, 8, 2, 1, DEC_0_65535);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL,
                                 NULL);
    COMPROBAR(est == A_OK, "tipo5 lineal: devolvió %d", (int)est);
    comprobar_pixel(l, 0, 0, 3, 0, 0, 2);        // borde superior, y = 0,01
    comprobar_pixel(l, 50, 0, 3, 0, 0, 2);
    comprobar_pixel(l, 0, 25, 130, 0, 0, 2);     // banda 1, fracción 0,51
    comprobar_pixel(l, 99, 25, 130, 0, 0, 2);     // mismo color en el borde derecho
    comprobar_pixel(l, 0, 49, 252, 0, 0, 2);     // fracción 0,99
    comprobar_pixel(l, 99, 49, 252, 0, 0, 2);
    comprobar_pixel(l, 0, 50, 255, 3, 3, 2);     // banda 2, fracción 0,01
    comprobar_pixel(l, 99, 50, 255, 3, 3, 2);
    comprobar_pixel(l, 50, 74, 255, 125, 125, 2);  // fracción 0,49
    comprobar_pixel(l, 50, 99, 255, 252, 252, 2);  // borde inferior, fracción 0,99
    lienzo_libre(l);
}

// Malla de 2x4 plegada sobre sí misma: las filas van a y = 0, 100, 0, 100 con
// colores negro, rojo, verde y azul. Cada banda posterior repinta la misma
// plaza que la anterior, así que en el interior debe mandar la última cara
// (verde arriba, azul abajo). Si ganara la primera, (50,10) sería casi rojo
// en vez de casi verde. Las filas de 8 bits ocupan 112 bits, múltiplo de 8,
// así que el mismo flujo vale con alineación y sin ella, byte a byte. Se
// repite con 5 bits por componente y filas que hay que rellenar hasta el
// byte, y dos dibujos idénticos deben coincidir byte a byte.
static void prueba_tipo5_pliegue(void) {
    static const Vertice verts[8] = {
        {0, 0, 0, 0, 0},       {100, 0, 0, 0, 0},
        {0, 100, 255, 0, 0},   {100, 100, 255, 0, 0},
        {0, 0, 0, 255, 0},     {100, 0, 0, 255, 0},
        {0, 100, 0, 0, 255},   {100, 100, 0, 0, 255},
    };
    FlujoBits f;
    flujo_init(&f);
    construir_malla(&f, verts, 4, 2, 16, 8, 1);
    LienzoSombra *a = lienzo_nuevo(100, 100, 3);
    LienzoSombra *b = lienzo_nuevo(100, 100, 3);
    LienzoSombra *d = lienzo_nuevo(100, 100, 3);
    COMPROBAR(a != NULL && b != NULL && d != NULL, "tipo5 pliegue: lienzos");
    if (!a || !b || !d) {
        lienzo_libre(a);
        lienzo_libre(b);
        lienzo_libre(d);
        return;
    }
    SombraDef def = def_tipo5(&f, 16, 8, 2, 1, DEC_0_65535);
    AEstado est = sombra_dibujar(a, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL,
                                 NULL);
    COMPROBAR(est == A_OK, "tipo5 pliegue: devolvió %d", (int)est);
    comprobar_pixel(a, 50, 10, 0, 228, 27, 3);
    comprobar_pixel(a, 50, 50, 0, 126, 129, 3);
    comprobar_pixel(a, 50, 90, 0, 24, 231, 3);
    comprobar_pixel(a, 0, 50, 0, 126, 129, 3);
    comprobar_pixel(a, 99, 10, 0, 228, 27, 3);
    {
        int r, g, bl;
        pixel(a, 50, 10, &r, &g, &bl);
        COMPROBAR(g > r + 100 && bl < 60,
                  "tipo5 pliegue: (50,10) = (%d,%d,%d); debía mandar la última "
                  "cara (verde a azul), no la primera (negro a rojo)",
                  r, g, bl);
    }
    // Sin alineación de filas: el mismo flujo, porque cada fila ya era
    // múltiplo del byte.
    SombraDef def_sin = def_tipo5(&f, 16, 8, 2, 0, DEC_0_65535);
    est = sombra_dibujar(b, &def_sin, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo5 pliegue sin alinear: devolvió %d", (int)est);
    COMPROBAR(memcmp(a->datos, b->datos, (size_t)100 * 100 * 3) == 0,
              "tipo5 pliegue: alinear o no no debería cambiar nada con filas de "
              "112 bits");
    // Repetir el dibujo: determinismo byte a byte.
    est = sombra_dibujar(d, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK && memcmp(a->datos, d->datos, (size_t)100 * 100 * 3) == 0,
              "tipo5 pliegue: dos dibujos idénticos difieren (est %d)", (int)est);
    lienzo_libre(a);
    lienzo_libre(b);
    lienzo_libre(d);

    // La misma plaza plegada con 5 bits por componente: cada fila son 94
    // bits y hay que rellenar 2 hasta el byte. Los colores decodificados de
    // 0 y 31 coinciden con los de 0 y 255.
    static const Vertice verts5[8] = {
        {0, 0, 0, 0, 0},     {100, 0, 0, 0, 0},
        {0, 100, 31, 0, 0},  {100, 100, 31, 0, 0},
        {0, 0, 0, 31, 0},    {100, 0, 0, 31, 0},
        {0, 100, 0, 0, 31},  {100, 100, 0, 0, 31},
    };
    FlujoBits f5;
    flujo_init(&f5);
    construir_malla(&f5, verts5, 4, 2, 16, 5, 1);
    LienzoSombra *c = lienzo_nuevo(100, 100, 3);
    COMPROBAR(c != NULL, "tipo5 pliegue de 5 bits: lienzo");
    if (!c) return;
    SombraDef def5 = def_tipo5(&f5, 16, 5, 2, 1, DEC_0_65535);
    est = sombra_dibujar(c, &def5, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo5 pliegue de 5 bits: devolvió %d", (int)est);
    comprobar_pixel(c, 50, 10, 0, 228, 27, 4);
    comprobar_pixel(c, 50, 50, 0, 126, 129, 4);
    lienzo_libre(c);
}

// Una sola celda 2x2 en los extremos válidos de bits: coordenada de 32 bits
// con componente de 16, y coordenada de 16 con componente de 1. En los dos
// casos el campo de color de la segunda cara es conocido y (75,25) y (25,75)
// salen simétricos.
static void prueba_tipo5_bits_extremos(void) {
    static const Vertice verts32[4] = {
        {0, 0, 0, 0, 0},
        {4294967295u, 0, 65535, 0, 0},
        {0, 4294967295u, 0, 65535, 0},
        {4294967295u, 4294967295u, 65535, 65535, 65535},
    };
    FlujoBits f;
    flujo_init(&f);
    construir_malla(&f, verts32, 2, 2, 32, 16, 1);
    LienzoSombra *l = lienzo_nuevo(100, 100, 3);
    COMPROBAR(l != NULL, "tipo5 de 32/16 bits: lienzo");
    if (!l) return;
    SombraDef def = def_tipo5(&f, 32, 16, 2, 1, DEC_0_100);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL,
                                 NULL);
    COMPROBAR(est == A_OK, "tipo5 de 32/16 bits: devolvió %d", (int)est);
    comprobar_pixel(l, 75, 25, 193, 65, 3, 3);
    comprobar_pixel(l, 25, 75, 65, 193, 3, 3);
    lienzo_libre(l);

    static const Vertice verts1[4] = {
        {0, 0, 0, 0, 0},
        {65535, 0, 1, 0, 0},
        {0, 65535, 0, 1, 0},
        {65535, 65535, 1, 1, 1},
    };
    FlujoBits f1;
    flujo_init(&f1);
    construir_malla(&f1, verts1, 2, 2, 16, 1, 1);
    LienzoSombra *m = lienzo_nuevo(100, 100, 3);
    COMPROBAR(m != NULL, "tipo5 de 16/1 bits: lienzo");
    if (!m) return;
    SombraDef def1 = def_tipo5(&f1, 16, 1, 2, 1, DEC_0_100);
    est = sombra_dibujar(m, &def1, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo5 de 16/1 bits: devolvió %d", (int)est);
    comprobar_pixel(m, 75, 25, 193, 65, 3, 3);
    comprobar_pixel(m, 25, 75, 65, 193, 3, 3);
    lienzo_libre(m);
}

// ------------------------------------------------------------------ canales

// El mismo sombreado axial en lienzos de 1, 3 y 4 canales: el de 1 guarda la
// luminancia 0,299R + 0,587G + 0,114B, el de 4 pone alfa 255 donde pinta y
// conserva el alfa previo donde no pinta. El pliegue de la malla en 1 y 4
// canales y el tipo 1 en 1 canal con 1 y 3 componentes.
static void prueba_canales(void) {
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[1] = 5;
    def.coords[2] = 100;
    def.coords[3] = 5;
    def.ncomp = 3;

    LienzoSombra *rgb = lienzo_nuevo(100, 10, 3);
    LienzoSombra *gris = lienzo_nuevo(100, 10, 1);
    LienzoSombra *rgba = lienzo_nuevo(120, 10, 4);
    COMPROBAR(rgb != NULL && gris != NULL && rgba != NULL, "canales: lienzos");
    if (!rgb || !gris || !rgba) {
        lienzo_libre(rgb);
        lienzo_libre(gris);
        lienzo_libre(rgba);
        return;
    }
    def.extender[0] = 1;
    def.extender[1] = 1;
    AEstado est = sombra_dibujar(rgb, &def, matriz_identidad(), (Rect){0, 0, 100, 10},
                                 fn_rampa, NULL);
    COMPROBAR(est == A_OK, "canales 3: devolvió %d", (int)est);
    comprobar_pixel(rgb, 50, 5, 129, 0, 126, 1);
    comprobar_pixel(rgb, 0, 5, 1, 0, 254, 1);

    rellenar(gris, 7);
    est = sombra_dibujar(gris, &def, matriz_identidad(), (Rect){0, 0, 100, 10}, fn_rampa,
                         NULL);
    COMPROBAR(est == A_OK, "canales 1: devolvió %d", (int)est);
    {
        int r, g, b;
        pixel(gris, 50, 5, &r, &g, &b);
        COMPROBAR(abs(r - 53) <= 1, "canales 1: (50,5) = %d, se esperaba 53", r);
        pixel(gris, 0, 5, &r, &g, &b);
        COMPROBAR(abs(r - 29) <= 1, "canales 1: (0,5) = %d, se esperaba 29", r);
    }

    // En 4 canales sin extender en el segundo extremo: lo pintado lleva alfa
    // 255 y lo que queda fuera conserva el 9 previo.
    def.extender[0] = 0;
    def.extender[1] = 0;
    rellenar(rgba, 9);
    est = sombra_dibujar(rgba, &def, matriz_identidad(), (Rect){0, 0, 120, 10}, fn_rampa,
                         NULL);
    COMPROBAR(est == A_OK, "canales 4: devolvió %d", (int)est);
    comprobar_pixel(rgba, 50, 5, 129, 0, 126, 1);
    comprobar_pixel(rgba, 110, 5, 9, 9, 9, 0);
    {
        size_t dentro = ((size_t)5 * 120 + 50) * 4 + 3;
        size_t fuera = ((size_t)5 * 120 + 110) * 4 + 3;
        COMPROBAR(rgba->datos[dentro] == 255, "canales 4: alfa pintado = %d",
                  rgba->datos[dentro]);
        COMPROBAR(rgba->datos[fuera] == 9, "canales 4: alfa intacto = %d",
                  rgba->datos[fuera]);
    }
    lienzo_libre(rgb);
    lienzo_libre(gris);
    lienzo_libre(rgba);

    // El pliegue del tipo 5 en 1 y en 4 canales.
    static const Vertice verts[8] = {
        {0, 0, 0, 0, 0},     {100, 0, 0, 0, 0},     {0, 100, 255, 0, 0},
        {100, 100, 255, 0, 0}, {0, 0, 0, 255, 0},   {100, 0, 0, 255, 0},
        {0, 100, 0, 0, 255}, {100, 100, 0, 0, 255},
    };
    FlujoBits f;
    flujo_init(&f);
    construir_malla(&f, verts, 4, 2, 16, 8, 1);
    SombraDef def5 = def_tipo5(&f, 16, 8, 2, 1, DEC_0_65535);
    LienzoSombra *m1 = lienzo_nuevo(100, 100, 1);
    LienzoSombra *m4 = lienzo_nuevo(100, 100, 4);
    COMPROBAR(m1 != NULL && m4 != NULL, "canales de malla: lienzos");
    if (!m1 || !m4) {
        lienzo_libre(m1);
        lienzo_libre(m4);
        return;
    }
    est = sombra_dibujar(m1, &def5, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "canales 1 de malla: devolvió %d", (int)est);
    {
        int r, g, b;
        pixel(m1, 50, 10, &r, &g, &b);
        COMPROBAR(abs(r - 137) <= 2, "canales 1 de malla: (50,10) = %d, se esperaba 137",
                  r);
    }
    est = sombra_dibujar(m4, &def5, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "canales 4 de malla: devolvió %d", (int)est);
    comprobar_pixel(m4, 50, 10, 0, 228, 27, 3);
    {
        size_t dentro = ((size_t)10 * 100 + 50) * 4 + 3;
        COMPROBAR(m4->datos[dentro] == 255, "canales 4 de malla: alfa = %d",
                  m4->datos[dentro]);
    }
    lienzo_libre(m1);
    lienzo_libre(m4);

    // Tipo 1 en 1 canal, con 3 componentes y con 1.
    LienzoSombra *t1 = lienzo_nuevo(20, 20, 1);
    COMPROBAR(t1 != NULL, "canales de tipo 1: lienzo");
    if (!t1) return;
    SombraDef d1 = {0};
    d1.tipo = SOMBRA_FUNCION;
    d1.dominio[1] = 100;
    d1.dominio[3] = 100;
    d1.ncomp = 3;
    est = sombra_dibujar(t1, &d1, matriz_identidad(), (Rect){0, 0, 20, 20}, fn_cuadrado,
                         NULL);
    COMPROBAR(est == A_OK, "canales 1 de tipo 1 (3 comp.): devolvió %d", (int)est);
    {
        int r, g, b;
        pixel(t1, 10, 10, &r, &g, &b);
        COMPROBAR(abs(r - 23) <= 1, "canales 1 de tipo 1 (3 comp.): (10,10) = %d", r);
    }
    d1.ncomp = 1;
    rellenar(t1, 7);
    est = sombra_dibujar(t1, &d1, matriz_identidad(), (Rect){0, 0, 20, 20}, fn_gris, NULL);
    COMPROBAR(est == A_OK, "canales 1 de tipo 1 (1 comp.): devolvió %d", (int)est);
    {
        int r, g, b;
        pixel(t1, 10, 10, &r, &g, &b);
        COMPROBAR(abs(r - 27) <= 1, "canales 1 de tipo 1 (1 comp.): (10,10) = %d", r);
    }
    lienzo_libre(t1);
}

// ------------------------------------------------------------------ degenerados

// Matriz singular o no finita en los cuatro caminos: no se pinta nada y no es
// un error. En el tipo 5 los vértices colapsan o quedan en NaN y los
// triángulos se descartan enteros.
static void prueba_matrices_degeneradas(void) {
    LienzoSombra *l = lienzo_nuevo(20, 20, 3);
    COMPROBAR(l != NULL, "matrices degeneradas: lienzo");
    if (!l) return;
    static const Matriz matrices[] = {
        {0, 0, 0, 0, 0, 0},
        {1, 0, 0, 0, 3, 4},
        {1, 2, 2, 4, 0, 0},
        {NAN, 0, 0, 1, 0, 0},
        {0, INFINITY, 0, 1, 0, 0},
    };
    SombraDef d2 = {0};
    d2.tipo = SOMBRA_AXIAL;
    d2.coords[2] = 20;
    d2.extender[0] = 1;
    d2.extender[1] = 1;
    d2.ncomp = 3;
    for (size_t i = 0; i < sizeof matrices / sizeof matrices[0]; i++) {
        rellenar(l, 7);
        AEstado est = sombra_dibujar(l, &d2, matrices[i], (Rect){0, 0, 20, 20}, fn_rampa,
                                     NULL);
        COMPROBAR(est == A_OK && lienzo_todo(l, 7),
                  "matriz %zu en tipo 2: est %d o lienzo tocado", i, (int)est);
    }
    SombraDef d1 = {0};
    d1.tipo = SOMBRA_FUNCION;
    d1.dominio[1] = 20;
    d1.dominio[3] = 20;
    d1.ncomp = 3;
    static const size_t unas[3] = {0, 2, 3};
    for (size_t k = 0; k < sizeof unas / sizeof unas[0]; k++) {
        size_t i = unas[k];
        rellenar(l, 7);
        AEstado est = sombra_dibujar(l, &d1, matrices[i], (Rect){0, 0, 20, 20}, fn_cuadrado,
                                     NULL);
        COMPROBAR(est == A_OK && lienzo_todo(l, 7),
                  "matriz %zu en tipo 1: est %d o lienzo tocado", i, (int)est);
    }
    SombraDef d3 = {0};
    d3.tipo = SOMBRA_RADIAL;
    d3.coords[0] = 10;
    d3.coords[1] = 10;
    d3.coords[3] = 10;
    d3.coords[4] = 10;
    d3.coords[5] = 10;
    d3.ncomp = 3;
    for (size_t k = 0; k < 2; k++) {
        size_t i = unas[k];
        rellenar(l, 7);
        AEstado est = sombra_dibujar(l, &d3, matrices[i], (Rect){0, 0, 20, 20}, fn_rampa,
                                     NULL);
        COMPROBAR(est == A_OK && lienzo_todo(l, 7),
                  "matriz %zu en tipo 3: est %d o lienzo tocado", i, (int)est);
    }
    // Radios degenerados del tipo 3: dos círculos iguales de radio 5 (ningún
    // centro de píxel cae a distancia exacta 5) y dos de radio cero en el
    // mismo centro (el axial sin eje). Ni una cosa ni la otra pinta ni cae.
    SombraDef dr = {0};
    dr.tipo = SOMBRA_RADIAL;
    dr.coords[0] = 10;
    dr.coords[1] = 10;
    dr.coords[2] = 5;
    dr.coords[3] = 10;
    dr.coords[4] = 10;
    dr.coords[5] = 5;
    dr.extender[0] = 1;
    dr.extender[1] = 1;
    dr.ncomp = 3;
    rellenar(l, 7);
    AEstado est = sombra_dibujar(l, &dr, matriz_identidad(), (Rect){0, 0, 20, 20}, fn_rampa,
                                 NULL);
    COMPROBAR(est == A_OK && lienzo_todo(l, 7),
              "tipo3 radios iguales: est %d o lienzo tocado", (int)est);
    dr.coords[2] = 0;
    dr.coords[5] = 0;
    rellenar(l, 7);
    est = sombra_dibujar(l, &dr, matriz_identidad(), (Rect){0, 0, 20, 20}, fn_rampa, NULL);
    COMPROBAR(est == A_OK && lienzo_todo(l, 7),
              "tipo3 radios cero en el mismo centro: est %d o lienzo tocado", (int)est);

    // Tipo 5 con la matriz a cero y con NaN: los vértices colapsan o quedan
    // invalidados y no se pinta nada.
    static const Vertice verts[8] = {
        {0, 0, 0, 0, 0},     {100, 0, 0, 0, 0},     {0, 100, 255, 0, 0},
        {100, 100, 255, 0, 0}, {0, 0, 0, 255, 0},   {100, 0, 0, 255, 0},
        {0, 100, 0, 0, 255}, {100, 100, 0, 0, 255},
    };
    FlujoBits f;
    flujo_init(&f);
    construir_malla(&f, verts, 4, 2, 16, 8, 1);
    SombraDef d5 = def_tipo5(&f, 16, 8, 2, 1, DEC_0_65535);
    static const size_t unas5[2] = {0, 3};
    for (size_t k = 0; k < 2; k++) {
        size_t i = unas5[k];
        rellenar(l, 7);
        est = sombra_dibujar(l, &d5, matrices[i], (Rect){0, 0, 20, 20}, NULL, NULL);
        COMPROBAR(est == A_OK && lienzo_todo(l, 7),
                  "matriz %zu en tipo 5: est %d o lienzo tocado", i, (int)est);
    }
    lienzo_libre(l);
}

// Bits por componente y columnas fuera de rango en el tipo 5, y el flujo
// truncado en los tipos 4, 5, 6 y 7: error de formato sin tocar el lienzo en
// el tipo 5; los demás conservan lo ya leído y devuelven A_OK.
static void prueba_bits_y_truncados(void) {
    static const Vertice verts2x2[4] = {
        {0, 0, 0, 0, 0},
        {65535, 0, 255, 0, 0},
        {0, 65535, 0, 255, 0},
        {65535, 65535, 255, 255, 255},
    };
    FlujoBits f;
    flujo_init(&f);
    construir_malla(&f, verts2x2, 2, 2, 16, 8, 1);
    LienzoSombra *l = lienzo_nuevo(20, 20, 3);
    COMPROBAR(l != NULL, "bits raros: lienzo");
    if (!l) return;
    for (int caso = 0; caso < 13; caso++) {
        SombraDef def = def_tipo5(&f, 16, 8, 2, 1, DEC_0_65535);
        const char *que = "";
        switch (caso) {
        case 0: def.bits_coord = 0; que = "bits_coord 0"; break;
        case 1: def.bits_coord = 33; que = "bits_coord 33"; break;
        case 2: def.bits_comp = 0; que = "bits_comp 0"; break;
        case 3: def.bits_comp = 17; que = "bits_comp 17"; break;
        case 4: def.bits_flag = 9; que = "bits_flag 9"; break;
        case 5: def.bits_flag = -1; que = "bits_flag -1"; break;
        case 6: def.columnas = 1; que = "columnas 1"; break;
        case 7: def.columnas = 0; que = "columnas 0"; break;
        case 8: def.ncomp = 0; que = "ncomp 0"; break;
        case 9: def.ncomp = 33; que = "ncomp 33"; break;
        case 10: def.datos = NULL; que = "datos NULL"; break;
        case 11: def.datos_len = 0; que = "datos_len 0"; break;
        default: def.datos_len = 1; que = "datos_len 1 (una fila no cabe)"; break;
        }
        rellenar(l, 7);
        AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 20, 20}, NULL,
                                     NULL);
        COMPROBAR(est == A_ERR_FORMATO && lienzo_todo(l, 7),
                  "tipo5 %s: est %d, se esperaba %d y el lienzo intacto", que, (int)est,
                  (int)A_ERR_FORMATO);
    }
    lienzo_libre(l);

    // Tipo 5 truncado a mitad de la segunda fila: con una sola fila leída no
    // hay pares que pintar y el resultado es A_OK con el lienzo intacto.
    // Truncado tras dos filas completas: la banda plegada ya pintada queda.
    static const Vertice pliegue[8] = {
        {0, 0, 0, 0, 0},     {100, 0, 0, 0, 0},     {0, 100, 255, 0, 0},
        {100, 100, 255, 0, 0}, {0, 0, 0, 255, 0},   {100, 0, 0, 255, 0},
        {0, 100, 0, 0, 255}, {100, 100, 0, 0, 255},
    };
    FlujoBits fp;
    flujo_init(&fp);
    construir_malla(&fp, pliegue, 4, 2, 16, 8, 1);
    LienzoSombra *grande = lienzo_nuevo(100, 100, 3);
    COMPROBAR(grande != NULL, "truncado tipo5: lienzo");
    if (!grande) return;
    SombraDef dp = def_tipo5(&fp, 16, 8, 2, 1, DEC_0_65535);
    dp.datos_len = 20;  // 160 bits: una fila (112) y media
    rellenar(grande, 7);
    AEstado est = sombra_dibujar(grande, &dp, matriz_identidad(), (Rect){0, 0, 100, 100},
                                 NULL, NULL);
    COMPROBAR(est == A_OK && lienzo_todo(grande, 7),
              "tipo5 truncado a 20 bytes: est %d o lienzo tocado", (int)est);
    dp.datos_len = 30;  // 240 bits: dos filas completas (224) y un resto
    rellenar(grande, 7);
    est = sombra_dibujar(grande, &dp, matriz_identidad(), (Rect){0, 0, 100, 100}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo5 truncado a 30 bytes: devolvió %d", (int)est);
    {
        int r, g, b;
        pixel(grande, 50, 50, &r, &g, &b);
        COMPROBAR(r > 100 && g > 100 && b <= 1,
                  "tipo5 truncado a 30 bytes: (50,50) = (%d,%d,%d); se esperaba la "
                  "banda rojo-verde ya leída",
                  r, g, b);
    }
    lienzo_libre(grande);

    // Tipos 4, 6 y 7 truncados: conservan lo leído y devuelven A_OK. Los
    // bits raros de esos tipos sí son error de formato.
    FlujoBits f4;
    flujo_init(&f4);
    for (int i = 0; i < 6; i++) {
        flujo_bits(&f4, 0, 2);
        flujo_bits(&f4, (unsigned)(i * 37), 8);
        flujo_bits(&f4, (unsigned)(i * 53), 8);
        flujo_bits(&f4, 200, 8);
        flujo_bits(&f4, 100, 8);
        flujo_bits(&f4, 50, 8);
    }
    SombraDef d4 = {0};
    d4.tipo = SOMBRA_MALLA_LIBRE;
    d4.ncomp = 3;
    d4.datos = f4.datos;
    d4.datos_len = 4;
    d4.bits_coord = 8;
    d4.bits_comp = 8;
    d4.bits_flag = 2;
    memcpy(d4.decode, DEC_0_255, 10 * sizeof(double));
    LienzoSombra *peq = lienzo_nuevo(20, 20, 3);
    COMPROBAR(peq != NULL, "truncado tipo4: lienzo");
    if (!peq) return;
    est = sombra_dibujar(peq, &d4, matriz_identidad(), (Rect){0, 0, 20, 20}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo4 truncado: devolvió %d", (int)est);
    d4.bits_flag = 1;
    rellenar(peq, 7);
    est = sombra_dibujar(peq, &d4, matriz_identidad(), (Rect){0, 0, 20, 20}, NULL, NULL);
    COMPROBAR(est == A_ERR_FORMATO && lienzo_todo(peq, 7),
              "tipo4 bits_flag 1: est %d o lienzo tocado", (int)est);

    FlujoBits f6;
    flujo_init(&f6);
    for (int i = 0; i < 12; i++) {
        flujo_bits(&f6, 0, 2);
        flujo_bits(&f6, (unsigned)((i * 21) % 256), 8);
        flujo_bits(&f6, (unsigned)((i * 29) % 256), 8);
        flujo_bits(&f6, 128, 8);
        flujo_bits(&f6, 128, 8);
        flujo_bits(&f6, 128, 8);
    }
    SombraDef d6 = {0};
    d6.tipo = SOMBRA_PARCHE_COONS;
    d6.ncomp = 3;
    d6.datos = f6.datos;
    d6.datos_len = 10;
    d6.bits_coord = 8;
    d6.bits_comp = 8;
    d6.bits_flag = 2;
    d6.vertices_parche = 12;
    memcpy(d6.decode, DEC_0_255, 10 * sizeof(double));
    est = sombra_dibujar(peq, &d6, matriz_identidad(), (Rect){0, 0, 20, 20}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo6 truncado: devolvió %d", (int)est);
    d6.datos_len = flujo_bytes(&f6);
    d6.vertices_parche = 16;
    rellenar(peq, 7);
    est = sombra_dibujar(peq, &d6, matriz_identidad(), (Rect){0, 0, 20, 20}, NULL, NULL);
    COMPROBAR(est == A_ERR_FORMATO && lienzo_todo(peq, 7),
              "tipo6 vertices_parche 16: est %d o lienzo tocado", (int)est);

    FlujoBits f7;
    flujo_init(&f7);
    for (int i = 0; i < 16; i++) {
        flujo_bits(&f7, 0, 2);
        flujo_bits(&f7, (unsigned)((i * 17) % 256), 8);
        flujo_bits(&f7, (unsigned)((i * 31) % 256), 8);
        flujo_bits(&f7, 128, 8);
        flujo_bits(&f7, 128, 8);
        flujo_bits(&f7, 128, 8);
    }
    SombraDef d7 = {0};
    d7.tipo = SOMBRA_PARCHE_TENSOR;
    d7.ncomp = 3;
    d7.datos = f7.datos;
    d7.datos_len = 10;
    d7.bits_coord = 8;
    d7.bits_comp = 8;
    d7.bits_flag = 2;
    d7.vertices_parche = 16;
    memcpy(d7.decode, DEC_0_255, 10 * sizeof(double));
    est = sombra_dibujar(peq, &d7, matriz_identidad(), (Rect){0, 0, 20, 20}, NULL, NULL);
    COMPROBAR(est == A_OK, "tipo7 truncado: devolvió %d", (int)est);
    d7.datos_len = flujo_bytes(&f7);
    d7.vertices_parche = 12;
    rellenar(peq, 7);
    est = sombra_dibujar(peq, &d7, matriz_identidad(), (Rect){0, 0, 20, 20}, NULL, NULL);
    COMPROBAR(est == A_ERR_FORMATO && lienzo_todo(peq, 7),
              "tipo7 vertices_parche 12: est %d o lienzo tocado", (int)est);
    lienzo_libre(peq);
}

// Errores de la API y del lienzo: definición nula o de tipo inválido, función
// ausente en los tipos 1 a 3, componentes fuera de rango, lienzo sin canales
// válidos o sin datos, y recortes vacíos o invertidos. Todo es error de
// formato o A_OK sin pintar, nunca una caída. El recorte parcial sí pinta
// solo dentro del recorte.
static void prueba_errores(void) {
    LienzoSombra *l = lienzo_nuevo(100, 10, 3);
    COMPROBAR(l != NULL, "errores: lienzo");
    if (!l) return;
    SombraDef def = {0};
    def.tipo = SOMBRA_AXIAL;
    def.coords[2] = 100;
    def.extender[0] = 1;
    def.extender[1] = 1;
    def.ncomp = 3;
    COMPROBAR(sombra_dibujar(l, NULL, matriz_identidad(), (Rect){0, 0, 100, 10}, fn_rampa,
                             NULL) == A_ERR_FORMATO,
              "sin definición debería fallar");
    def.tipo = (SombraTipo)99;
    rellenar(l, 7);
    COMPROBAR(sombra_dibujar(l, &def, matriz_identidad(), (Rect){0, 0, 100, 10}, fn_rampa,
                             NULL) == A_ERR_FORMATO && lienzo_todo(l, 7),
              "tipo 99 debería fallar sin tocar el lienzo");
    COMPROBAR(sombra_preparar(&def) == NULL, "preparar un tipo 99 debería dar NULL");
    def.tipo = (SombraTipo)0;
    COMPROBAR(sombra_preparar(&def) == NULL, "preparar un tipo 0 debería dar NULL");
    COMPROBAR(sombra_preparar(NULL) == NULL, "preparar NULL debería dar NULL");
    COMPROBAR(sombra_pintar(l, NULL, matriz_identidad(), (Rect){0, 0, 100, 10}, fn_rampa,
                            NULL) == A_ERR_FORMATO,
              "pintar un sombreado nulo debería fallar");
    sombra_destruir(NULL);  // no debe caer

    // Sin función en los tipos 1, 2 y 3.
    static const SombraTipo funcionales[3] = {SOMBRA_FUNCION, SOMBRA_AXIAL, SOMBRA_RADIAL};
    for (int i = 0; i < 3; i++) {
        SombraDef df = {0};
        df.tipo = funcionales[i];
        df.ncomp = 3;
        df.dominio[1] = 100;
        df.dominio[3] = 100;
        df.coords[2] = 100;
        df.coords[5] = 100;
        rellenar(l, 7);
        AEstado est = sombra_dibujar(l, &df, matriz_identidad(), (Rect){0, 0, 100, 10}, NULL,
                                     NULL);
        COMPROBAR(est == A_ERR_FORMATO && lienzo_todo(l, 7),
                  "tipo %d sin función: est %d o lienzo tocado", (int)funcionales[i],
                  (int)est);
    }

    // Componentes fuera de rango en el tipo 1 y el tipo 2.
    SombraDef dn = {0};
    dn.tipo = SOMBRA_FUNCION;
    dn.dominio[1] = 100;
    dn.dominio[3] = 100;
    static const int ncomp_malos[2] = {0, 33};
    for (int i = 0; i < 2; i++) {
        dn.ncomp = ncomp_malos[i];
        rellenar(l, 7);
        AEstado est = sombra_dibujar(l, &dn, matriz_identidad(), (Rect){0, 0, 100, 10},
                                     fn_cuadrado, NULL);
        COMPROBAR(est == A_ERR_FORMATO && lienzo_todo(l, 7),
                  "tipo1 ncomp %d: est %d o lienzo tocado", ncomp_malos[i], (int)est);
    }
    SombraDef d2n = {0};
    d2n.tipo = SOMBRA_AXIAL;
    d2n.coords[2] = 100;
    d2n.ncomp = 0;
    rellenar(l, 7);
    COMPROBAR(sombra_dibujar(l, &d2n, matriz_identidad(), (Rect){0, 0, 100, 10}, fn_rampa,
                             NULL) == A_ERR_FORMATO && lienzo_todo(l, 7),
              "tipo2 ncomp 0 debería fallar sin tocar el lienzo");

    // Lienzos inválidos: se construyen a mano para no reservar tamaños raros.
    unsigned char bufer[256] = {0};
    def.tipo = SOMBRA_AXIAL;
    static const int canales_malos[4] = {0, 2, 5, -1};
    for (int i = 0; i < 4; i++) {
        LienzoSombra malo = {10, 10, canales_malos[i], bufer};
        AEstado est = sombra_dibujar(&malo, &def, matriz_identidad(), (Rect){0, 0, 10, 10},
                                     fn_rampa, NULL);
        COMPROBAR(est == A_ERR_FORMATO, "canales %d: est %d", canales_malos[i], (int)est);
    }
    {
        LienzoSombra sin_datos = {10, 10, 3, NULL};
        LienzoSombra sin_ancho = {0, 10, 3, bufer};
        LienzoSombra sin_alto = {10, 0, 3, bufer};
        COMPROBAR(sombra_dibujar(&sin_datos, &def, matriz_identidad(), (Rect){0, 0, 10, 10},
                                 fn_rampa, NULL) == A_ERR_FORMATO,
                  "lienzo sin datos debería fallar");
        COMPROBAR(sombra_dibujar(&sin_ancho, &def, matriz_identidad(), (Rect){0, 0, 10, 10},
                                 fn_rampa, NULL) == A_ERR_FORMATO,
                  "lienzo sin ancho debería fallar");
        COMPROBAR(sombra_dibujar(&sin_alto, &def, matriz_identidad(), (Rect){0, 0, 10, 10},
                                 fn_rampa, NULL) == A_ERR_FORMATO,
                  "lienzo sin alto debería fallar");
    }

    // Recortes vacíos, invertidos o fuera: A_OK y lienzo intacto. El parcial
    // pinta solo hasta su borde derecho.
    def.coords[1] = 5;
    def.coords[3] = 5;
    rellenar(l, 7);
    AEstado est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){50, 50, 10, 10}, fn_rampa,
                                 NULL);
    COMPROBAR(est == A_OK && lienzo_todo(l, 7),
              "recorte invertido: est %d o lienzo tocado", (int)est);
    est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){500, 500, 600, 600}, fn_rampa,
                         NULL);
    COMPROBAR(est == A_OK && lienzo_todo(l, 7),
              "recorte fuera del lienzo: est %d o lienzo tocado", (int)est);
    est = sombra_dibujar(l, &def, matriz_identidad(), (Rect){-50, -50, 60, 60}, fn_rampa,
                         NULL);
    COMPROBAR(est == A_OK, "recorte parcial: devolvió %d", (int)est);
    comprobar_pixel(l, 59, 5, 152, 0, 103, 1);
    comprobar_pixel(l, 60, 5, 7, 7, 7, 0);
    lienzo_libre(l);

    // Preparar y pintar con matriz singular a través de la copia preparada:
    // el mismo no-op que por la vía directa.
    LienzoSombra *p = lienzo_nuevo(20, 20, 3);
    COMPROBAR(p != NULL, "errores: lienzo del preparado");
    if (!p) return;
    SombraDef da = {0};
    da.tipo = SOMBRA_AXIAL;
    da.coords[2] = 20;
    da.extender[0] = 1;
    da.extender[1] = 1;
    da.ncomp = 3;
    Sombra *s = sombra_preparar(&da);
    COMPROBAR(s != NULL, "preparar un axial válido debería dar sombreado");
    if (s) {
        rellenar(p, 7);
        Matriz singular = {0, 0, 0, 0, 0, 0};
        est = sombra_pintar(p, s, singular, (Rect){0, 0, 20, 20}, fn_rampa, NULL);
        COMPROBAR(est == A_OK && lienzo_todo(p, 7),
                  "preparado con matriz singular: est %d o lienzo tocado", (int)est);
        sombra_destruir(s);
    }
    lienzo_libre(p);
}

// ------------------------------------------------------------------ main

typedef void (*FuncionPrueba)(void);

static void ejecutar(const char *nombre, FuncionPrueba fn) {
    double t0 = ahora();
    fn();
    double dt = ahora() - t0;
    printf("%-40s %8.2f ms\n", nombre, dt * 1000.0);
    COMPROBAR(dt < 5.0, "%s tarda %.2f s (tope 5 s)", nombre, dt);
}

int main(void) {
    (void)signal(SIGALRM, al_agotarse);
    alarm(20);

    printf("Prueba de estrés de los sombreados de Anacleto\n");
    ejecutar("tipo1 suave contra píxel", prueba_tipo1_suave);
    ejecutar("tipo1 con salto contra píxel", prueba_tipo1_salto);
    ejecutar("tipo1 dominio invertido y degenerado", prueba_tipo1_dominio);
    ejecutar("tipo2 extend", prueba_tipo2_extend);
    ejecutar("tipo3 extend y cono", prueba_tipo3_extend);
    ejecutar("tipo5 2xN interpolación en bordes", prueba_tipo5_lineal);
    ejecutar("tipo5 pliegue y alineación", prueba_tipo5_pliegue);
    ejecutar("tipo5 bits extremos 32/16 y 16/1", prueba_tipo5_bits_extremos);
    ejecutar("canales 1, 3 y 4", prueba_canales);
    ejecutar("matrices degeneradas", prueba_matrices_degeneradas);
    ejecutar("bits raros y flujos truncados", prueba_bits_y_truncados);
    ejecutar("errores de API, lienzo y recorte", prueba_errores);

    alarm(0);
    if (fallos) {
        printf("sombra estrés: %d comprobaciones, %d fallos\n", comprobaciones, fallos);
        return 1;
    }
    printf("sombra estrés: %d comprobaciones, todo correcto\n", comprobaciones);
    return 0;
}

// ------------------------------------------------------------------ cobertura
//
// Casos cubiertos:
//   - Tipo 1 de 64x64 contra una referencia píxel a píxel independiente
//     (tolerancia de 2 niveles con la función suave cuadrática, que toma la
//     vía por celdas, y de 1 nivel con el salto en x = 40, que se repliega a
//     píxel a píxel; el número de llamadas del evaluador distingue ambas
//     vías y el borde del salto se comprueba nítido).
//   - Tipo 1 con dominio invertido en uno o los dos ejes (imagen idéntica a
//     la normal), dominio degenerado en x = 50,5 (solo la columna exacta) y
//     dominio fuera del lienzo (sin pintar).
//   - Tipo 2 con /Extend [false false] y [true true] en eje horizontal y
//     vertical: fuera de cada extremo intacto o recortado, dentro pintado
//     también lejos del eje; eje degenerado con t = 0 en todas partes.
//   - Tipo 3 concéntrico con ambos /Extend; cono desplazado por detrás del
//     ápice (con raíz: recorta o queda intacto según extender[0]; sin raíz
//     con radio no negativo, intacto en ambos modos), más allá del final y
//     fuera del flanco (sin raíz, intacto en ambos modos); radios cero como
//     axial.
//   - Tipo 5 de 2x3 con coordenada de 16 bits: interpolación lineal en y
//     igual en borde izquierdo, derecho y centro, y en los bordes superior
//     e inferior. Tipo 5 de 2x4 plegado (negro→rojo bajo verde→azul): gana
//     la última cara en interiores y bordes, con 8 bits por componente
//     alineado y sin alinear (mismo flujo, byte a byte), con 5 bits y filas
//     rellenadas al byte, y dos dibujos idénticos byte a byte. Bits
//     extremos válidos 32/16 y 16/1 en una celda 2x2 con dos píxeles
//     conocidos.
//   - Lienzos de 1, 3 y 4 canales con el mismo axial (luminancia, alfa 255
//     pintado e intacto fuera), el pliegue de la malla en 1 y 4 canales, y
//     el tipo 1 en 1 canal con 1 y 3 componentes.
//   - Matriz singular, de determinante cero con traslación y no finita
//     (NaN e infinito) en tipos 1, 2, 3 y 5: A_OK sin pintar. Radios
//     degenerados del tipo 3 sin pintar.
//   - Tipo 5 con bits_coord 0 y 33, bits_comp 0 y 17, bits_flag 9 y -1,
//     columnas 0 y 1, ncomp 0 y 33, datos NULL, longitud 0 y longitud
//     insuficiente para una fila: A_ERR_FORMATO y lienzo intacto. Flujo del
//     tipo 5 truncado a 20 bytes (una fila: A_OK intacto) y a 30 bytes
//     (dos filas: la banda leída queda pintada). Tipos 4, 6 y 7 truncados:
//     A_OK conservando lo leído; bits_flag 1 en el tipo 4 y
//     vertices_parche cambiado en los tipos 6 y 7: A_ERR_FORMATO intacto.
//   - Sin definición, tipo inválido (0 y 99, también al preparar), sombreado
//     nulo al pintar, destruir NULL, sin función en los tipos 1 a 3, ncomp
//     fuera de rango en los tipos 1 y 2, lienzos con 0, 2, 5 y -1 canales, sin
//     datos, sin ancho o sin alto: error de formato sin caer. Recorte
//     invertido y fuera del lienzo: A_OK intacto; recorte parcial: solo
//     pinta dentro.
//   - Cada sección acotada a 5 s y la prueba entera con un vigilante
//     SIGALRM de 20 s que la corta con aviso en vez de colgarla.
//
// Sin verificar aquí:
//   - La interpolación de los parches de los tipos 6 y 7 ni la de la malla
//     libre del tipo 4 más allá de truncados y bits: eso lo cubre
//     test_sombra.c.
//   - Mallas de más de 2 columnas, pliegues cuyos píxeles de la diagonal
//     quedan con cobertura parcial entre caras distintas, /Decode
//     invertido en mallas y coordenadas de malla que salen del lienzo en el
//     2xN (solo se usa la identidad): el color en píxeles de diagonal con
//     mezcla entre caras no se contrasta con una referencia.
//   - Conversión de color propia (a_rgb) y mallas con otros números de
//     componentes (1, 2 o 4): el tipo 1 con 1 componente sí se dibuja; las
//     mallas van siempre con 3.
//   - Recorte parcial en mallas (solo se prueba en funcionales) y lienzos
//     con paso de fila: LienzoSombra no lleva paso.
//   - Memoria agotada a mitad de un dibujo ni uso concurrente del mismo
//     sombreado desde varios hilos: el módulo no usa hilos y aquí no se
//     fuerza malloc a fallar.
//   - Rendimiento frente a la arena: solo hay topes de tiempo por sección y
//     el vigilante; ningún tiempo se compara con el de otro lector.
