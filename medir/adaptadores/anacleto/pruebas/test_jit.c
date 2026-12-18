// Pruebas del módulo JIT de Anacleto.
//
// Compara el código nativo con el intérprete de respaldo en funciones PostScript
// tipo 4 generadas al azar (una de ellas con un bloque repetido) y en un Mandelbrot
// corto. Se compila junto con src/jit.c y con ANACLETO_PRUEBAS definido:
//
//   cc -std=c11 -Wall -Wextra -O2 -I include -I src -DANACLETO_PRUEBAS \
//      src/jit.c pruebas/test_jit.c -o /tmp/test_jit -lm
//
// Devuelve 0 si todo pasa y distinto de 0 si algo falla.

#define ANACLETO_PRUEBAS 1
#include "jit.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

static int fallos;

static void fallo(int linea, const char *que) {
    fallos++;
    printf("FALLO (línea %d): %s\n", linea, que);
}

#define EXIGIR(cond, que)                        \
    do {                                         \
        if (!(cond)) fallo(__LINE__, (que));      \
    } while (0)

// Igualdad de resultados: NaN con NaN cuenta como igual; el resto, con tolerancia.
static int igual(double a, double b) {
    if (a == b) return 1;
    if (a != a && b != b) return 1;
    double m = fmax(fabs(a), fabs(b));
    if (m < 1.0) m = 1.0;
    return fabs(a - b) <= 1e-9 * m;
}

// Compara el JIT con el intérprete sobre el mismo programa y las mismas entradas.
static int comparar(const char *programa, const double *entrada, int nin, int nout, double *salida) {
    size_t n = strlen(programa);
    double a[8], b[8];
    int ra = jit_interpretar((const uint8_t *)programa, n, entrada, nin, a, nout);
    JitFunc *f = jit_compilar((const uint8_t *)programa, n);
    if (!f) return 0;
    int rb = jit_eval(f, entrada, nin, b, nout);
    jit_libre(f);
    if (ra != rb) return 0;
    if (ra != 0) return 1;
    for (int i = 0; i < nout; i++) {
        if (!igual(a[i], b[i])) return 0;
        if (salida) salida[i] = b[i];
    }
    return 1;
}

static void prueba_basicas(void) {
    const double uno[1] = {1.0};
    const double dos[2] = {3.0, 4.0};
    double s[4];

    EXIGIR(comparar("{ 2 3 add }", NULL, 0, 1, s) && igual(s[0], 5.0), "{ 2 3 add }");
    EXIGIR(comparar("{ dup mul }", uno, 1, 1, s) && igual(s[0], 1.0), "{ dup mul }");
    EXIGIR(comparar("{ add }", dos, 2, 1, s) && igual(s[0], 7.0), "{ add }");
    EXIGIR(comparar("{ 10 sub 2 mul }", dos, 2, 1, s) && igual(s[0], -12.0), "{ 10 sub 2 mul }");
    EXIGIR(comparar("{ exch sub }", dos, 2, 1, s) && igual(s[0], 1.0), "{ exch sub }");
    EXIGIR(comparar("{ 1 0.5 gt { 10 } { 20 } ifelse }", NULL, 0, 1, s) && igual(s[0], 10.0),
           "ifelse verdadero");
    EXIGIR(comparar("{ 0 0.5 gt { 10 } { 20 } ifelse }", NULL, 0, 1, s) && igual(s[0], 20.0),
           "ifelse falso");
    EXIGIR(comparar("{ 7 0 { 5 } if }", NULL, 0, 1, s) && igual(s[0], 7.0), "if falso no toca la pila");
    EXIGIR(comparar("{ 90 sin }", NULL, 0, 1, s) && igual(s[0], 1.0), "{ 90 sin }");
    EXIGIR(comparar("{ 1 0 atan }", NULL, 0, 1, s) && igual(s[0], 90.0), "{ 1 0 atan }");
    EXIGIR(comparar("{ 2 10 exp }", NULL, 0, 1, s) && igual(s[0], 1024.0), "{ 2 10 exp }");
    EXIGIR(comparar("{ 1 1 copy }", NULL, 0, 2, s) && igual(s[0], 1.0) && igual(s[1], 1.0),
           "{ 1 1 copy }");
    EXIGIR(comparar("{ 7 8 9 3 1 roll }", NULL, 0, 3, s) && igual(s[0], 9.0) && igual(s[1], 7.0) &&
               igual(s[2], 8.0),
           "{ 7 8 9 3 1 roll }");
    EXIGIR(comparar("{ 5 6 1 index }", NULL, 0, 3, s) && igual(s[2], 5.0), "{ 5 6 1 index }");
    EXIGIR(comparar("{ 3 2 add 4 mul 1 sub }", NULL, 0, 1, s) && igual(s[0], 19.0), "aritmética");
    EXIGIR(comparar("{ true not }", NULL, 0, 1, s) && igual(s[0], 0.0), "{ true not }");
    EXIGIR(comparar("{ true false and }", NULL, 0, 1, s) && igual(s[0], 0.0), "and");
    EXIGIR(comparar("{ 6 3 bitshift }", NULL, 0, 1, s) && igual(s[0], 48.0), "bitshift");
}

