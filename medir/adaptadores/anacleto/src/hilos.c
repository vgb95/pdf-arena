// hilos.c: pool de hilos perezoso y utilidades de concurrencia de Anacleto.
//
// Ataca a todos los monstruos: lo caro es rasterizar y este módulo reparte el
// rasterizado por bandas entre los núcleos. Se nota sobre todo en los que
// llenan la página de elementos caros (fractal, abismo, malla, oráculo,
// guiones, ovillo): cada banda es independiente y el reparto dinámico evita
// que una banda lenta deje parados a los demás núcleos.
//
// - Pool perezoso: los trabajadores nacen en la primera tarea, no en
//   pool_nuevo, y se reutilizan en todas las siguientes.
// - Cola sin cerrojos: un índice atómico que cada trabajador reserva con
//   fetch-add; las bandas caras no bloquean a nadie.
// - Barrera de fin de tarea: mutex, dos condiciones y una generación (macOS no
//   tiene pthread_barrier).
// - Al crear los hilos, el que llama espera a que todos estén esperando tarea
//   antes de repartir la primera: si no, uno podría perder el aviso.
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
#include "anacleto.h"

#include <limits.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

// ------------------------------------------------------------------- núcleos

int hilos_nucleos_sistema(void) {
#if defined(__APPLE__)
    int n = 0;
    size_t tam = sizeof n;
    if (sysctlbyname("hw.ncpu", &n, &tam, NULL, 0) == 0 && n > 0) return n;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 0 && n <= INT_MAX) return (int)n;
#endif
    return 1;
}

// Tope de ANACLETO_HILOS: 0 si no está o no es un entero positivo.
static int tope_entorno(void) {
    const char *v = getenv("ANACLETO_HILOS");
    if (!v || !*v) return 0;
    char *fin = NULL;
    long n = strtol(v, &fin, 10);
    if (fin == v || *fin != '\0' || n < 1) return 0;
    return n > INT_MAX ? INT_MAX : (int)n;
}

int hilos_nucleos_entorno(int pedidos) {
    int n = hilos_nucleos_sistema();
    if (pedidos > 0 && pedidos < n) n = pedidos;
    int tope = tope_entorno();
    if (tope > 0 && tope < n) n = tope;
    return n < 1 ? 1 : n;
}

// ---------------------------------------------------------------------- pool

struct Pool {
    int nucleos;             // hilos por tarea, incluido el que llama
    int trabajadores;        // hilos creados (nucleos - 1) tras el primer uso
    pthread_t *hilos;
    pthread_mutex_t cerrojo;
    pthread_cond_t aviso;    // despierta a los trabajadores al empezar tarea
    pthread_cond_t fin;      // avisa de cada trabajador que acaba
    unsigned long generacion;
    int terminados;
    int listos;
    int cerrado;
    AtomicoLargo siguiente;  // próximo elemento de la tarea en curso
    AtomicoLargo reparto;    // identidades de los trabajadores
    void (*tarea)(void *, int, int);
    void *ctx;
    int n;
};

static _Thread_local int hilo_actual;

int pool_hilo(void) {
    return hilo_actual;
}

// Reparte los elementos de la tarea en curso hasta agotarlos.
static void ejecutar(Pool *p, void (*f)(void *, int, int), void *ctx, int n) {
    for (;;) {
        long i = atomico_largo_siguiente(&p->siguiente);
        if (i >= n) break;
        f(ctx, (int)i, n);
    }
}

// Cuerpo de cada trabajador: espera una generación nueva, reparte elementos y
// avisa de que ha terminado.
static void *trabajador(void *arg) {
    Pool *p = arg;
    hilo_actual = (int)atomico_largo_siguiente(&p->reparto);
    pthread_mutex_lock(&p->cerrojo);
    p->listos++;
    pthread_cond_signal(&p->fin);
    unsigned long vista = p->generacion;
    for (;;) {
        while (!p->cerrado && p->generacion == vista)
            pthread_cond_wait(&p->aviso, &p->cerrojo);
        if (p->cerrado) break;
        vista = p->generacion;
        void (*f)(void *, int, int) = p->tarea;
        void *ctx = p->ctx;
        int n = p->n;
        pthread_mutex_unlock(&p->cerrojo);
        ejecutar(p, f, ctx, n);
        pthread_mutex_lock(&p->cerrojo);
        p->terminados++;
        pthread_cond_signal(&p->fin);
    }
    pthread_mutex_unlock(&p->cerrojo);
    return NULL;
}

