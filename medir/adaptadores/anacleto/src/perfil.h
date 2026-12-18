// Instrumentación de rendimiento de Anacleto: contadores por fase con coste
// cero cuando la traza está apagada.
//
// Uso típico en el código caliente:
//
//     double t0 = perfil_ahora();
//     ...trabajo...
//     PERFIL(PERFIL_RASTERIZAR, perfil_ns_desde(t0));
//
// Dos interruptores:
//   - De compilación: -DANACLETO_PERFIL=0 borra las macros en el preprocesador:
//     no queda ni una rama.
//   - De entorno: ANACLETO_TRAZA enciende la traza en un binario instrumentado.
//       ANACLETO_TRAZA=1                 todas las fases
//       ANACLETO_TRAZA=rasterizar       solo esa fase
//       ANACLETO_TRAZA=texto,sombrear   varias, separadas por comas
//     Al salir se vuelca la tabla en stderr (o antes, con perfil_fin()).
//
// Con la traza apagada, PERFIL() cuesta una carga y una rama predecible; con
// ANACLETO_PERFIL=0 no cuesta nada.
#ifndef ANACLETO_PERFIL_H
#define ANACLETO_PERFIL_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

// Instrumentación compilada por defecto; -DANACLETO_PERFIL=0 la elimina.
#ifndef ANACLETO_PERFIL
#define ANACLETO_PERFIL 1
#endif

// Fases medibles. Sus nombres (sin acentos, para poder filtrarlos desde el
// entorno) son los que enseña el volcado.
typedef enum {
    PERFIL_ANALIZAR = 0,
    PERFIL_INFLAR,
    PERFIL_INTERPRETAR,
    PERFIL_RASTERIZAR,
    PERFIL_SOMBREAR,
    PERFIL_PATRONES,
    PERFIL_IMAGENES,
    PERFIL_TEXTO,
    PERFIL_TRANSPARENCIA,
    PERFIL_HILOS,
    PERFIL_FASES  // número de fases; no es una fase
} PerfilFase;

// 1 si la traza está encendida. Lo fijan perfil_inicia() y el constructor de
// perfil.c antes de que arranquen los hilos; después solo se lee.
extern int perfil_activo;

// Lee ANACLETO_TRAZA y decide qué fases se registran. Se puede llamar varias
// veces (vuelve a leer el entorno). No hace falta llamarla a mano: al cargar el
// módulo ya se lee una vez.
void perfil_inicia(void);

// Pone a cero los contadores de las fases y el pico de memoria.
void perfil_reinicia(void);

// Acumula una operación de la fase que tardó ns nanosegundos.
void perfil_suma(PerfilFase fase, uint64_t ns);

// Como perfil_suma, pero declara cuántas operaciones y cuántos bytes.
void perfil_suma_op(PerfilFase fase, uint64_t ns, uint64_t ops, uint64_t bytes);

// Lectura de los contadores de una fase.
uint64_t perfil_ns(PerfilFase fase);
uint64_t perfil_ops(PerfilFase fase);
uint64_t perfil_bytes(PerfilFase fase);
const char *perfil_nombre(PerfilFase fase);
int perfil_fase_activa(PerfilFase fase);

// Escribe la tabla de resultados. Si la traza está apagada no escribe nada.
void perfil_vuelca(FILE *salida);

// Vuelca en stderr y desactiva el volcado automático al salir.
void perfil_fin(void);

// Instante del reloj que usan estas medidas, en segundos. Es el t0 que espera
// perfil_ns_desde(); no mezclarlo con otros relojes.
double perfil_ahora(void);

// Nanosegundos enteros transcurridos desde t0 (un instante de perfil_ahora()).
static inline uint64_t perfil_ns_desde(double t0) {
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    double dt = ((double)t.tv_sec + (double)t.tv_nsec / 1e9) - t0;
    return dt > 0 ? (uint64_t)(dt * 1e9 + 0.5) : 0;
}

// Envoltura de memoria: solo cuenta los buffers grandes (>= PERFIL_UMBRAL_MEMORIA)
// en la memoria actual y en el pico. perfil_malloc y perfil_free se usan siempre
// en pareja.
#define PERFIL_UMBRAL_MEMORIA ((size_t)64 * 1024)

void *perfil_malloc(size_t n);
void perfil_free(void *p);
uint64_t perfil_memoria_actual(void);
uint64_t perfil_memoria_pico(void);

#if ANACLETO_PERFIL
// Coste con la traza apagada: una carga y una rama predecible.
#define PERFIL(fase, ns) \
    do { if (perfil_activo) perfil_suma((fase), (uint64_t)(ns)); } while (0)
#define PERFIL_OPS(fase, ns, ops) \
    do { if (perfil_activo) perfil_suma_op((fase), (uint64_t)(ns), (uint64_t)(ops), 0); } while (0)
#define PERFIL_BYTES(fase, bytes) \
    do { if (perfil_activo) perfil_suma_op((fase), 0, 0, (uint64_t)(bytes)); } while (0)
#else
// Traza compilada fuera: ni rama ni evaluación de los argumentos. Si una
// variable solo se usa dentro de estas macros, el que la declara debe marcarla
// con (void) para que no avise de que no se usa.
#define PERFIL(fase, ns) ((void)0)
#define PERFIL_OPS(fase, ns, ops) ((void)0)
#define PERFIL_BYTES(fase, bytes) ((void)0)
#endif

#endif  // ANACLETO_PERFIL_H
