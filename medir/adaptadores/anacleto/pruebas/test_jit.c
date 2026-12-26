// Pruebas del módulo JIT de Anacleto (src/jit.c).
//
// Un main sin frameworks: devuelve 0 si todo pasa y 1 si algo falla.
//
// Cubre la aritmética y los operadores de pila (dup, exch, pop, copy, index y
// roll, con j arriba, vueltas negativas y la ventana de la sombra recortada),
// las comparaciones, if/ifelse (también con la caché de registros llena), las
// funciones matemáticas, el paso de Mandelbrot (un tramo repetido que debe
// compilarse como bucle) contra una referencia en C con entradas deterministas
// y aleatorias de semilla fija, el punto fijo de los conocidos en un bucle,
// programas aleatorios comparando el JIT con el intérprete, funciones inválidas,
// los errores del PLRM (división por cero, dominio, bitshift) y los de pila en
// ejecución. Si jit_disponible() es 0 se omite todo lo que necesita código
// nativo y se prueba solo el intérprete.
//
// Se compila junto con src/jit.c y con ANACLETO_PRUEBAS definido (expone el
// intérprete de respaldo y jit_bucles):
//
//   cc -std=c11 -Wall -Wextra -O2 -I include -I src -DANACLETO_PRUEBAS \
//      src/jit.c pruebas/test_jit.c -o test_jit -lm

#ifndef ANACLETO_PRUEBAS
#define ANACLETO_PRUEBAS 1
#endif

#include "jit.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// ------------------------------------------------------------------ utilidades

static int fallos;

static void fallo(int linea, const char *que) {
    fallos++;
    printf("FALLO (línea %d): %s\n", linea, que);
}

#define EXIGIR(cond, que)                    \
    do {                                     \
        if (!(cond)) fallo(__LINE__, (que));  \
    } while (0)

// Igualdad de resultados: NaN con NaN cuenta como igual y el resto se compara
// con tolerancia relativa (el JIT y el intérprete deben dar lo mismo salvo
// redondeos).
static int igual(double a, double b) {
    if (a == b) return 1;
    if (isnan(a) && isnan(b)) return 1;
    double m = fmax(fabs(a), fabs(b));
    if (m < 1.0) m = 1.0;
    return fabs(a - b) <= 1e-9 * m;
}

// Añade texto a un buffer con su terminador; si no cabe, no hace nada (los
// buffers de estas pruebas sobran).
static void anexar(char *dst, size_t tam, size_t *n, const char *s) {
    size_t l = strlen(s);
    if (*n + l + 1 > tam) return;
    memcpy(dst + *n, s, l + 1);
    *n += l;
}

// Evalúa el programa con el JIT si la arquitectura lo tiene y con el intérprete
// si no. Devuelve 0 si va bien y -1 si no compila o falla en ejecución.
static int evaluar(const char *programa, const double *entrada, int nin, double *salida, int nout) {
    size_t n = strlen(programa);
    if (jit_disponible()) {
        JitFunc *f = jit_compilar((const uint8_t *)programa, n);
        if (!f) return -1;
        int r = jit_eval(f, entrada, nin, salida, nout);
        jit_libre(f);
        return r;
    }
    return jit_interpretar((const uint8_t *)programa, n, entrada, nin, salida, nout);
}

// Exige un único resultado.
static void una(const char *programa, double esperado) {
    double s = 0;
    EXIGIR(evaluar(programa, NULL, 0, &s, 1) == 0 && igual(s, esperado), programa);
}

// Exige una entrada y un único resultado.
static void con_entrada(const char *programa, const double *entrada, int nin, double esperado) {
    double s = 0;
    EXIGIR(evaluar(programa, entrada, nin, &s, 1) == 0 && igual(s, esperado), programa);
}

// Exige que los nout valores de arriba de la pila sean los esperados.
static void varios(const char *programa, int nout, const double *esperado) {
    double s[8] = {0};
    int bien = nout <= 8 && evaluar(programa, NULL, 0, s, nout) == 0;
    for (int i = 0; i < nout && bien; i++) bien = igual(s[i], esperado[i]);
    EXIGIR(bien, programa);
}

// Generador de semilla fija (xorshift32): mismas entradas en cada ejecución.
static uint32_t azar(uint32_t *estado) {
    uint32_t x = *estado;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *estado = x;
    return x;
}

// Valor en [-1, 1).
static double aleatorio(uint32_t *estado) {
    return (double)azar(estado) / 2147483648.0 - 1.0;
}

// ------------------------------------------------------------------ aritmética

static void prueba_aritmetica(void) {
    una("{ 2 3 add }", 5.0);
    una("{ 7 2 sub }", 5.0);
    una("{ 6 7 mul }", 42.0);
    una("{ 1 2 div }", 0.5);
    una("{ 7 2 idiv }", 3.0);
    una("{ -7 2 idiv }", -3.0);  // el entero trunca hacia cero
    una("{ 7 2 mod }", 1.0);
    una("{ -7 2 mod }", -1.0);
    una("{ 6 neg }", -6.0);
    una("{ -3.5 abs }", 3.5);
    una("{ 2.3 ceiling }", 3.0);
    una("{ 2.7 floor }", 2.0);
    una("{ 2.5 round }", 3.0);
    una("{ -2.7 truncate }", -2.0);
    una("{ 9 sqrt }", 3.0);
    una("{ 3.9 cvi }", 3.0);
    una("{ 3 cvr }", 3.0);
    una("{ 2 10 exp }", 1024.0);
    una("{ 100 ln }", log(100.0));
    una("{ 100 log }", 2.0);
    una("{ 30 sin }", 0.5);
    una("{ 60 cos }", 0.5);
    una("{ 1 1 atan }", 45.0);
    una("{ 3 4 atan }", atan2(3.0, 4.0) * (180.0 / 3.14159265358979323846));
    una("{ -1 1 atan }", 315.0);
    una("{ -1 -1 atan }", 225.0);
    una("{ 5 3 and }", 1.0);
    una("{ 5 3 or }", 7.0);
    una("{ 5 3 xor }", 6.0);
    una("{ 5 not }", -6.0);    // sobre enteros, complemento a nivel de bits
    una("{ true not }", 0.0);  // sobre booleanos, negación lógica
    una("{ 1 3 bitshift }", 8.0);
    una("{ 8 -1 bitshift }", 4.0);
    una("{ true }", 1.0);
    una("{ false }", 0.0);
    // Cadenas que llenan la caché de registros: la operación se hace en su sitio.
    una("{ 1 2 3 add add }", 6.0);
    una("{ 1 2 3 4 5 add add add add }", 15.0);
    una("{ 6 2 3 div div }", 9.0);
    una("{ 7 2 5 sub sub }", 10.0);
    una("{ 1 2 neg add }", -1.0);
    una("{ 2 dup mul dup mul }", 16.0);
    una("{ 2 dup mul neg }", -4.0);
}

// ------------------------------------------------------------------ comparaciones

static void prueba_comparaciones(void) {
    una("{ 3 2 eq }", 0.0);
    una("{ 3 3 eq }", 1.0);
    una("{ 3 2 ne }", 1.0);
    una("{ 3 3 ne }", 0.0);
    una("{ 3 2 gt }", 1.0);
    una("{ 2 3 gt }", 0.0);
    una("{ 3 3 ge }", 1.0);
    una("{ 2 3 ge }", 0.0);
    una("{ 2 3 lt }", 1.0);
    una("{ 3 3 lt }", 0.0);
    una("{ 3 3 le }", 1.0);
    una("{ 4 3 le }", 0.0);
}

// ------------------------------------------------------------------ pila

