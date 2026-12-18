// hilos.h: reparto entre núcleos, atómicos y franjas de Anacleto.
//
// Ataca a todos los monstruos: lo caro es rasterizar y este módulo reparte el
// rasterizado por bandas entre los núcleos sin crear hilos por tarea.
//
// El pool es perezoso: pool_nuevo no lanza ningún hilo; la primera tarea crea
// los trabajadores. La cola de trabajo es un índice atómico que cada
// trabajador reserva con fetch-add: sin cerrojos en el reparto y con
// equilibrio de carga aunque unas bandas cuesten más que otras. La barrera de
// fin de tarea es un mutex con dos condiciones y una generación, porque macOS
// no trae pthread_barrier. Se usa pthreads en macOS y en Linux.
#ifndef ANACLETO_HILOS_H
#define ANACLETO_HILOS_H

#include <stdatomic.h>
#include <stddef.h>

// ------------------------------------------------------------------- núcleos

// Núcleos lógicos del sistema: sysctl hw.ncpu en macOS y sysconf en Linux.
// Nunca menos de 1.
int hilos_nucleos_sistema(void);

// Núcleos efectivos de una tarea: pedidos <= 0 significa todos, limitado por
// los del sistema y por ANACLETO_HILOS (un entero positivo; cualquier otro
// valor se ignora). Nunca menos de 1.
int hilos_nucleos_entorno(int pedidos);

// ---------------------------------------------------------------------- pool

typedef struct Pool Pool;

// Crea el pool sin lanzar ningún hilo todavía (perezoso). n <= 0: todos los
// núcleos. Devuelve NULL si no hay memoria.
Pool *pool_nuevo(int n);

// Hilos que trabajan a la vez en una tarea, incluido el que llama. Con NULL
// devuelve 1 (ejecución secuencial). Puede bajar si el sistema no deja crear
// todos los hilos.
int pool_nucleos(const Pool *p);

// Ejecuta f(ctx, i, n) para todo i de [0, n) repartido entre los hilos y vuelve
// cuando todos han terminado (barrera de fin de tarea). Los índices los
// reservan los trabajadores con un atómico, de uno en uno o por lotes cuando
// hay muchos elementos, así que el reparto no bloquea y se equilibra solo. Con
// p NULL o con un solo núcleo se ejecuta en orden en el hilo que llama. Un
// mismo pool no admite dos tareas a la vez; llamada desde dentro de una tarea
// se ejecuta en serie en ese hilo, sin anidar la barrera.
void pool_paralelo(Pool *p, void (*f)(void *ctx, int i, int n), void *ctx, int n);

// Índice del trabajador actual dentro de una tarea de pool_paralelo
// (0..pool_nucleos-1): 0 es el que llama y cada trabajador conserva el suyo.
// Fuera de una tarea vale 0. Una llamada anidada a pool_paralelo no lo cambia.
// Sirve de ranura para el Acumulador o para estado por hilo.
int pool_hilo(void);

// Cierra y junta los hilos creados y libera el pool. Admite NULL. Solo se llama
// cuando no hay ninguna tarea en curso.
void pool_libre(Pool *p);

// ------------------------------------------------------------------- atómicos

// Contador atómico portable (C11). Consistencia secuencial: de sobra para
// reservar índices y contar bandas terminadas.
typedef _Atomic long AtomicoLargo;

static inline void atomico_largo_inicia(AtomicoLargo *a, long v) {
    atomic_init(a, v);
}

static inline long atomico_largo_carga(const AtomicoLargo *a) {
    return atomic_load(a);
}

static inline void atomico_largo_guarda(AtomicoLargo *a, long v) {
    atomic_store(a, v);
}

// Suma d y devuelve el valor anterior.
static inline long atomico_largo_suma(AtomicoLargo *a, long d) {
    return atomic_fetch_add(a, d);
}

// Reserva un índice: devuelve el valor anterior y lo deja incrementado.
static inline long atomico_largo_siguiente(AtomicoLargo *a) {
    return atomic_fetch_add(a, 1);
}

// Compare-exchange fuerte: si *esperado es el valor actual lo cambia por nuevo
// y devuelve 1; si no, deja el valor actual en *esperado y devuelve 0.
static inline int atomico_largo_cas(AtomicoLargo *a, long *esperado, long nuevo) {
    return atomic_compare_exchange_strong(a, esperado, nuevo);
}

// Suma de dobles compartida. El compare-exchange reintenta hasta que la suma
// entra; para muchas sumas por píxel conviene el Acumulador por hilo.
typedef struct {
    _Atomic double v;
} AtomicoDoble;

static inline void atomico_doble_inicia(AtomicoDoble *a, double v) {
    atomic_init(&a->v, v);
}

static inline double atomico_doble_carga(const AtomicoDoble *a) {
    return atomic_load(&a->v);
}

// Suma d y devuelve el total resultante.
static inline double atomico_doble_suma(AtomicoDoble *a, double d) {
    double viejo = atomic_load(&a->v);
    for (;;) {
        double nuevo = viejo + d;
        if (atomic_compare_exchange_weak(&a->v, &viejo, nuevo)) return nuevo;
    }
}

// ----------------------------------------------------------------- acumulador

// Suma de dobles sin contención: una ranura por hilo, separadas para no
// compartir línea de caché. Cada hilo suma en la suya (con pool_hilo) y el
// total lo reduce un solo hilo al final.
typedef struct Acumulador Acumulador;

Acumulador *acumulador_nuevo(int hilos);

// Ranura del hilo, ya comprobada y ajustada a [0, hilos): para sumar muchas
// veces sin repetir la comprobación, *acumulador_ranura(a, hilo) += v equivale
// a acumulador_suma(a, hilo, v). NULL si a es NULL.
double *acumulador_ranura(Acumulador *a, int hilo);

void acumulador_suma(Acumulador *a, int hilo, double v);
double acumulador_total(const Acumulador *a);
void acumulador_libre(Acumulador *a);

// -------------------------------------------------------------------- franjas

// Rango contiguo [inicio, fin) de una banda de rasterizado.
typedef struct {
    long inicio, fin;
} Franja;

// Franja i de partes sobre total elementos: cubren [0, total) sin solaparse y
// las primeras total % partes llevan un elemento más. Fuera de rango devuelve
// una franja vacía al final.
static inline Franja franja_de(int i, int partes, long total) {
    if (total < 0) total = 0;
    if (partes < 1) return (Franja){0, total};
    if (i < 0 || i >= partes) return (Franja){total, total};
    long base = total / partes;
    long resto = total % partes;
    long inicio = base * (long)i + ((long)i < resto ? (long)i : resto);
    return (Franja){inicio, inicio + base + ((long)i < resto ? 1 : 0)};
}

static inline long franja_largo(Franja f) {
    return f.fin - f.inicio;
}

#endif  // ANACLETO_HILOS_H
