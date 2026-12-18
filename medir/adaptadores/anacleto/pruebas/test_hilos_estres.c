// test_hilos_estres.c: prueba de estrés del pool de hilos de Anacleto.
//
// Se compila y ejecuta con:
//   cc -std=c11 -Wall -Wextra -O2 -pthread -I include -I src \
//      src/hilos.c pruebas/test_hilos_estres.c -o test_hilos_estres && ./test_hilos_estres
//
// Estresa el pool por caminos que la prueba normal no toca:
//   - 10.000 tareas pequeñas seguidas: una barrera tras otra, sin perder avisos.
//   - tareas de coste muy desigual: una lenta entre muchas rápidas.
//   - el Acumulador por hilo con 10^7 valores conocidos: la suma debe ser exacta.
//   - 10^7 reservas atómicas de índices: todos una vez, sin huecos ni repetidos.
//   - pools de 1, 2 y todos los núcleos, creados y destruidos 100 veces.
//   - anidamiento: pool_paralelo dentro de una tarea del mismo pool, que debe
//     ejecutarse en serie sin corromper la barrera exterior.
// La batería entera se repite con ANACLETO_HILOS sin definir, =1 y =3.
//
// Un vigilante de 180 s convierte un bloqueo del pool en un fallo avisado, en
// vez de dejar la prueba colgada para siempre.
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

#include "anacleto.h"
#include "hilos.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fallos;