static void prueba_pila(void) {
    varios("{ 5 dup }", 2, (const double[]){5, 5});
    varios("{ 1 2 exch }", 2, (const double[]){2, 1});
    varios("{ 1 2 pop }", 1, (const double[]){1});
    varios("{ 7 8 2 copy }", 4, (const double[]){7, 8, 7, 8});
    varios("{ 1 2 3 0 index }", 4, (const double[]){1, 2, 3, 3});
    varios("{ 1 2 3 2 index }", 4, (const double[]){1, 2, 3, 1});
    varios("{ 1 2 3 3 1 roll }", 3, (const double[]){3, 1, 2});
    varios("{ 1 2 3 3 -1 roll }", 3, (const double[]){2, 3, 1});
    varios("{ 1 2 3 4 4 2 roll }", 4, (const double[]){3, 4, 1, 2});
    // j arriba (n j roll), con ventana menor que la pila y j fuera de [0, n).
    varios("{ 1 2 3 4 3 1 roll }", 4, (const double[]){1, 4, 2, 3});
    varios("{ 1 2 3 4 4 -2 roll }", 4, (const double[]){3, 4, 1, 2});
    varios("{ 1 2 3 3 0 roll }", 3, (const double[]){1, 2, 3});
    varios("{ 1 2 3 3 3 roll }", 3, (const double[]){1, 2, 3});
    varios("{ 1 2 3 3 5 roll }", 3, (const double[]){2, 3, 1});  // 5 % 3 = 2
}

// ------------------------------------------------------------------ roll recortado

// La sombra solo sigue las 64 ranuras de arriba: con un roll de más elementos
// la ventana se recorta y el destino debe calcularse con el desplazamiento
// real dentro de la ventana. Con 70 1 roll la cima vuelve a ser 69; el dup y el
// index la usan como operando, así que si el índice de ventana recortada la
// dejara desconocida no compilaría.
static void prueba_roll_recortado(void) {
    char programa[1024];
    size_t n = 0;
    anexar(programa, sizeof programa, &n, "{ ");
    for (int i = 1; i <= 70; i++) {
        char numero[8];
        snprintf(numero, sizeof numero, "%d ", i);
        anexar(programa, sizeof programa, &n, numero);
    }
    anexar(programa, sizeof programa, &n, "70 1 roll dup index }");
    varios(programa, 2, (const double[]){69, 70});
    if (jit_disponible()) {
        JitFunc *f = jit_compilar((const uint8_t *)programa, strlen(programa));
        EXIGIR(f != NULL, "el roll recortado conserva los conocidos de la cima");
        if (f) jit_libre(f);
    }
}

// ------------------------------------------------------------------ sombra tras encoger
//
// La sombra es circular (64 ranuras): tras subir a 100 y bajar a 30, la ranura
// de la posición 26 todavía tiene el valor guardado en la 90. `3 index` lee la
// 26 y `copy` usa lo leído como operando: si la ranura se reutilizara, el copy
// de 91 elementos compilaría. La posición absoluta debe invalidarla.
static void prueba_sombra_encogida(void) {
    char programa[2048];
    size_t n = 0;
    anexar(programa, sizeof programa, &n, "{ ");
    for (int i = 1; i <= 100; i++) {
        char numero[8];
        snprintf(numero, sizeof numero, "%d ", i);
        anexar(programa, sizeof programa, &n, numero);
    }
    for (int i = 0; i < 70; i++) anexar(programa, sizeof programa, &n, "pop ");
    anexar(programa, sizeof programa, &n, "3 index copy }");
    size_t largo = strlen(programa);
    double s = 0;
    EXIGIR(jit_interpretar((const uint8_t *)programa, largo, NULL, 0, &s, 1) == 0 && igual(s, 30.0),
           "el intérprete ejecuta el index tras encoger la pila");
    if (jit_disponible()) {
        EXIGIR(jit_compilar((const uint8_t *)programa, largo) == NULL,
               "la sombra no reutiliza una ranura de otra posición");
    }
}

// ------------------------------------------------------------------ if/ifelse

static void prueba_control(void) {
    una("{ 7 0 { 1 add } if }", 7.0);  // falso: no ejecuta
    una("{ 7 1 { 1 add } if }", 8.0);  // verdadero
    una("{ 7 2 { 1 add } if }", 8.0);  // cualquier valor distinto de 0 es cierto
    una("{ 1 0.5 gt { 10 } { 20 } ifelse }", 10.0);
    una("{ 0 0.5 gt { 10 } { 20 } ifelse }", 20.0);
    con_entrada("{ 0 gt { 1 } { -1 } ifelse }", (const double[]){3}, 1, 1.0);
    con_entrada("{ 0 gt { 1 } { -1 } ifelse }", (const double[]){-3}, 1, -1.0);
    una("{ 1 { 2 { 10 } { 20 } ifelse } { 30 } ifelse }", 10.0);
    una("{ 0 { 2 { 10 } { 20 } ifelse } { 30 } ifelse }", 30.0);
}

// ------------------------------------------------------------------ if/ifelse con caché
//
// Ramas que empiezan o acaban con la caché de registros llena, anidamientos y
// roll dentro de una rama. Se compara con el intérprete (que es la definición
// del dibujo) y con el valor esperado.

static void control(const char *programa, int nout, const double *esperado) {
    size_t n = strlen(programa);
    double a[8] = {0}, b[8] = {0};
    int ra = jit_interpretar((const uint8_t *)programa, n, NULL, 0, a, nout);
    int bien = ra == 0 && nout <= 8;
    for (int i = 0; i < nout && bien; i++) bien = igual(a[i], esperado[i]);
    EXIGIR(bien, programa);
    if (!jit_disponible()) return;
    JitFunc *f = jit_compilar((const uint8_t *)programa, n);
    EXIGIR(f != NULL, programa);
    if (!f) return;
    int rb = jit_eval(f, NULL, 0, b, nout);
    jit_libre(f);
    EXIGIR(rb == 0, programa);
    if (rb == 0)
        for (int i = 0; i < nout; i++) EXIGIR(igual(a[i], b[i]), programa);
}

static void prueba_if_cache(void) {
    // La rama empieza con dos valores en la caché y deja otro encima.
    control("{ 10 20 1 { 3 add } if }", 2, (const double[]){10, 23});
    control("{ 10 20 0 { 3 add } if }", 2, (const double[]){10, 20});
    control("{ 10 20 1 { 2 mul 5 sub } { 7 add } ifelse }", 2, (const double[]){10, 35});
    control("{ 10 20 0 { 2 mul 5 sub } { 7 add } ifelse }", 2, (const double[]){10, 27});
    // La pila ya está cargada al entrar en el if.
    control("{ 1 2 3 1 { 4 add } if }", 2, (const double[]){2, 7});
    control("{ 1 2 3 0 { 4 add } if }", 3, (const double[]){1, 2, 3});
    control("{ 1 2 3 1 { 5 6 add pop } if }", 3, (const double[]){1, 2, 3});
    // Anidados.
    control("{ 5 1 { 2 { 10 add } { 100 add } ifelse } if }", 1, (const double[]){15});
    control("{ 5 0 { 2 { 10 add } { 100 add } ifelse } if }", 1, (const double[]){5});
    control("{ 1 2 1 { 0 { 7 mul } { 9 mul } ifelse } { 3 add } ifelse }", 2, (const double[]){1, 18});
    // roll dentro de una rama.
    control("{ 1 2 3 4 1 { 3 1 roll } if }", 4, (const double[]){1, 4, 2, 3});
    control("{ 1 2 3 4 0 { 3 1 roll } { 4 2 roll } ifelse }", 4, (const double[]){3, 4, 1, 2});
}

// ------------------------------------------------------------------ Mandelbrot
//
// El programa mantiene [x y zr zi] y aplica MANDEL_PASOS veces el mismo paso,
// así que el JIT debe reconocer el tramo repetido como bucle. La referencia en
// C hace exactamente la misma cuenta.

#define MANDEL_PASOS 8

static const char *const MANDEL_PASO =
    "2 copy dup mul exch dup mul add 4 lt "
    "{ 2 copy mul 2 mul 3 index add "
    "2 index dup mul 2 index dup mul sub 5 index add "
    "exch 4 2 roll pop pop } if ";

static void programa_mandelbrot(char *dst, size_t tam) {
    size_t n = 0;
    anexar(dst, tam, &n, "{ 0 0 ");
    for (int i = 0; i < MANDEL_PASOS; i++) anexar(dst, tam, &n, MANDEL_PASO);
    anexar(dst, tam, &n, "}");
}

