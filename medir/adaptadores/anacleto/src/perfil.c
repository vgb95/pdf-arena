// Instrumentación de rendimiento (ver perfil.h): contadores atómicos por fase,
// filtro leído de ANACLETO_TRAZA y volcado en tabla alineada. Es un módulo
// transversal: no ataca a un monstruo concreto, mide todas las fases.
#include "perfil.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

int perfil_activo = 0;

// Varios hilos pueden sumar a la vez en fases distintas (o en la misma, como
// hilos), así que los contadores son atómicos. Las sumas van con orden
// relajado: basta con que cada operación sea indivisible, no hay nada más que
// sincronizar.
typedef struct {
    _Atomic uint64_t ns;
    _Atomic uint64_t ops;
    _Atomic uint64_t bytes;
} Contador;

static Contador contadores[PERFIL_FASES];

// Fases que se registran, un bit por fase. Sin filtro están todas.
static unsigned mascara_fases = (1u << PERFIL_FASES) - 1u;

static _Atomic uint64_t memoria_actual;
static _Atomic uint64_t memoria_pico;

static const char *const NOMBRES[PERFIL_FASES] = {
    "analizar", "inflar",   "interpretar", "rasterizar",    "sombrear",
    "patrones", "imagenes", "texto",       "transparencia", "hilos",
};

#if ANACLETO_PERFIL
// Volcado automático al salir, para que ANACLETO_TRAZA=1 baste por sí solo.
static int salida_registrada;
static int volcar_al_salir;

static void volcado_final(void) {
    if (volcar_al_salir && perfil_activo) perfil_vuelca(stderr);
}
#endif

