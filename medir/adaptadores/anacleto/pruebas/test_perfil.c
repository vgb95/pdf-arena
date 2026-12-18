// Pruebas del módulo de perfil: sumas conocidas, filtro por entorno, volcado y
// contabilidad de memoria. Devuelve 0 si todo pasa.
#define _POSIX_C_SOURCE 200809L

#include "perfil.h"

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if !ANACLETO_PERFIL
#error "estas pruebas necesitan ANACLETO_PERFIL=1"
#endif

static int fallos;

#define COMPRUEBA(cond, ...)                                     \
    do {                                                         \
        if (!(cond)) {                                           \
            fprintf(stderr, "FALLO %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                         \
            fputc('\n', stderr);                                  \
            fallos++;                                            \
        }                                                        \
    } while (0)

// Fija ANACLETO_TRAZA (NULL lo borra), relee el entorno y limpia contadores.
static void traza(const char *valor) {
    if (valor) setenv("ANACLETO_TRAZA", valor, 1);
    else unsetenv("ANACLETO_TRAZA");
    perfil_inicia();
    perfil_reinicia();
}

// Captura el volcado en memoria. Devuelve NULL si no se pudo.
static char *vuelca_a_texto(void) {
    FILE *f = tmpfile();
    if (!f) return NULL;
    perfil_vuelca(f);
    fflush(f);
    long n = ftell(f);
    char *texto = NULL;
    if (n >= 0) {
        rewind(f);
        texto = malloc((size_t)n + 1);
        if (texto) {
            size_t leido = fread(texto, 1, (size_t)n, f);
            texto[leido] = '\0';
        }
    }
    fclose(f);
    return texto;
}

static void prueba_nombres(void) {
    traza(NULL);
    COMPRUEBA(strcmp(perfil_nombre(PERFIL_ANALIZAR), "analizar") == 0, "nombre de analizar");
    COMPRUEBA(strcmp(perfil_nombre(PERFIL_HILOS), "hilos") == 0, "nombre de hilos");
    COMPRUEBA(strcmp(perfil_nombre((PerfilFase)PERFIL_FASES), "?") == 0, "fase fuera de rango");
    COMPRUEBA(strcmp(perfil_nombre((PerfilFase)-1), "?") == 0, "fase negativa");
    COMPRUEBA(perfil_ns((PerfilFase)PERFIL_FASES) == 0, "contador fuera de rango");
    COMPRUEBA(!perfil_fase_activa((PerfilFase)-1), "fase negativa inactiva");
}

static void prueba_sumas(void) {
    traza("1");
    COMPRUEBA(perfil_activo == 1, "la traza debería estar encendida");

    perfil_suma(PERFIL_ANALIZAR, 1000);
    perfil_suma(PERFIL_ANALIZAR, 2500);
    COMPRUEBA(perfil_ns(PERFIL_ANALIZAR) == 3500, "ns acumulados: %llu",
              (unsigned long long)perfil_ns(PERFIL_ANALIZAR));
    COMPRUEBA(perfil_ops(PERFIL_ANALIZAR) == 2, "operaciones: %llu",
              (unsigned long long)perfil_ops(PERFIL_ANALIZAR));

    perfil_suma_op(PERFIL_IMAGENES, 2000, 4, 8192);
    COMPRUEBA(perfil_ns(PERFIL_IMAGENES) == 2000, "ns de la imagen: %llu",
              (unsigned long long)perfil_ns(PERFIL_IMAGENES));
    COMPRUEBA(perfil_ops(PERFIL_IMAGENES) == 4, "operaciones de la imagen: %llu",
              (unsigned long long)perfil_ops(PERFIL_IMAGENES));
    COMPRUEBA(perfil_bytes(PERFIL_IMAGENES) == 8192, "bytes de la imagen: %llu",
              (unsigned long long)perfil_bytes(PERFIL_IMAGENES));

    PERFIL(PERFIL_TEXTO, 700);
    PERFIL_OPS(PERFIL_TEXTO, 300, 3);
    PERFIL_BYTES(PERFIL_TEXTO, 4096);
    COMPRUEBA(perfil_ns(PERFIL_TEXTO) == 1000, "ns del texto: %llu",
              (unsigned long long)perfil_ns(PERFIL_TEXTO));
    COMPRUEBA(perfil_ops(PERFIL_TEXTO) == 4, "operaciones del texto: %llu",
              (unsigned long long)perfil_ops(PERFIL_TEXTO));
    COMPRUEBA(perfil_bytes(PERFIL_TEXTO) == 4096, "bytes del texto: %llu",
              (unsigned long long)perfil_bytes(PERFIL_TEXTO));

    // Cronómetro: un bucle corto debe dar algo positivo.
    double t0 = perfil_ahora();
    volatile unsigned suma = 0;
    for (unsigned i = 0; i < 200000; i++) suma += i;
    (void)suma;
    PERFIL(PERFIL_INTERPRETAR, perfil_ns_desde(t0));
    COMPRUEBA(perfil_ns(PERFIL_INTERPRETAR) > 0, "el cronómetro debería dar algo");

    // Una fase fuera de rango se ignora sin romper.
    perfil_suma((PerfilFase)PERFIL_FASES, 500);
    COMPRUEBA(perfil_ns((PerfilFase)PERFIL_FASES) == 0, "la fase fuera de rango se ignora");

    // inicia() se puede llamar otra vez sin apagar lo que estaba encendido.
    perfil_inicia();
    COMPRUEBA(perfil_activo == 1, "inicia es idempotente");
}

static void prueba_apagada(void) {
    traza(NULL);
    COMPRUEBA(perfil_activo == 0, "sin ANACLETO_TRAZA la traza está apagada");
    PERFIL(PERFIL_TEXTO, 123456);
    perfil_suma(PERFIL_TEXTO, 123456);
    COMPRUEBA(perfil_ns(PERFIL_TEXTO) == 0, "apagada no acumula tiempos");
    COMPRUEBA(perfil_ops(PERFIL_TEXTO) == 0, "apagada no cuenta operaciones");

    traza("0");
    COMPRUEBA(perfil_activo == 0, "ANACLETO_TRAZA=0 apaga");

    traza("");
    COMPRUEBA(perfil_activo == 0, "ANACLETO_TRAZA vacío apaga");
}

static void prueba_filtro(void) {
    traza("rasterizar");
    COMPRUEBA(perfil_activo == 1, "el filtro enciende la traza");
    COMPRUEBA(perfil_fase_activa(PERFIL_RASTERIZAR), "rasterizar debería estar activa");
    COMPRUEBA(!perfil_fase_activa(PERFIL_ANALIZAR), "analizar no debería estar activa");
    PERFIL(PERFIL_RASTERIZAR, 700);
    PERFIL(PERFIL_ANALIZAR, 300);
    COMPRUEBA(perfil_ns(PERFIL_RASTERIZAR) == 700, "rasterizar acumula");
    COMPRUEBA(perfil_ns(PERFIL_ANALIZAR) == 0, "analizar queda fuera del filtro");

    char *texto = vuelca_a_texto();
    COMPRUEBA(texto != NULL, "no se pudo capturar el volcado filtrado");
    if (texto) {
        COMPRUEBA(strstr(texto, "filtro ANACLETO_TRAZA") != NULL, "el volcado anota el filtro");
        COMPRUEBA(strstr(texto, "rasterizar") != NULL, "rasterizar sale en el volcado");
        COMPRUEBA(strstr(texto, "\nanalizar") == NULL, "analizar no sale filtrada");
        free(texto);
    }

    traza("texto,sombrear");
    PERFIL(PERFIL_TEXTO, 10);
    PERFIL(PERFIL_SOMBREAR, 20);
    PERFIL(PERFIL_HILOS, 40);
    COMPRUEBA(perfil_ns(PERFIL_TEXTO) == 10, "texto está en el filtro");
    COMPRUEBA(perfil_ns(PERFIL_SOMBREAR) == 20, "sombrear está en el filtro");
    COMPRUEBA(perfil_ns(PERFIL_HILOS) == 0, "hilos queda fuera del filtro");

    traza("todo");
    COMPRUEBA(perfil_fase_activa(PERFIL_HILOS), "todo enciende todas las fases");
}

static void prueba_volcado(void) {
    traza("1");
    perfil_suma_op(PERFIL_ANALIZAR, 3000000000ull, 6000000ull, 0);  // 3 s, 75 %
    perfil_suma_op(PERFIL_INFLAR, 1000000000ull, 1000000ull, 0);    // 1 s, 25 %

    char *texto = vuelca_a_texto();
    COMPRUEBA(texto != NULL, "no se pudo capturar el volcado");
    if (texto) {
        COMPRUEBA(strstr(texto, "segundos") != NULL, "falta la columna de segundos");
        COMPRUEBA(strstr(texto, "ns/op") != NULL, "falta la columna ns/op");
        COMPRUEBA(strstr(texto, "operaciones") != NULL, "falta la columna de operaciones");
        COMPRUEBA(strstr(texto, "analizar") != NULL, "falta analizar");
        COMPRUEBA(strstr(texto, "3.000") != NULL, "segundos de analizar");
        COMPRUEBA(strstr(texto, "75.0") != NULL, "porcentaje de analizar");
        COMPRUEBA(strstr(texto, "25.0") != NULL, "porcentaje de inflar");
        COMPRUEBA(strstr(texto, "500.0") != NULL, "ns/op de analizar (3e9/6e6)");
        COMPRUEBA(strstr(texto, "571.4") != NULL, "ns/op del total (4e9/7e6)");
        COMPRUEBA(strstr(texto, "total") != NULL, "falta la fila total");
        COMPRUEBA(strstr(texto, "memoria:") != NULL, "falta la línea de memoria");

        // La cabecera y las filas tienen que acabar la columna de segundos en
        // la misma posición.
        const char *cabecera = strstr(texto, "\nfase");
        const char *fila = strstr(texto, "\nanalizar");
        COMPRUEBA(cabecera != NULL && fila != NULL, "no encuentro cabecera y fila");
        if (cabecera && fila) {
            cabecera++;
            fila++;
            const char *col_cab = strstr(cabecera, "segundos");
            const char *col_fila = strstr(fila, "3.000");
            COMPRUEBA(col_cab != NULL && col_fila != NULL, "no encuentro las columnas");
            if (col_cab && col_fila) {
                size_t fin_cab = (size_t)(col_cab - cabecera) + strlen("segundos");
                size_t fin_fila = (size_t)(col_fila - fila) + strlen("3.000");
                COMPRUEBA(fin_cab == fin_fila,
                          "la columna de segundos no está alineada (%zu != %zu)", fin_cab,
                          fin_fila);
            }
        }
        free(texto);
    }

    // Con la traza apagada no se escribe nada.
    traza(NULL);
    FILE *f = tmpfile();
    perfil_vuelca(f);
    COMPRUEBA(ftell(f) == 0, "apagada no vuelca nada");
    fclose(f);
}

static void prueba_memoria(void) {
    traza("1");
    COMPRUEBA(perfil_memoria_actual() == 0, "debería empezar sin reservas vivas");
    COMPRUEBA(perfil_memoria_pico() == 0, "debería empezar sin pico");

    size_t grande = PERFIL_UMBRAL_MEMORIA * 4;
    void *p = perfil_malloc(grande);
    COMPRUEBA(p != NULL, "no se pudo reservar");
    if (!p) return;
    COMPRUEBA(((uintptr_t)p % _Alignof(max_align_t)) == 0, "la reserva debe venir alineada");
    memset(p, 0x5a, grande);
    COMPRUEBA(((unsigned char *)p)[grande - 1] == 0x5a, "la reserva debe ser usable");
    COMPRUEBA(perfil_memoria_actual() == grande, "actual tras reservar: %llu",
              (unsigned long long)perfil_memoria_actual());
    COMPRUEBA(perfil_memoria_pico() == grande, "pico tras reservar: %llu",
              (unsigned long long)perfil_memoria_pico());

    void *pequeno = perfil_malloc(16);
    COMPRUEBA(pequeno != NULL, "no se pudo reservar pequeño");
    if (pequeno) {
        memset(pequeno, 0xa5, 16);
        COMPRUEBA(perfil_memoria_actual() == grande, "lo pequeño no se cuenta");
        perfil_free(pequeno);
    }

    perfil_free(p);
    COMPRUEBA(perfil_memoria_actual() == 0, "actual tras liberar: %llu",
              (unsigned long long)perfil_memoria_actual());
    COMPRUEBA(perfil_memoria_pico() == grande, "el pico se conserva tras liberar");

    // El pico aparece en el volcado (256 KiB).
    perfil_free(perfil_malloc(grande));
    char *texto = vuelca_a_texto();
    COMPRUEBA(texto != NULL, "no se pudo capturar el volcado de memoria");
    if (texto) {
        COMPRUEBA(strstr(texto, "memoria: pico 256.0 KiB") != NULL, "el pico en el volcado");
        COMPRUEBA(strstr(texto, "actual 0 B") != NULL, "la memoria actual en el volcado");
        free(texto);
    }
}

int main(void) {
    prueba_nombres();
    prueba_sumas();
    prueba_apagada();
    prueba_filtro();
    prueba_volcado();
    prueba_memoria();

    // Que el volcado automático del atexit no ensucie la salida de las pruebas.
    unsetenv("ANACLETO_TRAZA");
    perfil_inicia();

    if (fallos) {
        fprintf(stderr, "%d comprobaciones fallidas\n", fallos);
        return 1;
    }
    printf("perfil: todas las pruebas pasan\n");
    return 0;
}