// Referencia en C del mismo Mandelbrot acotado que ejecuta el programa de pila:
// z = z² + c mientras |z|² < 4, con el mismo orden de operaciones. Las variables
// volátiles obligan a redondear cada producto, así el compilador no los
// contrae en un FMA y la referencia coincide con la aritmética estricta del
// intérprete.
static void mandelbrot_c(double x, double y, int pasos, double *zr, double *zi) {
    double re = 0.0, im = 0.0;
    for (int i = 0; i < pasos; i++) {
        volatile double rr = re * re;
        volatile double ii = im * im;
        if ((double)rr + (double)ii >= 4.0) continue;
        volatile double ri = re * im;
        volatile double dos_ri = (double)ri * 2.0;
        double nuevo_re = (double)rr - (double)ii + x;
        double nuevo_im = (double)dos_ri + y;
        re = nuevo_re;
        im = nuevo_im;
    }
    *zr = re;
    *zi = im;
}

static void prueba_mandelbrot(void) {
    char programa[2048];
    programa_mandelbrot(programa, sizeof programa);
    size_t n = strlen(programa);

    JitFunc *f = NULL;
    if (jit_disponible()) {
        f = jit_compilar((const uint8_t *)programa, n);
        EXIGIR(f != NULL, "el Mandelbrot con tramo repetido compila");
        if (f) EXIGIR(jit_bucles(f) >= 1, "el tramo repetido del Mandelbrot se detecta como bucle");
    }

    // Entradas deterministas (una rejilla que cruza el conjunto) y aleatorias de
    // semilla fija.
    double entradas[169 + 200][2];
    int total = 0;
    for (int ix = -8; ix <= 4; ix++)
        for (int iy = -6; iy <= 6; iy++) {
            entradas[total][0] = ix * 0.25;
            entradas[total][1] = iy * 0.25;
            total++;
        }
    uint32_t estado = 20251218u;
    for (int i = 0; i < 200; i++) {
        entradas[total][0] = aleatorio(&estado) * 2.5;
        entradas[total][1] = aleatorio(&estado) * 2.5;
        total++;
    }

    for (int i = 0; i < total; i++) {
        double esperado[2] = {0, 0};
        mandelbrot_c(entradas[i][0], entradas[i][1], MANDEL_PASOS, &esperado[0], &esperado[1]);
        double s[2] = {0, 0};
        int r = f ? jit_eval(f, entradas[i], 2, s, 2)
                  : jit_interpretar((const uint8_t *)programa, n, entradas[i], 2, s, 2);
        EXIGIR(r == 0 && igual(s[0], esperado[0]) && igual(s[1], esperado[1]),
               "el Mandelbrot no coincide con la referencia en C");
        if (f) {
            double t[2] = {0, 0};
            EXIGIR(jit_interpretar((const uint8_t *)programa, n, entradas[i], 2, t, 2) == 0 &&
                       igual(s[0], t[0]) && igual(s[1], t[1]),
                   "el JIT y el intérprete no coinciden en el Mandelbrot");
        }
    }
    if (f) jit_libre(f);
}

// ------------------------------------------------------------------ bloque repetido

static void prueba_bloque_repetido(void) {
    // 200 repeticiones del mismo tramo: el contador sube y se queda acotado en 3.
    char programa[8192];
    size_t n = 0;
    anexar(programa, sizeof programa, &n, "{ 0 ");
    for (int i = 0; i < 200; i++) anexar(programa, sizeof programa, &n, "1 add dup 3 gt { pop 3 } if ");
    anexar(programa, sizeof programa, &n, "}");
    una(programa, 3.0);
    if (jit_disponible()) {
        JitFunc *f = jit_compilar((const uint8_t *)programa, strlen(programa));
        EXIGIR(f != NULL, "el bloque repetido compila");
        if (f) {
            EXIGIR(jit_bucles(f) >= 1, "el bloque repetido se detecta como bucle");
            jit_libre(f);
        }
    }
}

// ------------------------------------------------------------------ bucle con mezcla
//
// El tramo repetido [a b] → [b a+1] deja la cima igual al principio y al final
// de UNA iteración (2 → 2), pero no tras cuatro (2 → 4): la sombra no debe
// darla por conocida y compilar un copy con ese operando.

static void prueba_bucle_mezcla(void) {
    const char *no_invariante = "{ 1 2 exch 1 add exch 1 add exch 1 add exch 1 add copy }";
    if (jit_disponible())
        EXIGIR(jit_compilar((const uint8_t *)no_invariante, strlen(no_invariante)) == NULL,
               "un valor que no sobrevive al bucle no se da por conocido");
    // Un invariante de verdad (dup pop no cambia nada) sí sobrevive al bucle.
    control("{ 7 dup pop dup pop dup pop dup pop 0 index }", 2, (const double[]){7, 7});
}

// ------------------------------------------------------------------ errores del PLRM
//
// div/idiv/mod por cero, el dominio de sqrt/ln/log y bitshift fuera de rango
// deben dar error, no inf/nan ni un recorte mudo, en los dos caminos.

static void prueba_errores_plrm(void) {
    const char *malos[] = {"{ 1 0 div }", "{ 1 0 idiv }", "{ 1 0 mod }",
                           "{ -1 sqrt }", "{ 0 ln }",     "{ -1 log }",
                           "{ 1 64 bitshift }", "{ 1 -64 bitshift }"};
    for (size_t i = 0; i < sizeof malos / sizeof *malos; i++) {
        size_t n = strlen(malos[i]);
        double s[1] = {0};
        EXIGIR(jit_interpretar((const uint8_t *)malos[i], n, NULL, 0, s, 1) == -1, malos[i]);
        if (jit_disponible()) {
            JitFunc *f = jit_compilar((const uint8_t *)malos[i], n);
            EXIGIR(f != NULL, malos[i]);
            if (f) {
                EXIGIR(jit_eval(f, NULL, 0, s, 1) == -1, malos[i]);
                jit_libre(f);
            }
        }
    }
    // Lo válido sigue valiendo.
    una("{ 1 0.5 div }", 2.0);
    una("{ 4 sqrt }", 2.0);
    una("{ 1 62 bitshift }", 4611686018427387904.0);  // 2^62
    una("{ 2 -1 bitshift }", 1.0);
}

// ------------------------------------------------------------------ programas aleatorios

typedef struct {
    char texto[16384];
    size_t n;
} Programa;

static void prog(Programa *p, const char *s) {
    size_t l = strlen(s);
    if (p->n + l < sizeof p->texto) {
        memcpy(p->texto + p->n, s, l);
        p->n += l;
        p->texto[p->n] = 0;
    }
}

// Sin comparaciones: con NaN el JIT y el intérprete podrían discrepar en eq/lt
// y aquí solo se busca que la aritmética coincida.
static const char *const BINARIAS[] = {"add", "sub", "mul", "div", "idiv", "mod",
                                       "and", "or",  "xor", "atan", "exp", "bitshift"};
static const char *const UNARIAS[] = {"neg",   "abs",  "sqrt",  "sin",     "cos",
                                      "ln",    "log",  "floor", "ceiling", "round",
                                      "truncate", "not", "cvi",  "cvr"};
static const char *const CONSTANTES[] = {"0", "1", "2", "-1", "0.5", "-0.25",
                                         "3", "45", "100", "-2.5", "0.125"};

// Cuerpo de una rama de if/ifelse con efecto neto 0: así las dos ramas dejan la
// misma profundidad y la sombra las puede mezclar.
static void generar_cuerpo(Programa *p, uint32_t *estado, int pasos) {
    int prof = 0;
    for (int i = 0; i < pasos; i++) {
        unsigned r = azar(estado) % 100;
        if (prof >= 2 && r < 35) {
            prog(p, BINARIAS[azar(estado) % (sizeof BINARIAS / sizeof *BINARIAS)]);
            prog(p, " ");
            prof--;
        } else if (prof >= 1 && r < 60) {
            prog(p, UNARIAS[azar(estado) % (sizeof UNARIAS / sizeof *UNARIAS)]);
            prog(p, " ");
        } else if (prof >= 1 && r < 70) {
            prog(p, "dup ");
            prof++;
        } else if (prof >= 2 && r < 80) {
            prog(p, "exch ");
        } else if (prof >= 1 && r < 90) {
            prog(p, "pop ");
            prof--;
        } else {
            prog(p, CONSTANTES[azar(estado) % (sizeof CONSTANTES / sizeof *CONSTANTES)]);
            prog(p, " ");
            prof++;
        }
    }
    while (prof > 0) {
        prog(p, "pop ");
        prof--;
    }
}

