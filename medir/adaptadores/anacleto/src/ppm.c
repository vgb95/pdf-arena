// ppm.c: escritura y lectura de imágenes PPM (P6) de Anacleto.
//
// Ataca a todos los monstruos por igual: es el formato en que el arnés y las
// pruebas guardan y comparan lo dibujado, no una pieza del dibujo. El raster se
// escribe entero de una vez (en trozos de 1 GiB, por si write no acepta más) y
// los tamaños se calculan en 64 bits: ancho*alto*3 de una imagen de millones de
// píxeles no cabe en un int. Al leer, la cabecera se analiza con tolerancia a
// espacios y comentarios, y el raster se reserva solo si el fichero de verdad
// tiene esos bytes: una cabecera mentirosa no puede pedir 30 GB.
//
// La escritura es atómica: temporal junto al destino y rename al final. Si algo
// falla (o el proceso muere) el destino no queda a medias; a lo sumo sobra el
// temporal. No se hace fsync: el objetivo es no dejar ficheros a medias por un
// fallo del proceso, no sobrevivir a una caída del sistema.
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

#include <ctype.h>
#include <errno.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

// ------------------------------------------------------------------ escritura

// Prepara la cabecera P6 y comprueba el tamaño. 'total' sale ya como size_t
// (garantizado que cabe) y 'ncab' es la longitud de la cabecera.
static int preparar(const uint8_t *rgb, int ancho, int alto, char *cabecera,
                    size_t capacidad, size_t *ncab, size_t *total) {
    uint64_t t;
    size_t tam;
    int n;
    if (!rgb || ancho <= 0 || alto <= 0) return -1;
    // ancho y alto son int positivos: el producto máximo (~1,4e19) cabe en 64 bits.
    t = (uint64_t)ancho * (uint64_t)alto * 3u;
    tam = (size_t)t;
    if ((uint64_t)tam != t) return -1;  // no cabe en size_t (32 bits)
    n = snprintf(cabecera, capacidad, "P6\n%d %d\n255\n", ancho, alto);
    if (n < 0 || (size_t)n >= capacidad) return -1;
    *ncab = (size_t)n;
    *total = tam;
    return 0;
}