#define COMPROBAR(cond, ...)                                     \
    do {                                                         \
        if (!(cond)) {                                           \
            fallos++;                                            \
            fprintf(stderr, "FALLO %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                         \
            fprintf(stderr, "\n");                               \
        }                                                        \
    } while (0)

// ------------------------------------------------------------------ vigilante

// Si el pool se bloquea (aviso perdido, barrera rota, anidamiento mal resuelto)
// la prueba se quedaría esperando para siempre. Este manejador la corta y deja
// un fallo claro en vez de un cuelgue.
static void al_agotarse(int sig) {
    (void)sig;
    static const char aviso[] = "test_hilos_estres: TIEMPO AGOTADO (posible bloqueo del pool)\n";
    ssize_t escrito = write(STDERR_FILENO, aviso, sizeof aviso - 1);
    (void)escrito;
    _Exit(2);
}

// ---------------------------------------------------------------- utilidades

static void cuenta_uno(void *vc, int i, int n) {
    (void)i;
    (void)n;
    atomico_largo_suma((AtomicoLargo *)vc, 1);
}

// ---------------------------------------------- 10.000 tareas pequeñas seguidas
//
// Cada ronda es una tarea nueva: la barrera de fin de la anterior tiene que
// estar limpia. Si un trabajador perdiera un aviso, la ronda se colgaría (lo
// corta el vigilante) o sobrarían/faltarían índices en la siguiente.

enum { RONDAS = 10000, MAX_RONDA = 9 };

typedef struct {
    unsigned char visto[MAX_RONDA];
    AtomicoLargo total;
} CtxRonda;

static void tarea_ronda(void *vc, int i, int n) {
    (void)n;
    CtxRonda *c = vc;
    c->visto[i]++;  // cada índice lo toca un solo hilo
    atomico_largo_suma(&c->total, 1);
}

static void prueba_rondas(Pool *p) {
    CtxRonda c;
    memset(&c, 0, sizeof c);
    atomico_largo_inicia(&c.total, 0);
    long esperado = 0;
    int rotas = 0, hechas = 0;
    for (int r = 0; r < RONDAS && rotas < 5; r++) {
        int n = 2 + r % (MAX_RONDA - 1);  // 2..9: siempre pasa por la barrera
        memset(c.visto, 0, sizeof c.visto);
        pool_paralelo(p, tarea_ronda, &c, n);
        esperado += n;
        int malo = -1;
        for (int i = 0; i < n; i++) {
            if (c.visto[i] != 1) {
                malo = i;
                break;
            }
        }
        long total = atomico_largo_carga(&c.total);
        COMPROBAR(malo < 0, "ronda %d: el índice %d se vio %d veces", r, malo,
                  malo >= 0 ? c.visto[malo] : 0);
        COMPROBAR(total == esperado, "ronda %d: total %ld, esperado %ld", r, total, esperado);
        if (malo >= 0 || total != esperado) rotas++;
        hechas++;
    }
    COMPROBAR(hechas == RONDAS, "solo se completaron %d de %d rondas", hechas, RONDAS);
}

// ------------------------------------------------------ coste muy desigual
//
// Una tarea lenta entre muchas rápidas: con reparto dinámico (índice atómico)
// los demás hilos siguen con las rápidas mientras uno hace la lenta, y al
// final todas se ejecutan exactamente una vez.

enum { COSTE_TAREAS = 1001, COSTE_VUELTAS = 10000000 };

typedef struct {
    int visto[COSTE_TAREAS];
    int hilo[COSTE_TAREAS];
    int lento;
    unsigned long resto_lento;
} CtxCoste;

static void tarea_coste(void *vc, int i, int n) {
    (void)n;
    CtxCoste *c = vc;
    if (i == c->lento) {
        volatile unsigned long x = 1;
        for (unsigned long k = 0; k < (unsigned long)COSTE_VUELTAS; k++)
            x = x * 1664525UL + 1013904223UL;
        c->resto_lento = x;
    }
    c->visto[i]++;
    c->hilo[i] = pool_hilo();
}

static void prueba_coste(Pool *p) {
    CtxCoste c;
    memset(&c, 0, sizeof c);
    c.lento = COSTE_TAREAS / 2;
    double t0 = ahora();
    pool_paralelo(p, tarea_coste, &c, COSTE_TAREAS);
    double t = ahora() - t0;

    int faltan = 0, sobran = 0;
    for (int i = 0; i < COSTE_TAREAS; i++) {
        if (c.visto[i] == 0) faltan++;
        else if (c.visto[i] > 1) sobran++;
    }
    COMPROBAR(faltan == 0, "coste: %d índices sin ejecutar", faltan);
    COMPROBAR(sobran == 0, "coste: %d índices repetidos", sobran);
    COMPROBAR(c.resto_lento != 0, "coste: la tarea lenta no dejó resultado");

    // Cuántos hilos distintos participaron (sin tope fijo: se compara contra
    // los anteriores). No se falla por ello: el planificador puede dar todo a
    // uno; solo se avisa, porque entonces no se probó el reparto dinámico.
    int distintos = 0;
    for (int i = 0; i < COSTE_TAREAS; i++) {
        int repetido = 0;
        for (int j = 0; j < i; j++) {
            if (c.hilo[j] == c.hilo[i]) {
                repetido = 1;
                break;
            }
        }
        if (!repetido) distintos++;
    }
    printf("  coste desigual: %d tareas en %.1f ms, %d hilo(s)\n", COSTE_TAREAS, t * 1000.0, distintos);
    if (pool_nucleos(p) > 1 && distintos < 2)
        printf("  AVISO coste: participó un solo hilo con %d núcleos\n", pool_nucleos(p));
}

// ------------------------------------- acumulador por hilo: 10^7 valores
//
// Todos los valores son múltiplos exactos de 1/1024 con numerador entero
// pequeño, así que cualquier orden de suma da el mismo resultado en double
// mientras el numerador no pase de 2^53.

enum { VALORES = 10000000, BLOQUES = 10000 };

static void bloque_en_acumulador(void *vc, int i, int n) {
    (void)n;
    Acumulador *a = vc;
    long ini = (long)i * (VALORES / BLOQUES);
    double s = 0.0;
    for (long k = ini; k < ini + VALORES / BLOQUES; k++) s += (double)(k % 1000) / 1024.0;
    acumulador_suma(a, pool_hilo(), s);
}

static double total_secuencial(void) {
    double s = 0.0;
    for (long k = 0; k < VALORES; k++) s += (double)(k % 1000) / 1024.0;
    return s;
}

static void prueba_acumulador(Pool *p) {
    Acumulador *a = acumulador_nuevo(pool_nucleos(p));
    COMPROBAR(a != NULL, "acumulador: sin memoria");
    if (!a) return;
    pool_paralelo(p, bloque_en_acumulador, a, BLOQUES);
    double total = acumulador_total(a);
    double esperado = total_secuencial();
    COMPROBAR(total == esperado, "acumulador: %.17g, esperado %.17g", total, esperado);
    COMPROBAR(esperado == 4995000000.0 / 1024.0,
              "acumulador: el total conocido no es el esperado (%.17g)", esperado);
    acumulador_libre(a);
}

// ------------------------------------ reserva atómica: 10^7 índices
//
// Cada invocación reserva un índice con fetch-add y marca su byte. Al final
// cada índice tiene que estar marcado exactamente una vez: sin huecos ni
// repetidos. Si la reserva es correcta cada byte lo escribe un solo hilo; si
// hubiera repetidos, la comprobación lo delata igualmente.

enum { RESERVAS = 10000000 };

typedef struct {
    AtomicoLargo siguiente;
    unsigned char *visto;
} CtxReserva;

static void reserva_indice(void *vc, int i, int n) {
    (void)i;
    (void)n;
    CtxReserva *c = vc;
    long k = atomico_largo_siguiente(&c->siguiente);
    if (k >= 0 && k < RESERVAS) c->visto[k]++;
}

static void prueba_reserva(Pool *p) {
    CtxReserva c;
    c.visto = calloc((size_t)RESERVAS, 1);
    COMPROBAR(c.visto != NULL, "reserva: sin memoria");
    if (!c.visto) return;
    atomico_largo_inicia(&c.siguiente, 0);
    pool_paralelo(p, reserva_indice, &c, RESERVAS);

    long ultimo = atomico_largo_carga(&c.siguiente);
    COMPROBAR(ultimo == RESERVAS, "reserva: el contador acabó en %ld, esperado %d", ultimo, RESERVAS);
    long marcados = 0, repetidos = 0;
    for (long k = 0; k < RESERVAS; k++) {
        if (c.visto[k] == 1) marcados++;
        else if (c.visto[k] > 1) repetidos++;
    }
    COMPROBAR(marcados == RESERVAS, "reserva: %ld índices marcados una vez, esperado %d",
              marcados, RESERVAS);
    COMPROBAR(repetidos == 0, "reserva: %ld índices repetidos", repetidos);
    free(c.visto);
}

// ------------------------------------------------------------- anidamiento
//
// pool_paralelo desde dentro de una tarea del mismo pool tiene que ejecutarse
// en serie (el pool ya está ocupado): ni se pierden índices ni se corrompe la
// barrera de la tarea exterior, y pool_hilo conserva su valor al volver.

enum { ANIDA_EXTERNAS = 64, ANIDA_INTERNAS = 16 };

typedef struct {
    Pool *pool;
    int hilo_interno[ANIDA_EXTERNAS][ANIDA_INTERNAS];
    unsigned char externa_vista[ANIDA_EXTERNAS];
    AtomicoLargo internas;
    AtomicoLargo identidad_cambiada;
} CtxAnidado;

typedef struct {
    CtxAnidado *comun;
    int fila;
} CtxInterno;

static void tarea_interna(void *vc, int i, int n) {
    (void)n;
    CtxInterno *ci = vc;
    // (fila, i) lo escribe un solo hilo: la fila es el índice exterior, que se
    // ejecuta una vez, y esta llamada es serie dentro de él.
    ci->comun->hilo_interno[ci->fila][i] = pool_hilo();
    atomico_largo_suma(&ci->comun->internas, 1);
}

static void tarea_externa(void *vc, int i, int n) {
    (void)n;
    CtxAnidado *c = vc;
    int antes = pool_hilo();
    CtxInterno ci = {c, i};
    pool_paralelo(c->pool, tarea_interna, &ci, ANIDA_INTERNAS);
    if (pool_hilo() != antes) atomico_largo_suma(&c->identidad_cambiada, 1);
    c->externa_vista[i]++;
}

static void prueba_anidamiento(Pool *p) {
    CtxAnidado c;
    memset(&c, 0, sizeof c);
    c.pool = p;
    atomico_largo_inicia(&c.internas, 0);
    atomico_largo_inicia(&c.identidad_cambiada, 0);

    pool_paralelo(p, tarea_externa, &c, ANIDA_EXTERNAS);

    long esperadas = (long)ANIDA_EXTERNAS * ANIDA_INTERNAS;
    long internas = atomico_largo_carga(&c.internas);
    COMPROBAR(internas == esperadas, "anidamiento: %ld internas, esperadas %ld", internas, esperadas);
    long cambiadas = atomico_largo_carga(&c.identidad_cambiada);
    COMPROBAR(cambiadas == 0, "anidamiento: pool_hilo cambió en %ld tareas externas", cambiadas);

    int filas_mixtas = 0;
    for (int i = 0; i < ANIDA_EXTERNAS; i++) {
        COMPROBAR(c.externa_vista[i] == 1, "anidamiento: la externa %d se vio %d veces",
                  i, c.externa_vista[i]);
        int h = c.hilo_interno[i][0];
        for (int j = 1; j < ANIDA_INTERNAS; j++) {
            if (c.hilo_interno[i][j] != h) {
                filas_mixtas++;
                break;
            }
        }
    }
    COMPROBAR(filas_mixtas == 0, "anidamiento: %d filas internas con más de un hilo", filas_mixtas);

    // La barrera sigue sana después de anidar: una tarea normal reparte 1000.
    AtomicoLargo contador;
    atomico_largo_inicia(&contador, 0);
    pool_paralelo(p, cuenta_uno, &contador, 1000);
    long hechas = atomico_largo_carga(&contador);
    COMPROBAR(hechas == 1000, "anidamiento: el pool repartió %ld de 1000 después", hechas);
}

// ---------------------------------- pools creados y destruidos 100 veces

static void prueba_ciclos(void) {
    static const int tamanos[] = {1, 2, 0};  // 0: todos los núcleos
    for (size_t t = 0; t < sizeof tamanos / sizeof tamanos[0]; t++) {
        for (int r = 0; r < 100; r++) {
            Pool *p = pool_nuevo(tamanos[t]);
            COMPROBAR(p != NULL, "ciclos: pool_nuevo(%d) devolvió NULL (vuelta %d)", tamanos[t], r);
            if (!p) continue;
            COMPROBAR(pool_nucleos(p) >= 1, "ciclos: pool sin núcleos (tamaño %d)", tamanos[t]);
            AtomicoLargo contador;
            atomico_largo_inicia(&contador, 0);
            pool_paralelo(p, cuenta_uno, &contador, 64);
            long hechas = atomico_largo_carga(&contador);
            COMPROBAR(hechas == 64, "ciclos: %ld de 64 tareas (tamaño %d, vuelta %d)",
                      hechas, tamanos[t], r);
            pool_libre(p);
        }
    }
}

// ------------------------------------------------------------------ batería

// Todo lo anterior con un pool recién creado. tope > 0 es el máximo de núcleos
// que debe respetar ANACLETO_HILOS.
static void bateria(const char *nombre, int tope) {
    printf("\n== %s ==\n", nombre);
    Pool *p = pool_nuevo(0);
    COMPROBAR(p != NULL, "%s: pool_nuevo(0) devolvió NULL", nombre);
    if (!p) return;
    int nucleos = pool_nucleos(p);
    printf("  núcleos del pool: %d\n", nucleos);
    COMPROBAR(nucleos >= 1, "%s: el pool tiene %d núcleos", nombre, nucleos);
    if (tope > 0) COMPROBAR(nucleos <= tope, "%s: %d núcleos, tope %d", nombre, nucleos, tope);

    prueba_rondas(p);
    prueba_coste(p);
    prueba_acumulador(p);
    prueba_reserva(p);
    prueba_anidamiento(p);
    pool_libre(p);

    prueba_ciclos();
}

int main(void) {
    signal(SIGALRM, al_agotarse);
    alarm(180);

    // ANACLETO_HILOS se deja como estaba al terminar.
    char viejo[64];
    int habia = 0;
    const char *v = getenv("ANACLETO_HILOS");
    if (v && strlen(v) < sizeof viejo) {
        snprintf(viejo, sizeof viejo, "%s", v);
        habia = 1;
    }

    printf("Prueba de estrés del pool de hilos de Anacleto (%d núcleos del sistema)\n",
           hilos_nucleos_sistema());

    unsetenv("ANACLETO_HILOS");
    bateria("sin ANACLETO_HILOS", 0);

    setenv("ANACLETO_HILOS", "1", 1);
    COMPROBAR(hilos_nucleos_entorno(0) == 1, "ANACLETO_HILOS=1: %d núcleos",
              hilos_nucleos_entorno(0));
    bateria("ANACLETO_HILOS=1", 1);

    setenv("ANACLETO_HILOS", "3", 1);
    int sistema = hilos_nucleos_sistema();
    int esperado = sistema < 3 ? sistema : 3;
    COMPROBAR(hilos_nucleos_entorno(0) == esperado, "ANACLETO_HILOS=3: %d núcleos, esperado %d",
              hilos_nucleos_entorno(0), esperado);
    bateria("ANACLETO_HILOS=3", 3);

    if (habia) setenv("ANACLETO_HILOS", viejo, 1);
    else unsetenv("ANACLETO_HILOS");

    alarm(0);
    if (fallos) {
        fprintf(stderr, "test_hilos_estres: %d fallos\n", fallos);
        return 1;
    }
    printf("\ntest_hilos_estres: todo bien\n");
    return 0;
}

// ---------------------------------------------------------------- cobertura
//
// Casos cubiertos:
//   - 10.000 tareas pequeñas seguidas, con la barrera de fin entre cada una,
//     comprobando índice a índice y el total: un aviso perdido se cuelga (lo
//     corta el vigilante) o deja índices sin hacer o repetidos.
//   - reparto dinámico con una tarea lenta entre 1000 rápidas: las 1001 se
//     ejecutan exactamente una vez; se informa de cuántos hilos participaron.
//   - Acumulador por hilo con 10^7 valores múltiplos exactos de 1/1024: la suma
//     coincide exactamente con la secuencial y con el total conocido.
//   - 10^7 reservas con fetch-add: el contador acaba en 10^7 y cada índice está
//     marcado exactamente una vez.
//   - pools de 1, 2 y todos los núcleos, creados y destruidos 100 veces, con
//     una tarea de 64 elementos en cada uno.
//   - anidamiento: pool_paralelo dentro de tareas del mismo pool; cada llamada
//     interna se ejecuta en serie, no se pierde ninguna, pool_hilo no cambia y
//     la barrera sigue sana después.
//   - todo lo anterior con ANACLETO_HILOS sin definir, =1 y =3.
//
// Sin verificar aquí:
//   - Cómo detecta el anidamiento el pool (bandera por hilo, cerrojo, ...):
//     solo se comprueba el comportamiento, no la implementación.
//   - Carreras de datos según un detector: esta prueba mira resultados; un dato
//     leído a medias por suerte podría pasar. Se puede compilar aparte con
//     -fsanitize=thread.
//   - Memoria agotada al crear hilos o pools: pool_nuevo debe devolver NULL y
//     el pool debe sobrevivir recortando núcleos; aquí no se fuerza malloc a
//     fallar.
//   - Que el reparto dinámico sea más rápido que uno estático: no se mide como
//     fallo, solo se avisa si participó un único hilo.
//   - Un cuelgue con el proceso detenido (SIGSTOP): el vigilante no corre.