// Genera un programa con efecto de pila acotado: nunca saca de la pila vacía.
static void generar_programa(Programa *p, uint32_t *estado, int pasos) {
    prog(p, "{ ");
    int prof = 0;
    for (int i = 0; i < pasos; i++) {
        unsigned r = azar(estado) % 100;
        if (prof >= 2 && r < 30) {
            prog(p, BINARIAS[azar(estado) % (sizeof BINARIAS / sizeof *BINARIAS)]);
            prog(p, " ");
            prof--;
        } else if (prof >= 1 && r < 45) {
            prog(p, UNARIAS[azar(estado) % (sizeof UNARIAS / sizeof *UNARIAS)]);
            prog(p, " ");
        } else if (prof >= 1 && r < 50) {
            prog(p, "dup ");
            prof++;
        } else if (prof >= 2 && r < 54) {
            prog(p, "exch ");
        } else if (prof >= 1 && r < 58) {
            prog(p, "pop ");
            prof--;
        } else if (prof >= 3 && r < 61) {
            prog(p, "2 copy ");
            prof += 2;
        } else if (prof >= 3 && r < 64) {
            prog(p, "1 index ");
        } else if (prof >= 4 && r < 66) {
            prog(p, "2 1 roll ");
            prof -= 2;
        } else if (prof >= 1 && r < 72) {
            // if/ifelse con ramas de efecto neto 0.
            prog(p, "dup 0 gt { ");
            generar_cuerpo(p, estado, 2 + (int)(azar(estado) % 4));
            prog(p, "} ");
            if (azar(estado) & 1) {
                prog(p, "{ ");
                generar_cuerpo(p, estado, 2 + (int)(azar(estado) % 4));
                prog(p, "} ifelse ");
            } else {
                prog(p, "if ");
            }
        } else {
            prog(p, CONSTANTES[azar(estado) % (sizeof CONSTANTES / sizeof *CONSTANTES)]);
            prog(p, " ");
            prof++;
        }
    }
    prog(p, "}");
}

// El contrato permite que jit_compilar() devuelva NULL; se cuentan aparte y
// solo se exige que compile una parte razonable.
static void prueba_aleatorias(void) {
    uint32_t estado = 12345u;
    int compiladas = 0;
    for (int i = 0; i < 80; i++) {
        Programa p = {{0}, 0};
        generar_programa(&p, &estado, 15 + (int)(azar(&estado) % 40));
        double entrada[3] = {0, 0, 0};
        int nin = 1 + (int)(azar(&estado) % 3);
        for (int k = 0; k < nin; k++)
            entrada[k] = ((double)(azar(&estado) % 2000) - 1000.0) / 500.0;
        int nout = 1 + (int)(azar(&estado) % 2);

        JitFunc *f = jit_compilar((const uint8_t *)p.texto, p.n);
        if (!f) continue;
        compiladas++;
        double a[8] = {0}, b[8] = {0};
        int ra = jit_interpretar((const uint8_t *)p.texto, p.n, entrada, nin, a, nout);
        int rb = jit_eval(f, entrada, nin, b, nout);
        jit_libre(f);
        EXIGIR(ra == rb, p.texto);
        if (ra == 0)
            for (int k = 0; k < nout; k++) EXIGIR(igual(a[k], b[k]), p.texto);
    }
    EXIGIR(compiladas >= 40, "demasiados programas aleatorios sin compilar");
}

// ------------------------------------------------------------------ inválidas

static void prueba_invalidas(void) {
    const char *malos[] = {"{ 1 foo }", "{ 1", "1 }", "{ 1 } 2", "{ { 1 } }", ""};
    for (size_t i = 0; i < sizeof malos / sizeof *malos; i++) {
        size_t n = strlen(malos[i]);
        double salida[1] = {0};
        EXIGIR(jit_compilar((const uint8_t *)malos[i], n) == NULL, malos[i]);
        EXIGIR(jit_interpretar((const uint8_t *)malos[i], n, NULL, 0, salida, 0) == -1, malos[i]);
    }
    EXIGIR(jit_eval(NULL, NULL, 0, NULL, 0) == -1, "jit_eval(NULL)");
    EXIGIR(jit_bucles(NULL) == 0, "jit_bucles(NULL)");

    if (jit_disponible()) {
        // copy con un operando que no es constante: la sombra no lo puede seguir.
        const char *dinamico = "{ 1 1 add copy }";
        EXIGIR(jit_compilar((const uint8_t *)dinamico, strlen(dinamico)) == NULL,
               "copy con operando no constante no compila");
    }
}

// ------------------------------------------------------------------ errores de pila

static void prueba_errores_pila(void) {
    // 1018 empujes: la sombra los admite (1018 <= 1024), pero con 10 entradas se
    // desborda la pila en ejecución.
    char programa[4096];
    size_t n = 0;
    anexar(programa, sizeof programa, &n, "{ ");
    for (int i = 0; i < 1018; i++) anexar(programa, sizeof programa, &n, "1 ");
    anexar(programa, sizeof programa, &n, "}");
    size_t largo = strlen(programa);
    double entrada[10] = {0}, salida[1] = {0};
    EXIGIR(jit_interpretar((const uint8_t *)programa, largo, entrada, 10, salida, 1) == -1,
           "el intérprete desborda la pila");
    // Con 6 entradas la profundidad llega justo a JIT_PILA_MAX (1018 + 6): cabe.
    double seis[6] = {0};
    EXIGIR(jit_interpretar((const uint8_t *)programa, largo, seis, 6, salida, 1) == 0 &&
               salida[0] == 1.0,
           "el intérprete llega justo al límite");
    if (jit_disponible()) {
        JitFunc *f = jit_compilar((const uint8_t *)programa, largo);
        EXIGIR(f != NULL, "1018 empujes compilan: la sombra no cuenta las entradas");
        if (f) {
            EXIGIR(jit_eval(f, seis, 6, salida, 1) == 0 && salida[0] == 1.0,
                   "el JIT llega justo al límite");
            EXIGIR(jit_eval(f, entrada, 10, salida, 1) == -1, "el JIT desborda la pila");
            jit_libre(f);
        }
    }

    // Falta de pila: add con una sola entrada.
    const char *corto = "{ add }";
    size_t cl = strlen(corto);
    double uno[1] = {5}, s[1] = {0};
    EXIGIR(jit_interpretar((const uint8_t *)corto, cl, uno, 1, s, 1) == -1,
           "el intérprete detecta que falta pila");
    if (jit_disponible()) {
        JitFunc *g = jit_compilar((const uint8_t *)corto, cl);
        EXIGIR(g != NULL, "{ add } compila");
        if (g) {
            EXIGIR(jit_eval(g, uno, 1, s, 1) == -1, "el JIT detecta que falta pila");
            jit_libre(g);
        }
    }

    // Pedir más salidas de las que deja la pila.
    const char *simple = "{ 1 }";
    size_t sl = strlen(simple);
    double dos[2] = {0, 0};
    EXIGIR(jit_interpretar((const uint8_t *)simple, sl, NULL, 0, dos, 2) == -1,
           "el intérprete detecta que faltan salidas");
}

// ------------------------------------------------------------------ rondas modulares
//
// Redes (x, y) -> (y, (x + y^2 + k) mod P) que el JIT reconoce como lote SIMD.
// Se comparan jit_eval y jit_eval_lote con el intérprete, también con el prefijo
// y las mutaciones que introduce Pluma.

typedef struct {
    char *s;
    size_t n, cap;
} Buf;

static void buf_anexa(Buf *b, const char *t) {
    size_t l = strlen(t);
    if (b->n + l + 1 > b->cap) {
        size_t nc = b->cap ? b->cap : 1024;
        while (nc < b->n + l + 1) nc *= 2;
        char *p = realloc(b->s, nc);
        if (!p) return;
        b->s = p;
        b->cap = nc;
    }
    memcpy(b->s + b->n, t, l + 1);
    b->n += l;
}