// Delega en comparar() un montón de veces; el JIT y el intérprete deben coincidir.
static void prueba_entradas_varias(void) {
    double e[2];
    for (int i = -20; i <= 20; i++) {
        for (int k = -20; k <= 20; k += 7) {
            e[0] = i * 0.37;
            e[1] = k * 0.11;
            EXIGIR(comparar("{ dup mul exch dup mul add sqrt }", e, 2, 1, NULL), "módulo");
        }
    }
}

static void prueba_mandelbrot(void) {
    // Tres pasos de Mandelbrot sobre [x y zr zi], sin variables: todo con la pila.
    const char *paso =
        "2 copy dup mul exch dup mul add 4 lt "
        "{ 2 copy mul 2 mul 3 index add "
        "2 index dup mul 2 index dup mul sub 5 index add "
        "exch 4 2 roll pop pop } if ";
    char programa[1024];
    size_t n = 0;
    n += (size_t)snprintf(programa + n, sizeof programa - n, "{ 0 0 ");
    for (int i = 0; i < 3; i++) n += (size_t)snprintf(programa + n, sizeof programa - n, "%s", paso);
    snprintf(programa + n, sizeof programa - n, "}");
    for (int ix = -8; ix <= 4; ix++) {
        for (int iy = -6; iy <= 6; iy++) {
            double entrada[2];
            entrada[0] = ix * 0.25;
            entrada[1] = iy * 0.25;
            EXIGIR(comparar(programa, entrada, 2, 2, NULL), "mandelbrot");
        }
    }
}

static void prueba_bloque_repetido(void) {
    char programa[65536];
    size_t n = 0;
    n += (size_t)snprintf(programa + n, sizeof programa - n, "{ 0 ");
    for (int i = 0; i < 500; i++) n += (size_t)snprintf(programa + n, sizeof programa - n, "1 add ");
    snprintf(programa + n, sizeof programa - n, "}");
    JitFunc *f = jit_compilar((const uint8_t *)programa, strlen(programa));
    EXIGIR(f != NULL, "el bloque repetido no compila");
    if (f) {
        EXIGIR(jit_bucles(f) >= 1, "el bloque repetido no se detectó como bucle");
        double s = 0;
        EXIGIR(jit_eval(f, NULL, 0, &s, 1) == 0 && igual(s, 500.0), "el bucle repetido da otro valor");
        jit_libre(f);
    }

    // El mismo bloque repetido con una bifurcación dentro.
    n = 0;
    n += (size_t)snprintf(programa + n, sizeof programa - n, "{ 0 ");
    for (int i = 0; i < 200; i++)
        n += (size_t)snprintf(programa + n, sizeof programa - n, "dup 3 gt { 1 sub } { 1 add } ifelse ");
    snprintf(programa + n, sizeof programa - n, "}");
    EXIGIR(comparar(programa, NULL, 0, 1, NULL), "el bloque repetido con ifelse falla");
}

static unsigned azar(unsigned *estado) {
    unsigned x = *estado;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    *estado = x;
    return x % 1000;
}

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

static const char *const BINARIAS[] = {"add", "sub",  "mul", "div",  "idiv", "mod",
                                       "and", "or",   "xor", "atan", "exp",  "bitshift",
                                       "eq",  "ne",   "gt",  "ge",   "lt",   "le"};
