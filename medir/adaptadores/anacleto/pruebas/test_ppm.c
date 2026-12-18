// Pruebas de la utilidad PPM de Anacleto.
//
// Se compilan y ejecutan con:
//   cc -std=c11 -Wall -Wextra -O2 -I include -I src pruebas/test_ppm.c src/ppm.c -o prueba_ppm
//   ./prueba_ppm
//
// Cubre la ida y vuelta por fichero y por buffer, la cabecera con comentarios y
// espacios, el fichero truncado y los errores de ruta. Los ficheros temporales
// se crean en el directorio actual con el pid en el nombre y se borran al
// terminar cada prueba.
#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "ppm.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int fallos;

#define COMPROBAR(cond)                                                     \
    do {                                                                    \
        if (!(cond)) {                                                      \
            fallos++;                                                       \
            fprintf(stderr, "FALLO %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                   \
    } while (0)

// Ruta temporal única por proceso y prueba. El búfer es estático: se usa
// inmediatamente y no se guarda.
static const char *ruta_prueba(const char *sufijo) {
    static char ruta[512];
    snprintf(ruta, sizeof ruta, "ppm_prueba_%ld_%s", (long)getpid(), sufijo);
    return ruta;
}

static int escribir_crudo(const char *ruta, const void *cabecera, size_t n_cabecera,
                          const void *raster, size_t n_raster) {
    FILE *f = fopen(ruta, "wb");
    size_t escrito = 0;
    if (!f) return -1;
    if (n_cabecera) escrito += fwrite(cabecera, 1, n_cabecera, f);
    if (n_raster) escrito += fwrite(raster, 1, n_raster, f);
    if (fclose(f) != 0) return -1;
    return escrito == n_cabecera + n_raster ? 0 : -1;
}

// Igual, con una cabecera literal (se usa sizeof: solo vale con literales).
#define ESCRIBIR_CRUDO(ruta, cabecera, raster, n_raster) \
    escribir_crudo((ruta), (cabecera), sizeof(cabecera) - 1, (raster), (n_raster))

// ------------------------------------------------------------------ pruebas

static void prueba_ida_y_vuelta(void) {
    enum { ANCHO = 13, ALTO = 7 };
    uint8_t original[ANCHO * ALTO * 3];
    const char *ruta = ruta_prueba("vuelta.ppm");
    uint8_t *leido = NULL;
    int ancho = 0, alto = 0;
    size_t i;

    for (i = 0; i < sizeof original; i++) original[i] = (uint8_t)(i * 37u + 11u);
    // Los primeros bytes del raster son espacio, para que un lector que se coma
    // el blanco (o un comentario) después del 255 pierda píxeles.
    original[0] = '\n';
    original[1] = ' ';
    original[2] = '#';

    remove(ruta);
    COMPROBAR(ppm_escribir(ruta, original, ANCHO, ALTO) == 0);
    COMPROBAR(ppm_leer(ruta, &ancho, &alto, &leido) == 0);
    COMPROBAR(ancho == ANCHO);
    COMPROBAR(alto == ALTO);
    COMPROBAR(leido != NULL && memcmp(leido, original, sizeof original) == 0);
    free(leido);
    remove(ruta);
}

static void prueba_buffer(void) {
    static const uint8_t pixeles[2 * 2 * 3] = {
        10, 20, 30, 40, 50, 60,
        70, 80, 90, 100, 110, 120,
    };
    static const char cabecera[] = "P6\n2 2\n255\n";
    const char *ruta = ruta_prueba("buffer.ppm");
    uint8_t *datos = NULL;
    size_t n = 0;
    uint8_t *leido = NULL;
    int ancho = 0, alto = 0;

    COMPROBAR(ppm_escribir_buffer(&datos, &n, pixeles, 2, 2) == 0);
    COMPROBAR(datos != NULL);
    COMPROBAR(n == sizeof cabecera - 1 + sizeof pixeles);
    if (datos) {
        COMPROBAR(memcmp(datos, cabecera, sizeof cabecera - 1) == 0);
        COMPROBAR(memcmp(datos + sizeof cabecera - 1, pixeles, sizeof pixeles) == 0);
    }
    // El buffer escrito se lee igual que un fichero.
    COMPROBAR(datos != NULL && escribir_crudo(ruta, datos, n, NULL, 0) == 0);
    COMPROBAR(ppm_leer(ruta, &ancho, &alto, &leido) == 0);
    COMPROBAR(ancho == 2 && alto == 2);
    COMPROBAR(leido != NULL && memcmp(leido, pixeles, sizeof pixeles) == 0);
    free(leido);
    free(datos);
    remove(ruta);

    // Sin salida o sin píxeles no hay buffer.
    COMPROBAR(ppm_escribir_buffer(NULL, &n, pixeles, 2, 2) == -1);
    COMPROBAR(ppm_escribir_buffer(&datos, &n, NULL, 2, 2) == -1);
    COMPROBAR(ppm_escribir_buffer(&datos, &n, pixeles, 0, 2) == -1);
}

static void prueba_cabecera_con_comentarios(void) {
    static const char cabecera[] =
        "\n # comentario antes de la firma\n"
        "P6\n"
        "# tamaño de la imagen\n"
        "3\t2\n"
        "# 8 bits por componente\n"
        "255\r\n";
    static const uint8_t raster[3 * 2 * 3] = {
        0, 1, 2, 3, 4, 5, 6, 7, 8,
        9, 10, 11, 12, 13, 14, 15, 16, 17,
    };
    const char *ruta = ruta_prueba("comentada.ppm");
    uint8_t *leido = NULL;
    int ancho = 0, alto = 0;

    COMPROBAR(ESCRIBIR_CRUDO(ruta, cabecera, raster, sizeof raster) == 0);
    COMPROBAR(ppm_leer(ruta, &ancho, &alto, &leido) == 0);
    COMPROBAR(ancho == 3 && alto == 2);
    COMPROBAR(leido != NULL && memcmp(leido, raster, sizeof raster) == 0);
    free(leido);
    remove(ruta);
}

static void prueba_truncado(void) {
    const char *ruta = ruta_prueba("truncado.ppm");
    static const uint8_t pocos[5] = {1, 2, 3, 4, 5};
    int ancho = 0, alto = 0;
    uint8_t *rgb = NULL;

    // Cabecera de 64x64 (12288 bytes de raster) con solo 5 bytes detrás.
    COMPROBAR(ESCRIBIR_CRUDO(ruta, "P6\n64 64\n255\n", pocos, sizeof pocos) == 0);
    COMPROBAR(ppm_leer(ruta, &ancho, &alto, &rgb) == -1);
    COMPROBAR(rgb == NULL);
    remove(ruta);

    // Solo cabecera, sin raster.
    COMPROBAR(ESCRIBIR_CRUDO(ruta, "P6\n1 1\n255\n", NULL, 0) == 0);
    COMPROBAR(ppm_leer(ruta, &ancho, &alto, &rgb) == -1);
    COMPROBAR(rgb == NULL);
    remove(ruta);

    // Cortada a mitad de la cabecera.
    COMPROBAR(ESCRIBIR_CRUDO(ruta, "P6\n3", NULL, 0) == 0);
    COMPROBAR(ppm_leer(ruta, &ancho, &alto, &rgb) == -1);
    remove(ruta);

    // 16 bits por componente: no se soporta.
    COMPROBAR(ESCRIBIR_CRUDO(ruta, "P6\n1 1\n65535\n", pocos, 3) == 0);
    COMPROBAR(ppm_leer(ruta, &ancho, &alto, &rgb) == -1);
    remove(ruta);

    // Falta el blanco obligatorio tras el máximo.
    COMPROBAR(ESCRIBIR_CRUDO(ruta, "P6\n1 1\n255", pocos, 3) == 0);
    COMPROBAR(ppm_leer(ruta, &ancho, &alto, &rgb) == -1);
    remove(ruta);
}

static void prueba_rutas(void) {
    static const uint8_t pixel[3] = {1, 2, 3};
    const char *inexistente = ruta_prueba("no_existe.ppm");
    int ancho = 7, alto = 9;
    uint8_t *rgb = NULL;

    remove(inexistente);
    COMPROBAR(ppm_leer(inexistente, &ancho, &alto, &rgb) == -1);
    COMPROBAR(rgb == NULL);

    // Un directorio que no existe: no se puede crear el temporal.
    COMPROBAR(ppm_escribir("directorio_que_no_existe_ppm/imagen.ppm", pixel, 1, 1) == -1);

    // Argumentos imposibles: se rechazan antes de tocar el disco.
    COMPROBAR(ppm_escribir(NULL, pixel, 1, 1) == -1);
    COMPROBAR(ppm_escribir("x.ppm", NULL, 1, 1) == -1);
    COMPROBAR(ppm_escribir("x.ppm", pixel, 0, 1) == -1);
    COMPROBAR(ppm_escribir("x.ppm", pixel, 1, -1) == -1);
    COMPROBAR(ppm_escribir_buffer(NULL, NULL, pixel, 1, 1) == -1);
    COMPROBAR(ppm_leer(NULL, &ancho, &alto, &rgb) == -1);
}

int main(void) {
    prueba_ida_y_vuelta();
    prueba_buffer();
    prueba_cabecera_con_comentarios();
    prueba_truncado();
    prueba_rutas();
    if (fallos) {
        fprintf(stderr, "%d fallos\n", fallos);
        return 1;
    }
    printf("todo bien\n");
    return 0;
}