// Una ronda canónica escrita de cuatro formas equivalentes (todas con la misma
// semántica que la red de Feistel, pero con operadores distintos).
static void ronda_feistel(Buf *b, int variante, unsigned k, unsigned P) {
    char t[192];
    switch (variante % 4) {
    case 0:
        snprintf(t, sizeof t, "exch 1 index dup mul exch add %u add %u mod ", k, P);
        break;
    case 1:
        snprintf(t, sizeof t,
                 "exch 0 index pop 1 copy pop 1 index dup mul exch add %u exch add %u mod ",
                 k, P);
        break;
    case 2:
        snprintf(t, sizeof t,
                 "exch 0 index pop 1 index dup exch mul exch add %u add %u 3 2 roll 3 1 roll mod ",
                 k, P);
        break;
    default:
        snprintf(t, sizeof t, "exch 1 index dup mul exch add %u add %u mod ", k, P);
        break;
    }
    buf_anexa(b, t);
}

static char *programa_feistel(int rondas, unsigned P, int variante0) {
    Buf b = {0};
    buf_anexa(&b, "{ ");
    for (int r = 0; r < rondas; r++)
        ronda_feistel(&b, variante0 + r, (unsigned)((r * 37u + 11u) % P), P);
    buf_anexa(&b, "}");
    return b.s;
}

// Compara jit_eval y jit_eval_lote de n puntos con el intérprete (la
// referencia), dos salidas por punto.
static void paridad_lote(const char *programa, JitFunc *f, const double (*pts)[2], int n,
                         const char *que) {
    size_t largo = strlen(programa);
    double *ent = malloc(sizeof(double) * 2 * (size_t)n);
    double *ref = malloc(sizeof(double) * 2 * (size_t)n);
    double *jl = malloc(sizeof(double) * 2 * (size_t)n);
    if (!ent || !ref || !jl) {
        free(ent);
        free(ref);
        free(jl);
        fallo(__LINE__, "sin memoria");
        return;
    }
    for (int k = 0; k < n; k++) {
        ent[2 * k] = pts[k][0];
        ent[2 * k + 1] = pts[k][1];
    }
    for (int k = 0; k < n; k++)
        if (jit_interpretar((const uint8_t *)programa, largo, pts[k], 2, ref + 2 * k, 2) != 0)
            fallo(__LINE__, que);
    for (int k = 0; k < n; k++) {
        double s[2] = {0, 0};
        if (jit_eval(f, pts[k], 2, s, 2) != 0 || !igual(s[0], ref[2 * k]) ||
            !igual(s[1], ref[2 * k + 1]))
            fallo(__LINE__, que);
    }
    if (jit_eval_lote(f, ent, 2, jl, 2, n) != 0) {
        fallo(__LINE__, que);
    } else {
        for (int k = 0; k < 2 * n; k++)
            if (!igual(jl[k], ref[k])) {
                fallo(__LINE__, que);
                break;
            }
    }
    free(ent);
    free(ref);
    free(jl);
}

static void prueba_rondas_modulares(void) {
    if (!jit_disponible()) return;

    double pts[137][2];
    for (int k = 0; k < 137; k++) {
        pts[k][0] = (double)((k * 613 + 7) % 4093);
        pts[k][1] = (double)((k * 977 + 3) % 4093);
    }
    // Puntos extremos en [0, P-1] para cubrir los bordes de PM16.
    pts[132][0] = 0.0;    pts[132][1] = 0.0;
    pts[133][0] = 4092.0; pts[133][1] = 4092.0;
    pts[134][0] = 2046.0; pts[134][1] = 2047.0;
    pts[135][0] = 128.0;  pts[135][1] = 3972.0;
    pts[136][0] = 4009.0; pts[136][1] = 4092.0;

    // 1. Red canónica con R par y R impar (n = 137 = 2×64 + cola de 9).
    for (int impar = 0; impar < 2; impar++) {
        char *prog = programa_feistel(200 + impar, 4093, 0);
        JitFunc *f = prog ? jit_compilar((const uint8_t *)prog, strlen(prog)) : NULL;
        EXIGIR(f != NULL && jit_tiene_lote(f) == 1, "red Feistel canónica usa el lote");
        if (f) paridad_lote(prog, f, (const double (*)[2])pts, 137, "red Feistel canónica");
        jit_libre(f);
        free(prog);
    }

    // 2. Regresión Pluma: prefijo mutado y ronda 0 empezando por "0 index 1 copy mul".
    {
        Buf b = {0};
        buf_anexa(&b, "{ cvi 2 1 roll cvi 2 -1 roll ");
        for (int r = 0; r < 128; r++) {
            unsigned k = (unsigned)((r * 37u + 11u) % 4093u);
            if (r == 0) {
                char t[192];
                snprintf(t, sizeof t,
                         "0 index 1 copy mul 2 index exch add 3 -1 roll pop %u add 4093 mod ", k);
                buf_anexa(&b, t);
            } else {
                ronda_feistel(&b, r, k, 4093);
            }
        }
        buf_anexa(&b, "2 -1 roll 2 1 roll }");
        JitFunc *f = jit_compilar((const uint8_t *)b.s, strlen(b.s));
        EXIGIR(f != NULL && jit_tiene_lote(f) == 1, "la red con prefijo de Pluma usa el lote");
        if (f) {
            double pts2[37][2];
            for (int k = 0; k < 37; k++) {
                pts2[k][0] = (double)((k * 613 + 7) % 4093) + 0.5;
                pts2[k][1] = (double)((k * 977 + 3) % 4093) + 0.25;
            }
            paridad_lote(b.s, f, (const double (*)[2])pts2, 37, "red con prefijo de Pluma");
        }
        jit_libre(f);
        free(b.s);
    }

    // 3. Primo no pseudo-Mersenne (P = 1009, n = 65 = 64 + cola de 1).
    {
        char *prog = programa_feistel(100, 1009, 1);
        JitFunc *f = prog ? jit_compilar((const uint8_t *)prog, strlen(prog)) : NULL;
        EXIGIR(f != NULL && jit_tiene_lote(f) == 1, "P = 1009 usa el lote");
        if (f) {
            double pts3[65][2];
            for (int k = 0; k < 65; k++) {
                pts3[k][0] = (double)((k * 131 + 5) % 1009);
                pts3[k][1] = (double)((k * 271 + 9) % 1009);
            }
            pts3[63][0] = 0.0;    pts3[63][1] = 0.0;
            pts3[64][0] = 1008.0; pts3[64][1] = 1008.0;
            paridad_lote(prog, f, (const double (*)[2])pts3, 65, "red con P = 1009");
        }
        jit_libre(f);
        free(prog);
    }

    // 3b. Primo grande cercano a 32768 (P = 32749, paridad exacta o respaldo).
    {
        char *prog = programa_feistel(100, 32749, 0);
        JitFunc *f = prog ? jit_compilar((const uint8_t *)prog, strlen(prog)) : NULL;
        EXIGIR(f != NULL && jit_tiene_lote(f) == 1, "P = 32749 usa el lote");
        if (f) {
            double pts4[65][2];
            for (int k = 0; k < 65; k++) {
                pts4[k][0] = (double)((k * 1999 + 13) % 32749);
                pts4[k][1] = (double)((k * 4001 + 29) % 32749);
            }
            pts4[62][0] = 0.0;     pts4[62][1] = 0.0;
            pts4[63][0] = 16374.0; pts4[63][1] = 16375.0;
            pts4[64][0] = 32748.0; pts4[64][1] = 32748.0;
            paridad_lote(prog, f, (const double (*)[2])pts4, 65, "red con P = 32749");
        }
        jit_libre(f);
        free(prog);
    }

    // 4. Estrés corto: 10.000 rondas en un lote de 64.
    {
        char *prog = programa_feistel(10000, 4093, 0);
        JitFunc *f = prog ? jit_compilar((const uint8_t *)prog, strlen(prog)) : NULL;
        EXIGIR(f != NULL, "la red de 10.000 rondas compila");
        if (f) {
            EXIGIR(jit_tiene_lote(f) == 1, "la red de 10.000 rondas usa el lote");
            double ent[128] = {0}, sal[128] = {0};
            for (int k = 0; k < 64; k++) {
                ent[2 * k] = pts[k][0];
                ent[2 * k + 1] = pts[k][1];
            }
            EXIGIR(jit_eval_lote(f, ent, 2, sal, 2, 64) == 0, "el lote de 10.000 rondas se evalúa");
            const int ctrl[4] = {0, 7, 31, 63};
            for (int q = 0; q < 4; q++) {
                int k = ctrl[q];
                double ref[2] = {0, 0};
                EXIGIR(jit_interpretar((const uint8_t *)prog, strlen(prog), pts[k], 2, ref, 2) == 0,
                       "el intérprete resuelve la red de 10.000 rondas");
                EXIGIR(igual(sal[2 * k], ref[0]) && igual(sal[2 * k + 1], ref[1]),
                       "el lote coincide con el intérprete en el estrés");
            }
        }
        jit_libre(f);
        free(prog);
    }
}