double perfil_ahora(void) {
    struct timespec t;
    timespec_get(&t, TIME_UTC);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

// ------------------------------------------------------------------ entorno

// Quita espacios de los extremos de un trozo de la lista de fases.
static char *recorta(char *texto) {
    while (*texto == ' ' || *texto == '\t') texto++;
    char *fin = texto + strlen(texto);
    while (fin > texto && (fin[-1] == ' ' || fin[-1] == '\t')) fin--;
    *fin = '\0';
    return texto;
}

static int busca_fase(const char *nombre) {
    for (int f = 0; f < PERFIL_FASES; f++)
        if (strcmp(NOMBRES[f], nombre) == 0) return f;
    return -1;
}

void perfil_inicia(void) {
    const char *valor = getenv("ANACLETO_TRAZA");
    unsigned mascara = 0;

    if (valor && *valor && strcmp(valor, "0") != 0) {
        if (strcmp(valor, "1") == 0 || strcmp(valor, "todo") == 0) {
            mascara = (1u << PERFIL_FASES) - 1u;
        } else {
            char copia[256];
            size_t n = strlen(valor);
            if (n >= sizeof copia) n = sizeof copia - 1;
            memcpy(copia, valor, n);
            copia[n] = '\0';
            for (char *trozo = strtok(copia, ","); trozo; trozo = strtok(NULL, ",")) {
                trozo = recorta(trozo);
                if (!*trozo) continue;
                int fase = busca_fase(trozo);
                if (fase < 0) fprintf(stderr, "perfil: fase desconocida '%s'\n", trozo);
                else mascara |= 1u << (unsigned)fase;
            }
        }
    }

#if ANACLETO_PERFIL
    if (!mascara) {
        perfil_activo = 0;
        return;
    }
    mascara_fases = mascara;
    perfil_activo = 1;
    if (!salida_registrada) {
        salida_registrada = 1;
        volcar_al_salir = 1;
        atexit(volcado_final);
    }
#else
    // Sin instrumentación compilada no hay nada que registrar.
    (void)mascara;
    perfil_activo = 0;
#endif
}

// ------------------------------------------------------------------ contadores

void perfil_suma_op(PerfilFase fase, uint64_t ns, uint64_t ops, uint64_t bytes) {
    unsigned f = (unsigned)fase;
    if (f >= (unsigned)PERFIL_FASES || !perfil_activo) return;
    if ((mascara_fases & (1u << f)) == 0) return;
    if (ns) atomic_fetch_add_explicit(&contadores[f].ns, ns, memory_order_relaxed);
    if (ops) atomic_fetch_add_explicit(&contadores[f].ops, ops, memory_order_relaxed);
    if (bytes) atomic_fetch_add_explicit(&contadores[f].bytes, bytes, memory_order_relaxed);
}

void perfil_suma(PerfilFase fase, uint64_t ns) {
    perfil_suma_op(fase, ns, 1, 0);
}

uint64_t perfil_ns(PerfilFase fase) {
    unsigned f = (unsigned)fase;
    if (f >= (unsigned)PERFIL_FASES) return 0;
    return atomic_load_explicit(&contadores[f].ns, memory_order_relaxed);
}

uint64_t perfil_ops(PerfilFase fase) {
    unsigned f = (unsigned)fase;
    if (f >= (unsigned)PERFIL_FASES) return 0;
    return atomic_load_explicit(&contadores[f].ops, memory_order_relaxed);
}

uint64_t perfil_bytes(PerfilFase fase) {
    unsigned f = (unsigned)fase;
    if (f >= (unsigned)PERFIL_FASES) return 0;
    return atomic_load_explicit(&contadores[f].bytes, memory_order_relaxed);
}

const char *perfil_nombre(PerfilFase fase) {
    unsigned f = (unsigned)fase;
    if (f >= (unsigned)PERFIL_FASES) return "?";
    return NOMBRES[f];
}

int perfil_fase_activa(PerfilFase fase) {
    unsigned f = (unsigned)fase;
    if (f >= (unsigned)PERFIL_FASES) return 0;
    return perfil_activo && ((mascara_fases >> f) & 1u);
}

void perfil_reinicia(void) {
    for (int f = 0; f < PERFIL_FASES; f++) {
        atomic_store_explicit(&contadores[f].ns, 0, memory_order_relaxed);
        atomic_store_explicit(&contadores[f].ops, 0, memory_order_relaxed);
        atomic_store_explicit(&contadores[f].bytes, 0, memory_order_relaxed);
    }
    // El pico vuelve a lo que hay vivo ahora; la memoria actual no se toca.
    atomic_store_explicit(
        &memoria_pico, atomic_load_explicit(&memoria_actual, memory_order_relaxed),
        memory_order_relaxed);
}

// ------------------------------------------------------------------ volcado

static void escribe_bytes(char *destino, size_t tam, uint64_t bytes) {
    static const char *const UNIDADES[] = {"B", "KiB", "MiB", "GiB", "TiB"};
    double valor = (double)bytes;
    int unidad = 0;
    while (valor >= 1024.0 && unidad < 4) {
        valor /= 1024.0;
        unidad++;
    }
    if (unidad == 0) snprintf(destino, tam, "%.0f %s", valor, UNIDADES[unidad]);
    else snprintf(destino, tam, "%.1f %s", valor, UNIDADES[unidad]);
}

static void escribe_fila(FILE *salida, const char *nombre, uint64_t ns, uint64_t ops,
                         uint64_t bytes, uint64_t total_ns) {
    double segundos = (double)ns / 1e9;
    double porcentaje = total_ns ? (double)ns * 100.0 / (double)total_ns : 0.0;
    double por_operacion = ops ? (double)ns / (double)ops : 0.0;
    fprintf(salida, "%-14s %9.3f %6.1f %14" PRIu64 " %10.1f %14" PRIu64 "\n", nombre,
            segundos, porcentaje, ops, por_operacion, bytes);
}

void perfil_vuelca(FILE *salida) {
    if (!salida) salida = stderr;
    if (!perfil_activo) return;

    uint64_t ns[PERFIL_FASES], ops[PERFIL_FASES], bytes[PERFIL_FASES];
    uint64_t total_ns = 0, total_ops = 0, total_bytes = 0;
    int con_datos = 0;
    for (int f = 0; f < PERFIL_FASES; f++) {
        ns[f] = atomic_load_explicit(&contadores[f].ns, memory_order_relaxed);
        ops[f] = atomic_load_explicit(&contadores[f].ops, memory_order_relaxed);
        bytes[f] = atomic_load_explicit(&contadores[f].bytes, memory_order_relaxed);
        total_ns += ns[f];
        total_ops += ops[f];
        total_bytes += bytes[f];
        if (ns[f] || ops[f] || bytes[f]) con_datos++;
    }

    fprintf(salida, "perfil: %.3f s acumulados en %d fases\n", (double)total_ns / 1e9,
            con_datos);
    if (mascara_fases != (1u << PERFIL_FASES) - 1u) {
        fprintf(salida, "perfil: filtro ANACLETO_TRAZA =");
        for (int f = 0; f < PERFIL_FASES; f++)
            if (mascara_fases & (1u << (unsigned)f)) fprintf(salida, " %s", NOMBRES[f]);
        fputc('\n', salida);
    }

    fprintf(salida, "\n%-14s %9s %6s %14s %10s %14s\n", "fase", "segundos", "%",
            "operaciones", "ns/op", "bytes");
    for (int f = 0; f < PERFIL_FASES; f++) {
        if ((mascara_fases & (1u << (unsigned)f)) == 0) continue;
        if (!ns[f] && !ops[f] && !bytes[f]) continue;
        escribe_fila(salida, NOMBRES[f], ns[f], ops[f], bytes[f], total_ns);
    }
    escribe_fila(salida, "total", total_ns, total_ops, total_bytes, total_ns);

    char pico[32], actual[32];
    escribe_bytes(pico, sizeof pico, perfil_memoria_pico());
    escribe_bytes(actual, sizeof actual, perfil_memoria_actual());
    fprintf(salida, "\nmemoria: pico %s, actual %s\n", pico, actual);
}

void perfil_fin(void) {
#if ANACLETO_PERFIL
    volcar_al_salir = 0;
#endif
    perfil_vuelca(stderr);
}

// ------------------------------------------------------------------ memoria

#if ANACLETO_PERFIL

// Cabecera delante de cada reserva para saber cuánto liberar. La unión con
// max_align_t conserva la alineación que espera el que usa el buffer.
typedef union {
    max_align_t alineacion;
    struct {
        size_t n;
    } cab;
} CabeceraMemoria;

static void sube_pico(uint64_t actual) {
    uint64_t pico = atomic_load_explicit(&memoria_pico, memory_order_relaxed);
    while (actual > pico &&
           !atomic_compare_exchange_weak_explicit(&memoria_pico, &pico, actual,
                                                 memory_order_relaxed,
                                                 memory_order_relaxed)) {
    }
}

void *perfil_malloc(size_t n) {
    size_t pide = n ? n : 1;
    if (pide > SIZE_MAX - sizeof(CabeceraMemoria)) return NULL;  // la suma no puede dar la vuelta
    CabeceraMemoria *cabecera = malloc(sizeof *cabecera + pide);
    if (!cabecera) return NULL;
    cabecera->cab.n = pide;
    if (perfil_activo && pide >= PERFIL_UMBRAL_MEMORIA) {
        uint64_t actual =
            atomic_fetch_add_explicit(&memoria_actual, (uint64_t)pide, memory_order_relaxed) +
            (uint64_t)pide;
        sube_pico(actual);
    }
    return cabecera + 1;
}

void perfil_free(void *p) {
    if (!p) return;
    CabeceraMemoria *cabecera = (CabeceraMemoria *)p - 1;
    if (perfil_activo && cabecera->cab.n >= PERFIL_UMBRAL_MEMORIA)
        atomic_fetch_sub_explicit(&memoria_actual, (uint64_t)cabecera->cab.n,
                                 memory_order_relaxed);
    free(cabecera);
}

uint64_t perfil_memoria_actual(void) {
    return atomic_load_explicit(&memoria_actual, memory_order_relaxed);
}

uint64_t perfil_memoria_pico(void) {
    return atomic_load_explicit(&memoria_pico, memory_order_relaxed);
}

#else  // sin instrumentación: malloc y free normales

void *perfil_malloc(size_t n) {
    return malloc(n ? n : 1);
}

void perfil_free(void *p) {
    free(p);
}

uint64_t perfil_memoria_actual(void) {
    return 0;
}

uint64_t perfil_memoria_pico(void) {
    return 0;
}

#endif

// ------------------------------------------------------------------ arranque

#if defined(__GNUC__)
// Al cargar el módulo se lee el entorno: ANACLETO_TRAZA funciona sin tocar al
// que enlaza. Es una extensión del compilador, no de C11, y va guardada.
static void perfil_arranque(void) __attribute__((constructor));
static void perfil_arranque(void) {
    perfil_inicia();
}
#endif