// Crea los trabajadores la primera vez. Si el sistema no deja crear alguno, el
// pool sigue con los que haya (o en secuencial).
static void asegura_trabajadores(Pool *p) {
    if (p->hilos) return;
    int cuantos = p->nucleos - 1;
    pthread_t *t = a_calloc((size_t)cuantos, sizeof *t);
    if (!t) {
        p->nucleos = 1;
        return;
    }
    int creados = 0;
    for (int i = 0; i < cuantos; i++) {
        if (pthread_create(&t[i], NULL, trabajador, p) != 0) break;
        creados++;
    }
    p->hilos = t;
    p->trabajadores = creados;
    p->nucleos = creados + 1;
    if (creados > 0) {
        pthread_mutex_lock(&p->cerrojo);
        while (p->listos < creados) pthread_cond_wait(&p->fin, &p->cerrojo);
        pthread_mutex_unlock(&p->cerrojo);
    }
}

Pool *pool_nuevo(int n) {
    Pool *p = a_calloc(1, sizeof *p);
    if (!p) return NULL;
    if (pthread_mutex_init(&p->cerrojo, NULL) != 0) {
        free(p);
        return NULL;
    }
    if (pthread_cond_init(&p->aviso, NULL) != 0) {
        pthread_mutex_destroy(&p->cerrojo);
        free(p);
        return NULL;
    }
    if (pthread_cond_init(&p->fin, NULL) != 0) {
        pthread_cond_destroy(&p->aviso);
        pthread_mutex_destroy(&p->cerrojo);
        free(p);
        return NULL;
    }
    p->nucleos = hilos_nucleos_entorno(n);
    atomico_largo_inicia(&p->siguiente, 0);
    atomico_largo_inicia(&p->reparto, 1);
    return p;
}

int pool_nucleos(const Pool *p) {
    return p ? p->nucleos : 1;
}

void pool_paralelo(Pool *p, void (*f)(void *ctx, int i, int n), void *ctx, int n) {
    if (!f || n <= 0) return;
    hilo_actual = 0;
    if (!p) {
        for (int i = 0; i < n; i++) f(ctx, i, n);
        return;
    }
    if (p->nucleos > 1 && n > 1) {
        asegura_trabajadores(p);
        if (p->nucleos > 1) {
            pthread_mutex_lock(&p->cerrojo);
            p->tarea = f;
            p->ctx = ctx;
            p->n = n;
            atomico_largo_guarda(&p->siguiente, 0);
            p->terminados = 0;
            p->generacion++;
            pthread_cond_broadcast(&p->aviso);
            pthread_mutex_unlock(&p->cerrojo);

            ejecutar(p, f, ctx, n);

            pthread_mutex_lock(&p->cerrojo);
            while (p->terminados < p->trabajadores) pthread_cond_wait(&p->fin, &p->cerrojo);
            p->terminados = 0;
            pthread_mutex_unlock(&p->cerrojo);
            return;
        }
    }
    for (int i = 0; i < n; i++) f(ctx, i, n);
}

void pool_libre(Pool *p) {
    if (!p) return;
    if (p->hilos) {
        pthread_mutex_lock(&p->cerrojo);
        p->cerrado = 1;
        pthread_cond_broadcast(&p->aviso);
        pthread_mutex_unlock(&p->cerrojo);
        for (int i = 0; i < p->trabajadores; i++) pthread_join(p->hilos[i], NULL);
        free(p->hilos);
    }
    pthread_cond_destroy(&p->fin);
    pthread_cond_destroy(&p->aviso);
    pthread_mutex_destroy(&p->cerrojo);
    free(p);
}

// ----------------------------------------------------------------- acumulador

// Dobles entre ranuras: 16 * 8 = 128 bytes, más que una línea de caché, para
// que dos hilos nunca escriban en la misma.
#define ACUMULADOR_PASO 16

struct Acumulador {
    double *valores;
    int hilos;
};

Acumulador *acumulador_nuevo(int hilos) {
    if (hilos < 1) hilos = 1;
    Acumulador *a = a_calloc(1, sizeof *a);
    if (!a) return NULL;
    a->valores = a_calloc((size_t)hilos * ACUMULADOR_PASO, sizeof *a->valores);
    if (!a->valores) {
        free(a);
        return NULL;
    }
    a->hilos = hilos;
    return a;
}

void acumulador_suma(Acumulador *a, int hilo, double v) {
    if (!a) return;
    if (hilo < 0) hilo = 0;
    if (hilo >= a->hilos) hilo = a->hilos - 1;
    a->valores[(size_t)hilo * ACUMULADOR_PASO] += v;
}

double acumulador_total(const Acumulador *a) {
    if (!a) return 0.0;
    double total = 0.0;
    for (int i = 0; i < a->hilos; i++) total += a->valores[(size_t)i * ACUMULADOR_PASO];
    return total;
}

void acumulador_libre(Acumulador *a) {
    if (!a) return;
    free(a->valores);
    free(a);
}