// Bucle cuadrático con trampa trigonométrica (forma de firmamento): un prefijo
// deja el estado en la pila, le sigue una fase de 1 IT_IF repetida y otra de
// 2 IT_IF (paso + trampa) repetida. Cada paso alterna dos formas equivalentes
// al estilo de Pluma (dup mul / 0 index mul, 2 copy / 1 index 1 index, gt / exch
// lt), así que el plegado depende de la firma simbólica y no del texto.

static const char *const QUAD_PASO_A =
    "2 copy dup mul exch dup mul add 4 lt "
    "{2 copy mul 2 mul 3 1 roll dup mul exch dup mul exch sub 4 index add exch "
    "3 index add 3 -1 roll 1 add 3 1 roll} if ";
static const char *const QUAD_PASO_B =
    "1 index 1 index 0 index mul exch 0 index mul add 4 exch gt "
    "{1 index 1 index mul 2 mul 3 1 roll 0 index mul exch 0 index mul exch sub "
    "4 index add exch 3 index add 3 -1 roll 1 add 3 1 roll} if ";
static const char *const QUAD_TRAMPA_A =
    "2 copy 16000 mul sin exch 16000 mul sin mul 0.85 gt "
    "{ exch pop 100 exch } if ";
static const char *const QUAD_TRAMPA_B =
    "1 index 1 index 16000 mul sin exch 16000 mul sin mul 0.85 exch lt "
    "{ exch pop 100 exch } if ";

static char *programa_quad_trig(void) {
    Buf b = {0};
    buf_anexa(&b, "{ 0 0 0 ");
    for (int i = 0; i < 12; i++) buf_anexa(&b, (i & 1) ? QUAD_PASO_B : QUAD_PASO_A);
    for (int i = 0; i < 40; i++) {
        buf_anexa(&b, (i & 1) ? QUAD_PASO_B : QUAD_PASO_A);
        buf_anexa(&b, (i & 1) ? QUAD_TRAMPA_B : QUAD_TRAMPA_A);
    }
    buf_anexa(&b, "pop pop 3 1 roll pop pop }");
    return b.s;
}

static void prueba_quad_trig_modo2(void) {
    if (!jit_disponible()) return;
    char *prog = programa_quad_trig();
    EXIGIR(prog != NULL, "quad trig: programa construido");
    if (!prog) return;
    size_t largo = strlen(prog);
    JitFunc *f = jit_compilar((const uint8_t *)prog, largo);
    EXIGIR(f != NULL, "quad trig: compila");
    if (f) {
        EXIGIR(jit_bucles(f) == 2, "quad trig: pliega las dos fases en 2 bucles");
        EXIGIR(jit_tiene_lote(f) == 1, "quad trig: activa lote");
        // 16 puntos: exteriores, cardioide y bulbos periódicos (2, 3, 4...) que
        // cierran órbita y prueban la detección de ciclo de Brent del núcleo.
        static const double pts[16][2] = {
            {0.0, 0.0},    {-0.5, 0.1},   {-0.2, 0.3},   {1.5, 1.5},
            {-0.8, -0.6},  {0.2506, -0.0006}, {-1.0, 0.0}, {-1.05, 0.05},
            {-0.12, 0.74}, {-0.6, 0.4},  {0.3, -0.5},   {-1.3, 0.1},
            {0.1, 0.6},    {-0.4, -0.9}, {0.9, 0.2},    {-0.75, 0.11},
        };
        double ref[16] = {0};
        for (int k = 0; k < 16; k++)
            EXIGIR(jit_interpretar((const uint8_t *)prog, largo, pts[k], 2, &ref[k], 1) == 0,
                   "quad trig: el intérprete evalúa");
        for (int k = 0; k < 16; k++) {
            double sal = 0.0;
            int rs = jit_eval(f, pts[k], 2, &sal, 1);
            EXIGIR(rs == 0 && igual(sal, ref[k]), "quad trig: JIT == intérprete");
        }
        double ent[32], lot[16] = {0};
        for (int k = 0; k < 16; k++) {
            ent[2 * k] = pts[k][0];
            ent[2 * k + 1] = pts[k][1];
        }
        EXIGIR(jit_eval_lote(f, ent, 2, lot, 1, 16) == 0, "quad trig: el lote se evalúa");
        for (int k = 0; k < 16; k++)
            EXIGIR(igual(lot[k], ref[k]), "quad trig: lote == intérprete");
        jit_libre(f);
    }
    free(prog);
}

// ------------------------------------------------------------------ bucle cuadrático puro
//
// Mandelbrot sin trampa trigonométrica: el plan se reconoce como cuadrático
// puro y lo ejecuta el bucle rápido con punto fijo y Brent, no el plan nativo
// escalar. Modo 2: actualización, escape y contador condicionales dentro del
// mismo SEL (la condición se comparte con dup). Modo 1: actualización
// incondicional y escape al final.

static const char *const PURO_MODO2_PASO =
    "2 index dup mul 2 index dup mul add 4 lt dup "
    "{ 3 index dup mul 3 index dup mul sub 6 index add "
    "4 index 4 index mul 2 mul 6 index add "
    "6 2 roll 4 2 roll pop pop } if "
    "{ 1 add } if ";

// Umbral enorme: con 8 repeticiones el estado no escapa en las entradas de
// verificación, así el bucle rápido y el intérprete coinciden bit a bit.
static const char *const PURO_MODO1_PASO =
    "2 index dup mul 2 index dup mul add 1e300 lt "
    "3 index dup mul 3 index dup mul sub 6 index add "
    "4 index 4 index mul 2 mul 6 index add "
    "3 index 1 add 7 3 roll 4 1 roll pop pop pop "
    "{ } if ";

static char *programa_quad_puro(const char *paso, int n) {
    Buf b = {0};
    buf_anexa(&b, "{ 0 0 0 ");
    for (int i = 0; i < n; i++) buf_anexa(&b, paso);
    buf_anexa(&b, "}");
    return b.s;
}

static void prueba_quad_puro_paso(const char *paso, int reps, const char *que) {
    if (!jit_disponible()) return;
    char *prog = programa_quad_puro(paso, reps);
    EXIGIR(prog != NULL, que);
    if (!prog) return;
    size_t largo = strlen(prog);
    JitFunc *f = jit_compilar((const uint8_t *)prog, largo);
    EXIGIR(f != NULL, que);
    if (f) {
        EXIGIR(jit_bucles(f) == 1, que);
        // Exterior, cardioide (punto fijo), bulbo de periodo 2, de periodo 3,
        // borde y otros puntos interiores y exteriores.
        static const double pts[8][2] = {
            {0.0, 0.0},    {-1.0, 0.0},     {-0.12, 0.74}, {1.5, 1.5},
            {-0.5, 0.1},   {0.2506, -0.0006}, {-0.75, 0.11}, {0.3, -0.5},
        };
        for (int k = 0; k < 8; k++) {
            double ref[3] = {0}, sal[3] = {0};
            EXIGIR(jit_interpretar((const uint8_t *)prog, largo, pts[k], 2, ref, 3) == 0, que);
            int rs = jit_eval(f, pts[k], 2, sal, 3);
            EXIGIR(rs == 0 && igual(sal[0], ref[0]) && igual(sal[1], ref[1]) &&
                       igual(sal[2], ref[2]),
                   que);
        }
        jit_libre(f);
    }
    free(prog);
}

