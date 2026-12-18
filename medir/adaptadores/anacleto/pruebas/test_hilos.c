// test_hilos.c: pruebas del módulo de hilos de Anacleto.
//
// Cubre el reparto entre núcleos (10^6 valores sumados en paralelo), la
// barrera de fin de tarea con tareas repetidas, el anidamiento de tareas, los
// lotes de reserva, los atómicos, el acumulador por hilo (y su ranura) y el
// reparto por franjas. Devuelve 0 si todo pasa.
//
//   cc -std=c11 -Wall -Wextra -O2 -pthread -I include -I src \
//      src/hilos.c pruebas/test_hilos.c -o test_hilos && ./test_hilos
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "hilos.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int fallos;

#define COMPROBAR(cond)                                                      \
    do {                                                                     \
        if (!(cond)) {                                                       \
            fprintf(stderr, "%s:%d: falla: %s\n", __FILE__, __LINE__, #cond); \
            fallos++;                                                        \
        }                                                                    \
    } while (0)

// ------------------------------------------------------------------- franjas

static void prueba_franjas(void) {
    static const long totales[] = {0, 1, 5, 100, 1000000};
    static const int partes[] = {1, 2, 3, 7, 16, 100};
    for (size_t t = 0; t < sizeof totales / sizeof totales[0]; t++) {
        for (size_t k = 0; k < sizeof partes / sizeof partes[0]; k++) {
            int piezas = partes[k];
            long total = totales[t];
            long cubierto = 0;
            for (int i = 0; i < piezas; i++) {
                Franja f = franja_de(i, piezas, total);
                COMPROBAR(f.inicio == cubierto);
                COMPROBAR(f.fin >= f.inicio);
                COMPROBAR(franja_largo(f) == total / piezas + (i < total % piezas ? 1 : 0));
                cubierto = f.fin;
            }
            COMPROBAR(cubierto == total);
        }
    }
    Franja fuera = franja_de(5, 4, 10);
    COMPROBAR(fuera.inicio == 10 && fuera.fin == 10);
    Franja una = franja_de(0, 0, 7);
    COMPROBAR(una.inicio == 0 && una.fin == 7);
}

// --------------------------------------------------------------- pool básico

typedef struct {
    int *orden;
    int siguiente;
} CtxOrden;

// Solo vale sin concurrencia (pool NULL o de un núcleo): siguiente no es atómico.
static void apunta(void *vc, int i, int n) {
    (void)n;
    CtxOrden *c = vc;
    c->orden[c->siguiente++] = i;
}

static void cuenta_llamada(void *vc, int i, int n) {
    (void)i;
    (void)n;
    (*(int *)vc)++;
}

static void prueba_basico(void) {
    enum { N = 64 };
    int orden[N];
    CtxOrden c = {orden, 0};

    pool_paralelo(NULL, apunta, &c, N);
    COMPROBAR(c.siguiente == N);
    for (int i = 0; i < N; i++) COMPROBAR(orden[i] == i);

    int veces = 0;
    pool_paralelo(NULL, cuenta_llamada, &veces, 0);
    COMPROBAR(veces == 0);
    pool_paralelo(NULL, cuenta_llamada, &veces, 1);
    COMPROBAR(veces == 1);

    Pool *p = pool_nuevo(1);
    COMPROBAR(p != NULL);
    COMPROBAR(pool_nucleos(p) == 1);
    pool_paralelo(p, cuenta_llamada, &veces, 1);
    COMPROBAR(veces == 2);
    pool_libre(p);
    pool_libre(NULL);
}

// ------------------------------------------------------------ núcleos y tope

static void prueba_entorno(void) {
    const char *nombre = "ANACLETO_HILOS";
    char viejo[64];
    int habia = 0;
    const char *v = getenv(nombre);
    if (v && strlen(v) < sizeof viejo) {
        snprintf(viejo, sizeof viejo, "%s", v);
        habia = 1;
    }

    int sistema = hilos_nucleos_sistema();
    COMPROBAR(sistema >= 1);

    unsetenv(nombre);
    COMPROBAR(hilos_nucleos_entorno(0) == sistema);
    COMPROBAR(hilos_nucleos_entorno(1) == 1);
    COMPROBAR(hilos_nucleos_entorno(sistema + 1000) == sistema);

    setenv(nombre, "1", 1);
    COMPROBAR(hilos_nucleos_entorno(0) == 1);
    Pool *p = pool_nuevo(0);
    COMPROBAR(p != NULL);
    COMPROBAR(pool_nucleos(p) == 1);
    enum { N = 32 };
    int orden[N];
    CtxOrden c = {orden, 0};
    pool_paralelo(p, apunta, &c, N);
    COMPROBAR(c.siguiente == N);
    for (int i = 0; i < N; i++) COMPROBAR(orden[i] == i);
    pool_libre(p);

    setenv(nombre, "2", 1);
    int dos = hilos_nucleos_entorno(0);
    COMPROBAR(dos >= 1 && dos <= 2 && dos <= sistema);

    setenv(nombre, "0", 1);
    COMPROBAR(hilos_nucleos_entorno(0) == sistema);
    setenv(nombre, "basura", 1);
    COMPROBAR(hilos_nucleos_entorno(0) == sistema);

    Pool *grande = pool_nuevo(1000000);
    COMPROBAR(pool_nucleos(grande) == sistema);
    pool_libre(grande);

    if (habia) setenv(nombre, viejo, 1);
    else unsetenv(nombre);
}

// -------------------------------------------------------- reparto sin perder

typedef struct {
    int *visto;
} CtxIndices;

static void marca_indice(void *vc, int i, int n) {
    (void)n;
    CtxIndices *c = vc;
    c->visto[i]++;  // cada i lo toca un solo hilo
}

static void prueba_indices(void) {
    enum { N = 1000 };
    int visto[N];
    memset(visto, 0, sizeof visto);
    CtxIndices c = {visto};
    Pool *p = pool_nuevo(0);
    COMPROBAR(p != NULL);
    pool_paralelo(p, marca_indice, &c, N);
    for (int i = 0; i < N; i++) COMPROBAR(visto[i] == 1);
    pool_libre(p);
}

// ------------------------------------------------ suma de 10^6 en paralelo

enum { VALORES = 1000000, BLOQUES = 1000 };

static double valores[VALORES];

typedef struct {
    double parcial[BLOQUES];
    Acumulador *acum;
    AtomicoDoble atomico;
} CtxSuma;

// Valores múltiplos de 1/1024: cualquier orden de suma da el mismo resultado
// exacto mientras el numerador no pase de 2^53.
static double suma_bloque(int i) {
    int ini = i * (VALORES / BLOQUES);
    double s = 0.0;
    for (int k = ini; k < ini + VALORES / BLOQUES; k++) s += valores[k];
    return s;
}

static double total_secuencial(void) {
    double s = 0.0;
    for (int i = 0; i < VALORES; i++) s += valores[i];
    return s;
}

static void bloque_en_parcial(void *vc, int i, int n) {
    (void)n;
    CtxSuma *c = vc;
    c->parcial[i] = suma_bloque(i);
}

static void bloque_en_acumulador(void *vc, int i, int n) {
    (void)n;
    CtxSuma *c = vc;
    acumulador_suma(c->acum, pool_hilo(), suma_bloque(i));
}

static void bloque_en_atomico(void *vc, int i, int n) {
    (void)n;
    CtxSuma *c = vc;
    atomico_doble_suma(&c->atomico, suma_bloque(i));
}

static void prueba_suma_millon(void) {
    for (int i = 0; i < VALORES; i++) valores[i] = (double)(i % 1000) / 1024.0;
    double esperado = total_secuencial();

    Pool *p = pool_nuevo(0);
    COMPROBAR(p != NULL);
    CtxSuma c;
    memset(&c, 0, sizeof c);

    pool_paralelo(p, bloque_en_parcial, &c, BLOQUES);
    double total = 0.0;
    for (int i = 0; i < BLOQUES; i++) total += c.parcial[i];
    COMPROBAR(total == esperado);

    c.acum = acumulador_nuevo(pool_nucleos(p));
    COMPROBAR(c.acum != NULL);
    pool_paralelo(p, bloque_en_acumulador, &c, BLOQUES);
    COMPROBAR(acumulador_total(c.acum) == esperado);
    acumulador_libre(c.acum);

    atomico_doble_inicia(&c.atomico, 0.0);
    pool_paralelo(p, bloque_en_atomico, &c, BLOQUES);
    COMPROBAR(atomico_doble_carga(&c.atomico) == esperado);

    pool_libre(p);
}

// ----------------------------------------------------------------- atómicos

static void uno_en_doble(void *vc, int i, int n) {
    (void)i;
    (void)n;
    atomico_doble_suma((AtomicoDoble *)vc, 1.0);
}

static void prueba_atomico_doble(void) {
    enum { N = 200000 };
    Pool *p = pool_nuevo(0);
    COMPROBAR(p != NULL);
    AtomicoDoble total;
    atomico_doble_inicia(&total, 0.0);
    pool_paralelo(p, uno_en_doble, &total, N);
    COMPROBAR(atomico_doble_carga(&total) == (double)N);
    pool_libre(p);
}

static void uno_en_contador(void *vc, int i, int n) {
    (void)i;
    (void)n;
    atomico_largo_suma((AtomicoLargo *)vc, 1);
}

static void prueba_contador(void) {
    enum { N = 1000000 };
    Pool *p = pool_nuevo(0);
    COMPROBAR(p != NULL);
    AtomicoLargo contador;
    atomico_largo_inicia(&contador, 0);
    pool_paralelo(p, uno_en_contador, &contador, N);
    COMPROBAR(atomico_largo_carga(&contador) == N);
    pool_libre(p);
}

// ------------------------------------------------------ acumulador por hilo

typedef struct {
    Acumulador *acum;
    int hilos[1000];
} CtxHilo;

static void uno_por_hilo(void *vc, int i, int n) {
    (void)n;
    CtxHilo *c = vc;
    int h = pool_hilo();
    c->hilos[i] = h;
    acumulador_suma(c->acum, h, 1.0);
}

static void prueba_hilo_actual(void) {
    enum { N = 1000 };
    Pool *p = pool_nuevo(0);
    COMPROBAR(p != NULL);
    int nucleos = pool_nucleos(p);
    Acumulador *a = acumulador_nuevo(nucleos);
    COMPROBAR(a != NULL);
    CtxHilo c;
    memset(&c, 0, sizeof c);
    c.acum = a;
    pool_paralelo(p, uno_por_hilo, &c, N);
    for (int i = 0; i < N; i++) COMPROBAR(c.hilos[i] >= 0 && c.hilos[i] < nucleos);
    COMPROBAR(acumulador_total(a) == (double)N);
    acumulador_libre(a);
    pool_libre(p);
}

// ------------------------------------------------ barrera en tareas repetidas

static void prueba_tareas_repetidas(void) {
    Pool *p = pool_nuevo(4);
    COMPROBAR(p != NULL);
    AtomicoLargo contador;
    atomico_largo_inicia(&contador, 0);
    long esperado = 0;
    for (int r = 0; r < 500; r++) {
        int n = 1 + r % 13;
        pool_paralelo(p, uno_en_contador, &contador, n);
        esperado += n;
    }
    COMPROBAR(atomico_largo_carga(&contador) == esperado);
    pool_libre(p);
}

static void prueba_pools_repetidos(void) {
    for (int r = 0; r < 10; r++) {
        Pool *p = pool_nuevo(4);
        COMPROBAR(p != NULL);
        AtomicoLargo contador;
        atomico_largo_inicia(&contador, 0);
        pool_paralelo(p, uno_en_contador, &contador, 100);
        COMPROBAR(atomico_largo_carga(&contador) == 100);
        pool_libre(p);
    }
}

// -------------------------------------------------------------- anidamiento

enum { ANIDADA_N = 97, ANIDADA_M = 7 };

typedef struct {
    Pool *pool;
    Acumulador *acum;
    int nucleos;
    int *esperado;      // por hilo: próximo índice que debe dar la anidada
    int *hechas;        // por hilo: llamadas de la anidada
    int *desordenadas;  // por hilo: índices fuera de orden
    AtomicoLargo fuera; // llamadas con hilo fuera de rango
} CtxAnidada;

static void anidada_interna(void *vc, int i, int n) {
    (void)n;
    CtxAnidada *c = vc;
    int h = pool_hilo();
    if (h < 0 || h >= c->nucleos) {
        atomico_largo_suma(&c->fuera, 1);
        return;
    }
    if (i != c->esperado[h]) c->desordenadas[h]++;
    c->esperado[h] = i + 1;
    c->hechas[h]++;
}

static void anidada_externa(void *vc, int i, int n) {
    (void)i;
    (void)n;
    CtxAnidada *c = vc;
    int h = pool_hilo();
    if (h < 0 || h >= c->nucleos) {
        atomico_largo_suma(&c->fuera, 1);
        return;
    }
    // La ranura se resuelve una vez: la anidada no debe cambiarla.
    double *ranura = acumulador_ranura(c->acum, h);
    if (!ranura) {
        atomico_largo_suma(&c->fuera, 1);
        return;
    }
    *ranura += 1.0;
    c->esperado[h] = 0;
    pool_paralelo(c->pool, anidada_interna, c, ANIDADA_M);
    if (c->esperado[h] != ANIDADA_M) c->desordenadas[h]++;
    *ranura += 1.0;
}

static void prueba_anidamiento(void) {
    Pool *p = pool_nuevo(0);
    COMPROBAR(p != NULL);
    if (!p) return;
    CtxAnidada c;
    memset(&c, 0, sizeof c);
    c.pool = p;
    c.nucleos = pool_nucleos(p);
    c.acum = acumulador_nuevo(c.nucleos);
    c.esperado = calloc((size_t)c.nucleos, sizeof *c.esperado);
    c.hechas = calloc((size_t)c.nucleos, sizeof *c.hechas);
    c.desordenadas = calloc((size_t)c.nucleos, sizeof *c.desordenadas);
    atomico_largo_inicia(&c.fuera, 0);
    COMPROBAR(c.acum != NULL && c.esperado && c.hechas && c.desordenadas);
    if (c.acum && c.esperado && c.hechas && c.desordenadas) {
        pool_paralelo(p, anidada_externa, &c, ANIDADA_N);
        COMPROBAR(pool_hilo() == 0);
        COMPROBAR(atomico_largo_carga(&c.fuera) == 0);
        int hechas = 0, desordenadas = 0;
        for (int h = 0; h < c.nucleos; h++) {
            hechas += c.hechas[h];
            desordenadas += c.desordenadas[h];
        }
        COMPROBAR(hechas == ANIDADA_N * ANIDADA_M);
        COMPROBAR(desordenadas == 0);
        COMPROBAR(acumulador_total(c.acum) == 2.0 * ANIDADA_N);
    }
    free(c.esperado);
    free(c.hechas);
    free(c.desordenadas);
    acumulador_libre(c.acum);
    pool_libre(p);
}

// ------------------------------------------------------------------- lotes

typedef struct {
    int n;
    int nucleos;
    int *visto;
    int *anterior;   // por hilo: último índice que procesó
    int *seguidos;   // por hilo: veces que el índice siguió al anterior
    AtomicoLargo fuera;
    AtomicoLargo mal_n;
} CtxLotes;

static void lote_callback(void *vc, int i, int n) {
    CtxLotes *c = vc;
    if (n != c->n) {
        atomico_largo_suma(&c->mal_n, 1);
        return;
    }
    if (i < 0 || i >= n) {
        atomico_largo_suma(&c->fuera, 1);
        return;
    }
    c->visto[i]++;
    int h = pool_hilo();
    if (h < 0 || h >= c->nucleos) {
        atomico_largo_suma(&c->fuera, 1);
        return;
    }
    if (c->anterior[h] == i - 1) c->seguidos[h]++;
    c->anterior[h] = i;
}

static void lotes_con(Pool *p, int n) {
    int nucleos = pool_nucleos(p);
    CtxLotes c;
    memset(&c, 0, sizeof c);
    c.n = n;
    c.nucleos = nucleos;
    c.visto = calloc((size_t)n, sizeof *c.visto);
    c.anterior = malloc((size_t)nucleos * sizeof *c.anterior);
    c.seguidos = calloc((size_t)nucleos, sizeof *c.seguidos);
    atomico_largo_inicia(&c.fuera, 0);
    atomico_largo_inicia(&c.mal_n, 0);
    COMPROBAR(c.visto != NULL && c.anterior != NULL && c.seguidos != NULL);
    if (c.visto && c.anterior && c.seguidos) {
        for (int h = 0; h < nucleos; h++) c.anterior[h] = -2;
        pool_paralelo(p, lote_callback, &c, n);
        COMPROBAR(atomico_largo_carga(&c.fuera) == 0);
        COMPROBAR(atomico_largo_carga(&c.mal_n) == 0);
        int perdidos = 0;
        for (int i = 0; i < n; i++)
            if (c.visto[i] != 1) perdidos++;
        COMPROBAR(perdidos == 0);
        // Con 4 o más elementos por reserva, un lote completo da índices
        // consecutivos; n >= 32 * nucleos garantiza lote >= 4.
        int seguidos = 0;
        for (int h = 0; h < nucleos; h++) seguidos += c.seguidos[h];
        if (n >= 32 * nucleos) COMPROBAR(seguidos > 0);
    }
    free(c.visto);
    free(c.anterior);
    free(c.seguidos);
}

static void prueba_lotes(void) {
    // Tamaños alrededor de los cortes del lote y otros que no son múltiplos.
    static const int tamanos[] = {1,  2,   3,   7,   8,   9,    15,   16,   17,
                                  31, 33,  64,  100, 1000, 1003, 4097, 100003};
    Pool *varios = pool_nuevo(0);
    Pool *uno = pool_nuevo(1);
    COMPROBAR(varios != NULL && uno != NULL);
    for (size_t t = 0; t < sizeof tamanos / sizeof tamanos[0]; t++) {
        if (varios) lotes_con(varios, tamanos[t]);
        if (uno) lotes_con(uno, tamanos[t]);
    }
    pool_libre(varios);
    pool_libre(uno);
}

// ------------------------------------------------------ ranura del acumulador

static void suma_por_ranura(void *vc, int i, int n) {
    (void)i;
    (void)n;
    Acumulador *a = vc;
    // Resuelve la ranura una vez y suma muchas veces por ella.
    double *ranura = acumulador_ranura(a, pool_hilo());
    if (!ranura) return;
    for (int k = 0; k < 100; k++) *ranura += 0.25;
}

static void prueba_acumulador_ranura(void) {
    Acumulador *a = acumulador_nuevo(3);
    COMPROBAR(a != NULL);
    if (a) {
        double *r0 = acumulador_ranura(a, 0);
        double *r1 = acumulador_ranura(a, 1);
        double *r2 = acumulador_ranura(a, 2);
        COMPROBAR(r0 && r1 && r2);
        COMPROBAR(r0 != r1 && r1 != r2 && r0 != r2);
        // Las ranuras de dos hilos nunca comparten línea de caché.
        COMPROBAR((uintptr_t)r0 % 64 == 0);
        COMPROBAR((size_t)((char *)r1 - (char *)r0) >= 64);
        COMPROBAR(acumulador_ranura(a, -5) == r0);
        COMPROBAR(acumulador_ranura(a, 99) == r2);
        for (int k = 0; k < 1000; k++) *r2 += 1.0;
        acumulador_suma(a, 2, 0.5);
        COMPROBAR(acumulador_total(a) == 1000.5);
        COMPROBAR(acumulador_ranura(NULL, 0) == NULL);
        acumulador_libre(a);
    }

    Pool *p = pool_nuevo(0);
    COMPROBAR(p != NULL);
    if (p) {
        Acumulador *b = acumulador_nuevo(pool_nucleos(p));
        COMPROBAR(b != NULL);
        if (b) {
            pool_paralelo(p, suma_por_ranura, b, 1000);
            COMPROBAR(acumulador_total(b) == 1000 * 100 * 0.25);
            acumulador_libre(b);
        }
        pool_libre(p);
    }
}

int main(void) {
    COMPROBAR(pool_hilo() == 0);
    prueba_franjas();
    prueba_basico();
    prueba_entorno();
    prueba_indices();
    prueba_suma_millon();
    prueba_atomico_doble();
    prueba_contador();
    prueba_hilo_actual();
    prueba_tareas_repetidas();
    prueba_pools_repetidos();
    prueba_anidamiento();
    prueba_lotes();
    prueba_acumulador_ranura();
    if (fallos) {
        fprintf(stderr, "test_hilos: %d fallos\n", fallos);
        return 1;
    }
    printf("test_hilos: todo bien\n");
    return 0;
}