static const char *const UNARIAS[] = {"neg", "abs",      "sqrt",     "sin",    "cos",
                                     "ln",  "log",      "floor",    "ceiling", "round",
                                     "truncate", "not",  "cvi",      "cvr"};
static const char *const CONSTANTES[] = {"0", "1", "2", "-1", "0.5", "-0.25", "3", "45", "100", "-2.5", "0.125"};

// Genera un programa con efecto de pila acotado: nunca saca de la pila vacía.
static void generar_programa(Programa *p, unsigned *estado, int pasos) {
    prog(p, "{ ");
    int prof = 0;
    for (int i = 0; i < pasos; i++) {
        unsigned r = azar(estado);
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
        } else if (prof >= 2 && r < 64) {
            prog(p, "1 index ");
        } else if (prof >= 4 && r < 66) {
            prog(p, "2 1 roll ");
            prof -= 2;
        } else {
            prog(p, CONSTANTES[azar(estado) % (sizeof CONSTANTES / sizeof *CONSTANTES)]);
            prog(p, " ");
            prof++;
        }
    }
    prog(p, "}");
}

static void prueba_aleatorias(void) {
    unsigned estado = 12345u;
    for (int i = 0; i < 80; i++) {
        Programa p = {{0}, 0};
        generar_programa(&p, &estado, 15 + (int)(azar(&estado) % 40));
        double entrada[3];
        int nin = 1 + (int)(azar(&estado) % 3);
        for (int k = 0; k < nin; k++) entrada[k] = ((double)(azar(&estado) % 2000) - 1000.0) / 500.0;
        int nout = 1 + (int)(azar(&estado) % 2);
        EXIGIR(comparar(p.texto, entrada, nin, nout, NULL), p.texto);
    }
}

static void prueba_errores(void) {
    const char *malos[] = {"{ 1 foo }", "{ 1", "1 }", "{ 1 } 2", "{ { 1 } }", ""};
    for (size_t i = 0; i < sizeof malos / sizeof *malos; i++)
        EXIGIR(jit_compilar((const uint8_t *)malos[i], strlen(malos[i])) == NULL, malos[i]);

    // copy con operando no constante: no se compila.
    const char *dinamico = "{ 1 1 add copy }";
    EXIGIR(jit_compilar((const uint8_t *)dinamico, strlen(dinamico)) == NULL, "copy no constante");

    // Desbordamiento en tiempo de ejecución: 250 empujes con 10 entradas.
    char programa[2048];
    size_t n = (size_t)snprintf(programa, sizeof programa, "{ ");
    for (int i = 0; i < 250; i++) n += (size_t)snprintf(programa + n, sizeof programa - n, "1 ");
    snprintf(programa + n, sizeof programa - n, "}");
    JitFunc *f = jit_compilar((const uint8_t *)programa, strlen(programa));
    EXIGIR(f != NULL, "250 empujes deben compilar");
    if (f) {
        double entrada[10] = {0}, salida[1];
        EXIGIR(jit_eval(f, entrada, 10, salida, 1) == -1, "desbordamiento de pila");
        jit_libre(f);
    }
    EXIGIR(jit_interpretar((const uint8_t *)programa, strlen(programa), (const double[10]){0}, 10,
                           (double[1]){0}, 1) == -1,
           "el intérprete también desborda");

    // Falta de pila: add con una sola entrada.
    const char *corto = "{ add }";
    JitFunc *g = jit_compilar((const uint8_t *)corto, strlen(corto));
    EXIGIR(g != NULL, "{ add } compila");
    if (g) {
        double salida[1];
        EXIGIR(jit_eval(g, (const double[1]){5}, 1, salida, 1) == -1, "falta de pila");
        jit_libre(g);
    }
}

int main(void) {
    if (!jit_disponible()) {
        printf("sin compilador nativo en esta arquitectura: no hay nada que probar\n");
        return 0;
    }
    prueba_basicas();
    prueba_entradas_varias();
    prueba_mandelbrot();
    prueba_bloque_repetido();
    prueba_aleatorias();
    prueba_errores();
    if (fallos) {
        printf("%d fallos\n", fallos);
        return 1;
    }
    printf("todo bien\n");
    return 0;
}