static void prueba_quad_puro_cardioide(void) {
    if (!jit_disponible()) return;
    Buf b = {0};
    buf_anexa(&b, "{ 0 0 0 ");
    for (int i = 0; i < 200; i++) buf_anexa(&b, PURO_MODO2_PASO);
    buf_anexa(&b, "exch pop exch pop }");
    EXIGIR(b.s != NULL, "quad puro cardioide: programa construido");
    if (!b.s) return;
    size_t largo = strlen(b.s);
    JitFunc *f = jit_compilar((const uint8_t *)b.s, largo);
    EXIGIR(f != NULL && jit_bucles(f) == 1, "quad puro cardioide: compila como 1 bucle");
    if (f) {
        // Interior de cardioide, bulbo 2, fronteras (cuspide/cuello), bulbo 3 y exteriores.
        static const double pts[12][2] = {
            {0.0, 0.0},     {-0.5, 0.1},       {0.2506, -0.0006},
            {-1.0, 0.0},    {-0.95, 0.1},      {0.25, 0.0},
            {-0.75, 0.0},   {-1.25, 0.0},      {-0.12, 0.74},
            {1.5, 1.5},     {0.26, 0.0},       {-1.0, 0.26},
        };
        for (int k = 0; k < 12; k++) {
            double ref = 0.0, sal = 0.0;
            EXIGIR(jit_interpretar((const uint8_t *)b.s, largo, pts[k], 2, &ref, 1) == 0,
                   "quad puro cardioide: intérprete");
            int rs = jit_eval(f, pts[k], 2, &sal, 1);
            EXIGIR(rs == 0 && sal == ref, "quad puro cardioide: paridad exacta");
        }
        jit_libre(f);
    }
    free(b.s);
}

static void prueba_quad_puro(void) {
    prueba_quad_puro_paso(PURO_MODO2_PASO, 40, "quad puro modo 2");
    prueba_quad_puro_paso(PURO_MODO1_PASO, 8, "quad puro modo 1");
    prueba_quad_puro_cardioide();
}

// ------------------------------------------------------------------ lote grande
//
// La ruta PM16 en NEON procesa bloques mixtos de 72 px (64 NEON + 8 escalares
// con tablas sq/red en L1D) y bloques de 64 px en NEON puro, con franjas de
// 2048 rondas. Se comprueban los restos de R módulo 4, el cruce de franja
// (R = 2500), una fila exacta de 1000 px (13*72 + 64) y dos módulos más
// (P = 8191 sin tablas y P = 1021 con tablas) bit a bit contra jit_eval.

static void probar_lote_pm16(unsigned P, int n, int R, const char *etiqueta) {
    char *prog = programa_feistel(R, P, 0);
    JitFunc *f = prog ? jit_compilar((const uint8_t *)prog, strlen(prog)) : NULL;
    EXIGIR(f != NULL, etiqueta);
    if (!f) {
        free(prog);
        return;
    }
    double *ent = malloc(sizeof(double) * 2 * (size_t)n);
    double *ref = malloc(sizeof(double) * 2 * (size_t)n);
    double *lot = malloc(sizeof(double) * 2 * (size_t)n);
    EXIGIR(ent && ref && lot, etiqueta);
    if (ent && ref && lot) {
        for (int k = 0; k < n; k++) {
            double pt[2] = {(double)((k * 613 + 7) % P), (double)((k * 977 + 3) % P)};
            ent[2 * k] = pt[0];
            ent[2 * k + 1] = pt[1];
            EXIGIR(jit_eval(f, pt, 2, ref + 2 * k, 2) == 0, etiqueta);
        }
        EXIGIR(jit_eval_lote(f, ent, 2, lot, 2, n) == 0, etiqueta);
        int malo = -1;
        for (int k = 0; k < 2 * n; k++)
            if (lot[k] != ref[k]) {
                malo = k;
                break;
            }
        EXIGIR(malo < 0, etiqueta);
        if (malo >= 0)
            printf("  %s (P=%u, n=%d, R=%d): primer valor distinto en el píxel %d\n",
                   etiqueta, P, n, R, malo / 2);
    }
    free(ent);
    free(ref);
    free(lot);
    jit_libre(f);
    free(prog);
}

static void prueba_rondas_lote_grande(void) {
    if (!jit_disponible()) return;
    static const int RONDAS[] = {64, 65, 66, 67, 2500};
    for (size_t ri = 0; ri < sizeof RONDAS / sizeof *RONDAS; ri++)
        probar_lote_pm16(4093, 260, RONDAS[ri], "lote PM16 P=4093");
    probar_lote_pm16(4093, 1000, 200, "lote PM16 fila exacta 1000 px");
    probar_lote_pm16(4093, 173, 200, "lote PM16 P=4093 resto 173");
    probar_lote_pm16(4093, 999, 200, "lote PM16 P=4093 resto 999");
    probar_lote_pm16(8191, 137, 129, "lote PM16 P=8191 sin tablas");
    probar_lote_pm16(1021, 137, 129, "lote PM16 P=1021 con tablas");
}

// ------------------------------------------------------------------ variantes OP_ABS y Feistel multisegmento

static void probar_quad_variante(const char *p_expr, const char *q_expr, double k_xy,
                                 int abs_tx, int abs_ty, int abs_zy, int con_trampa,
                                 const char *etiqueta) {
    if (!jit_disponible()) return;
    Buf b = {0};
    buf_anexa(&b, "{ 0 0 0 ");
    char paso[512];
    char paso_alt[512];
    snprintf(paso, sizeof paso,
             "2 copy dup mul exch dup mul add 4 lt { %s 3 1 roll dup mul exch dup mul %s "
             "4 index add exch 3 index add 3 -1 roll 1 add 3 1 roll } if ",
             p_expr, q_expr);
    snprintf(paso_alt, sizeof paso_alt,
             "1 index 1 index dup mul exch dup mul add 4 ge not { %s 3 -2 roll dup mul exch dup mul %s "
             "4 index add exch 3 index add 3 -1 roll -1 sub 3 1 roll } if ",
             p_expr, q_expr);
    const char *trampa_a = "2 copy 16000 mul sin exch 16000 mul sin mul 0.85 gt { exch pop 100 exch } if ";
    const char *trampa_b = "1 index 1 index 16000 mul sin exch 16000 mul sin mul 0.85 le not { exch pop 100 exch } if ";
    for (int i = 0; i < (con_trampa ? 12 : 40); i++)
        buf_anexa(&b, (i & 1) ? paso_alt : paso);
    if (con_trampa) {
        for (int i = 0; i < 40; i++) {
            buf_anexa(&b, (i & 1) ? paso_alt : paso);
            buf_anexa(&b, (i & 1) ? trampa_b : trampa_a);
        }
    }
    buf_anexa(&b, "pop pop 3 1 roll pop pop }");
    (void)k_xy; (void)abs_tx; (void)abs_ty; (void)abs_zy;
    EXIGIR(b.s != NULL, etiqueta);
    if (!b.s) return;
    size_t largo = strlen(b.s);
    JitFunc *f = jit_compilar((const uint8_t *)b.s, largo);
    EXIGIR(f != NULL, etiqueta);
    if (f) {
        EXIGIR(jit_bucles(f) == (con_trampa ? 2 : 1), etiqueta);
        EXIGIR(jit_tiene_lote(f) == 1, etiqueta);
        static const double pts[12][2] = {
            {0.0, 0.0},    {-0.5, 0.1},   {-0.2, 0.3},   {1.5, 1.5},
            {-0.8, -0.6},  {-0.35, 0.05}, {-1.0, 0.0},   {-0.65, 0.2},
            {-0.12, 0.74}, {-0.6, 0.4},   {0.3, -0.5},   {-0.75, 0.11},
        };
        double ref[12] = {0}, ent[24], lot[12] = {0};
        for (int i = 0; i < 12; i++) {
            ent[2 * i] = pts[i][0];
            ent[2 * i + 1] = pts[i][1];
            EXIGIR(jit_interpretar((const uint8_t *)b.s, largo, pts[i], 2, &ref[i], 1) == 0, etiqueta);
            double sal = 0.0;
            EXIGIR(jit_eval(f, pts[i], 2, &sal, 1) == 0 && sal == ref[i], etiqueta);
        }
        EXIGIR(jit_eval_lote(f, ent, 2, lot, 1, 12) == 0, etiqueta);
        for (int i = 0; i < 12; i++) EXIGIR(lot[i] == ref[i], etiqueta);
        jit_libre(f);
    }
    free(b.s);
}