// Escribe 'n' bytes, reintentando si una señal corta el write. En trozos de
// 1 GiB para no pasarse del máximo que acepta write en algunos sistemas.
static int escribir_todo(int fd, const uint8_t *p, size_t n) {
    while (n > 0) {
        size_t trozo = n > ((size_t)1 << 30) ? ((size_t)1 << 30) : n;
        ssize_t w = write(fd, p, trozo);
        if (w < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (w == 0) return -1;
        p += (size_t)w;
        n -= (size_t)w;
    }
    return 0;
}

int ppm_escribir(const char *ruta, const uint8_t *rgb, int ancho, int alto) {
    char cabecera[64];
    size_t ncab = 0, total = 0, largo, cap;
    char *temporal;
    int fd, r, mal = 0;

    if (!ruta) return -1;
    if (preparar(rgb, ancho, alto, cabecera, sizeof cabecera, &ncab, &total) != 0) return -1;

    largo = strlen(ruta);
    if (largo > SIZE_MAX - 16) return -1;
    cap = largo + 16;
    temporal = malloc(cap);
    if (!temporal) return -1;
    r = snprintf(temporal, cap, "%s.tmp.XXXXXX", ruta);
    if (r < 0 || (size_t)r >= cap) {
        free(temporal);
        return -1;
    }
    fd = mkstemp(temporal);
    if (fd < 0) {
        free(temporal);
        return -1;
    }
    // mkstemp crea 0600; el PPM final debe quedar con los permisos de siempre.
    {
        mode_t mascara = umask(0);
        umask(mascara);
        (void)fchmod(fd, (mode_t)(0666 & ~mascara));
    }
    if (escribir_todo(fd, (const uint8_t *)cabecera, ncab) != 0) mal = 1;
    if (!mal && escribir_todo(fd, rgb, total) != 0) mal = 1;
    if (close(fd) != 0) mal = 1;
    if (mal || rename(temporal, ruta) != 0) {
        remove(temporal);
        free(temporal);
        return -1;
    }
    free(temporal);
    return 0;
}

int ppm_escribir_buffer(uint8_t **datos, size_t *n, const uint8_t *rgb, int ancho, int alto) {
    char cabecera[64];
    size_t ncab = 0, total = 0;
    uint8_t *p;

    if (!datos || !n) return -1;
    *datos = NULL;
    *n = 0;
    if (preparar(rgb, ancho, alto, cabecera, sizeof cabecera, &ncab, &total) != 0) return -1;
    if (total > SIZE_MAX - ncab) return -1;
    p = malloc(ncab + total);
    if (!p) return -1;
    memcpy(p, cabecera, ncab);
    memcpy(p + ncab, rgb, total);
    *datos = p;
    *n = ncab + total;
    return 0;
}

// ------------------------------------------------------------------- lectura

typedef struct {
    FILE *f;
} Lector;

// Consume espacios y comentarios ('#' hasta el fin de línea) y deja el
// siguiente carácter sin consumir. Devuelve -1 si el fichero se acaba antes.
static int saltar_espacios(Lector *l) {
    int c;
    for (;;) {
        c = fgetc(l->f);
        if (c == '#') {
            do {
                c = fgetc(l->f);
            } while (c != '\n' && c != EOF);
            continue;
        }
        if (c == EOF) return -1;
        if (!isspace(c)) {
            ungetc(c, l->f);
            return 0;
        }
    }
}

// Lee un entero decimal sin signo, precedido de espacios o comentarios.
static int leer_entero(Lector *l, uint64_t *v) {
    uint64_t r = 0;
    int c;
    if (saltar_espacios(l) != 0) return -1;
    c = fgetc(l->f);
    if (c < '0' || c > '9') return -1;
    while (c >= '0' && c <= '9') {
        unsigned d = (unsigned)(c - '0');
        if (r > (UINT64_MAX - d) / 10u) return -1;
        r = r * 10u + d;
        c = fgetc(l->f);
    }
    if (c != EOF) ungetc(c, l->f);
    *v = r;
    return 0;
}

int ppm_leer(const char *ruta, int *ancho, int *alto, uint8_t **rgb) {
    FILE *f;
    Lector l;
    uint64_t w = 0, h = 0, maxv = 0, total;
    uint8_t *p = NULL;
    int c;

    if (!ruta || !ancho || !alto || !rgb) return -1;
    *ancho = 0;
    *alto = 0;
    *rgb = NULL;

    f = fopen(ruta, "rb");
    if (!f) return -1;
    l.f = f;

    if (saltar_espacios(&l) != 0 || fgetc(f) != 'P' || fgetc(f) != '6') goto mal;
    if (leer_entero(&l, &w) != 0 || leer_entero(&l, &h) != 0 || leer_entero(&l, &maxv) != 0) goto mal;
    if (w < 1 || h < 1 || w > (uint64_t)INT_MAX || h > (uint64_t)INT_MAX || maxv != 255) goto mal;

    // Exactamente un espacio tras el máximo: el raster puede empezar por un
    // byte que también sea espacio (0x0a, 0x20...) y no se puede saltar.
    // Se tolera el par CRLF.
    c = fgetc(f);
    if (c == '\r') c = fgetc(f);
    if (c == EOF || !isspace(c)) goto mal;

    // w y h ya están acotados a INT_MAX: w*h*3 cabe en 64 bits.
    total = w * h * 3u;
    {
        size_t tam = (size_t)total;
        if ((uint64_t)tam != total) goto mal;
    }
    {
        // No reservar lo que el fichero no tiene: una cabecera mentirosa no
        // puede pedir una asignación enorme.
        struct stat st;
        off_t pos = ftello(f);
        if (pos < 0 || fstat(fileno(f), &st) != 0) goto mal;
        if (st.st_size < pos || (uint64_t)(st.st_size - pos) < total) goto mal;
    }
    p = malloc((size_t)total);
    if (!p) goto mal;
    if (fread(p, 1, (size_t)total, f) != (size_t)total) goto mal;

    fclose(f);
    *ancho = (int)w;
    *alto = (int)h;
    *rgb = p;
    return 0;

mal:
    free(p);
    fclose(f);
    return -1;
}