static void prueba_quad_abs_variantes(void) {
    if (!jit_disponible()) return;
    // barco (abs_ty=1), celta (abs_tx=1), perpendicular (abs_zy=1) con k en [1.90, 2.10]
    probar_quad_variante("2 copy mul 1.96 mul abs", "exch sub", 1.96, 0, 1, 0, 0, "quad puro barco k=1.96");
    probar_quad_variante("2 copy mul 2.04 mul", "exch sub abs", 2.04, 1, 0, 0, 0, "quad puro celta k=2.04");
    probar_quad_variante("2 copy mul 2.04 mul", "sub neg abs", 2.04, 1, 0, 0, 0, "quad puro celta sub neg");
    probar_quad_variante("2 copy abs mul 1.93 mul", "exch sub", 1.93, 0, 0, 1, 0, "quad puro perpendicular k=1.93");
    probar_quad_variante("2 copy mul dup add", "exch sub abs", 2.0, 1, 0, 0, 0, "quad puro celta dup add");
    probar_quad_variante("2 copy mul 1.96 mul abs", "exch sub", 1.96, 0, 1, 0, 1, "quad trig barco k=1.96");
    probar_quad_variante("2 copy mul 2.07 mul", "exch sub abs", 2.07, 1, 0, 0, 1, "quad trig celta k=2.07");
    probar_quad_variante("2 copy abs mul 2.09 mul", "exch sub", 2.09, 0, 0, 1, 1, "quad trig perpendicular k=2.09");
}

static void ronda_mixta(Buf *b, int is_lin, int is_xor, int use_and, unsigned c, unsigned k, unsigned P) {
    char t[192];
    const char *mix = is_xor ? "xor" : "add";
    if (is_lin) {
        if (use_and)
            snprintf(t, sizeof t, "dup %u mul %u add 3 -1 roll %s %u and ", c, k, mix, P - 1u);
        else
            snprintf(t, sizeof t, "dup %u mul %u add 3 -1 roll %s %u mod ", c, k, mix, P);
    } else {
        if (use_and)
            snprintf(t, sizeof t, "dup dup mul %u add 3 -1 roll %s %u and ", k, mix, P - 1u);
        else
            snprintf(t, sizeof t, "dup dup mul %u add 3 -1 roll %s %u mod ", k, mix, P);
    }
    buf_anexa(b, t);
}

static void probar_feistel_mixto(unsigned P0, int r0, unsigned P1, int r1, int solo_add_s0, const char *etiqueta) {
    if (!jit_disponible()) return;
    Buf b = {0};
    buf_anexa(&b, "{ cvi exch cvi exch ");
    for (int r = 0; r < r0; r++) {
        int lin = (r % 3) != 0;
        int xr = solo_add_s0 ? 0 : (r & 1);
        unsigned c = lin ? (unsigned)((r * 131u + 2u) % P0) : 0u;
        if (lin && c == 0) c = 2u;
        unsigned k = (unsigned)((r * 73u + 17u) % P0);
        ronda_mixta(&b, lin, xr, 0, c, k, P0);
    }
    for (int r = 0; r < r1; r++) {
        int lin = (r & 1);
        int xr = (r % 4) >= 2;
        int use_and = (P1 & (P1 - 1u)) == 0 && (r % 2 == 1);
        unsigned c = lin ? (unsigned)((r * 97u + 3u) % P1) : 0u;
        if (lin && c == 0) c = 3u;
        unsigned k = (unsigned)((r * 59u + 11u) % P1);
        ronda_mixta(&b, lin, xr, use_and, c, k, P1);
    }
    unsigned norm = (P1 ? P1 : P0) - 1u;
    char fin[96];
    snprintf(fin, sizeof fin, "exch %u div exch %u div 1 2 index sub }", norm, norm);
    buf_anexa(&b, fin);
    EXIGIR(b.s != NULL, etiqueta);
    if (!b.s) return;
    size_t largo = strlen(b.s);
    JitFunc *f = jit_compilar((const uint8_t *)b.s, largo);
    EXIGIR(f != NULL && jit_tiene_lote(f) == 1, etiqueta);
    if (f) {
        enum { NPTS = 137 };
        double ent[NPTS * 2], lot[NPTS * 3], ref[3], ev[3];
        for (int i = 0; i < NPTS; i++) {
            ent[2 * i] = (double)((i * 613 + 7) % (int)P0);
            ent[2 * i + 1] = (double)((i * 977 + 3) % (int)P0);
        }
        ent[2 * 134] = 0.0; ent[2 * 134 + 1] = 0.0;
        ent[2 * 135] = (double)(P0 - 1u); ent[2 * 135 + 1] = (double)(P0 - 1u);
        ent[2 * 136] = (double)(P0 / 2u); ent[2 * 136 + 1] = (double)(P0 - 2u);
        EXIGIR(jit_eval_lote(f, ent, 2, lot, 3, NPTS) == 0, etiqueta);
        static const int ctrl[] = {0, 1, 7, 63, 64, 71, 72, 95, 96, 134, 135, 136};
        for (size_t q = 0; q < sizeof ctrl / sizeof *ctrl; q++) {
            int i = ctrl[q];
            EXIGIR(jit_interpretar((const uint8_t *)b.s, largo, ent + 2 * i, 2, ref, 3) == 0, etiqueta);
            EXIGIR(jit_eval(f, ent + 2 * i, 2, ev, 3) == 0, etiqueta);
            for (int c = 0; c < 3; c++) {
                EXIGIR(igual(ev[c], ref[c]), etiqueta);
                EXIGIR(igual(lot[3 * i + c], ref[c]), etiqueta);
            }
        }
        jit_libre(f);
    }
    free(b.s);
}

static void prueba_feistel_multisegmento(void) {
    // 1 seg bar16_lazy (P=3583, mezcla quad+lin, par e impar)
    probar_feistel_mixto(3583, 128, 0, 0, 1, "feistel bar16_lazy P=3583 par");
    probar_feistel_mixto(3583, 129, 0, 0, 1, "feistel bar16_lazy P=3583 impar");
    // 1 seg bar16 exacto (1025 <= P <= 2048)
    probar_feistel_mixto(1511, 130, 0, 0, 1, "feistel bar16 P=1511");
    // 2 seg: bar16_lazy (P=3583) -> pow2 4096 (mod/and, add/xor, quad/lin)
    probar_feistel_mixto(3583, 100, 4096, 100, 1, "feistel 3583->4096 par/par");
    probar_feistel_mixto(3001, 101, 4096, 101, 1, "feistel 3001->4096 impar/impar");
    // 2 seg con reducción de módulo: 4096 -> 3001
    probar_feistel_mixto(4096, 80, 3001, 81, 0, "feistel 4096->3001 xor/add");
}

// ------------------------------------------------------------------ main

int main(void) {
    if (!jit_disponible())
        printf("sin compilador nativo en esta arquitectura: se prueba solo el intérprete\n");
    prueba_aritmetica();
    prueba_comparaciones();
    prueba_pila();
    prueba_roll_recortado();
    prueba_sombra_encogida();
    prueba_control();
    prueba_if_cache();
    prueba_mandelbrot();
    prueba_bloque_repetido();
    prueba_bucle_mezcla();
    prueba_errores_plrm();
    prueba_invalidas();
    prueba_errores_pila();
    prueba_rondas_modulares();
    prueba_rondas_lote_grande();
    prueba_feistel_multisegmento();
    prueba_quad_trig_modo2();
    prueba_quad_puro();
    prueba_quad_abs_variantes();
    if (jit_disponible()) prueba_aleatorias();
    if (fallos) {
        printf("%d fallo(s)\n", fallos);
        return 1;
    }
    printf("todo bien\n");
    return 0;
}
