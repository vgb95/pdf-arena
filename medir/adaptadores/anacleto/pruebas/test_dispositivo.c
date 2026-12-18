// Pruebas del dispositivo de dibujo de Anacleto: máscaras suaves de grupo.
//
// Se compilan y ejecutan con:
//   cc -std=c11 -Wall -Wextra -O2 -I include -I src pruebas/test_dispositivo.c src/*.c -lm
//
// La primera parte prueba la conversión de un lienzo RGBA premultiplicado a una
// máscara de un canal; la segunda construye a mano un PDF mínimo con una página
// que pinta un cuadrado rojo dentro de un grupo con /SMask de luminancia, cuyo
// formulario /G pinta medio gris.

#define _POSIX_C_SOURCE 200809L

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "anacleto.h"
#include "contenido.h"
#include "dispositivo.h"
#include "pdf.h"
#include "raster.h"
#include "trans.h"

static int fallos;

#define COMPROBAR(cond, ...)                                     \
    do {                                                         \
        if (!(cond)) {                                           \
            fprintf(stderr, "FALLO %s:%d: ", __FILE__, __LINE__); \
            fprintf(stderr, __VA_ARGS__);                         \
            fputc('\n', stderr);                                  \
            fallos++;                                            \
        }                                                        \
    } while (0)

// ------------------------------------------------------------------ conversión

static void prueba_conversion(void) {
    // Luminancia: dos píxeles por fila. Se comprueban las posiciones donde
    // escribe la conversión (el primer byte de cada píxel), no los canales
    // vecinos.
    uint8_t pix[2 * 2 * 4] = {
        255, 0,   0,   255,  0,   255, 0,   128,
        0,   0,   255, 255,  255, 255, 255, 64,
    };
    LienzoTrans l = {2, 2, 8, pix};
    MascaraSuave m = trans_mascara_de_lienzo(&l, 2, 2, 1);
    COMPROBAR(m.ancho == 2 && m.alto == 2 && m.zancada == 8 && m.datos == pix,
              "conversión: vista %dx%d paso %d", m.ancho, m.alto, (int)m.zancada);
    COMPROBAR(pix[0] == 77, "conversión: luminancia del rojo (%d)", pix[0]);
    COMPROBAR(pix[1] == 150, "conversión: luminancia del verde (%d)", pix[1]);
    COMPROBAR(pix[8] == 28, "conversión: luminancia del azul (%d)", pix[8]);
    COMPROBAR(pix[9] == 255, "conversión: luminancia del blanco (%d)", pix[9]);

    // Alfa, sobre un lienzo nuevo: la conversión anterior pisó el primero.
    uint8_t pix2[2 * 2 * 4] = {
        10, 20, 30, 255, 40, 50, 60, 128,
        70, 80, 90, 7,   1,  2,  3,  64,
    };
    LienzoTrans l2 = {2, 2, 8, pix2};
    MascaraSuave a = trans_mascara_de_lienzo(&l2, 2, 2, 0);
    COMPROBAR(a.datos[0] == 255 && a.datos[1] == 128 && a.datos[8] == 7 &&
                  a.datos[9] == 64,
              "conversión: alfa %d %d %d %d", a.datos[0], a.datos[1], a.datos[8],
              a.datos[9]);

    // Las medidas se recortan al lienzo.
    MascaraSuave r = trans_mascara_de_lienzo(&l2, 9, 9, 1);
    COMPROBAR(r.ancho == 2 && r.alto == 2, "conversión: recorte %dx%d", r.ancho, r.alto);
}

// ------------------------------------------------------------------ búfer

typedef struct {
    uint8_t *p;
    size_t n, cap;
} Buf;

static void b_reservar(Buf *b, size_t extra) {
    if (extra > SIZE_MAX - b->n) {
        fprintf(stderr, "prueba: desbordamiento\n");
        exit(2);
    }
    size_t necesitado = b->n + extra;
    if (necesitado <= b->cap) return;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < necesitado) cap *= 2;
    uint8_t *p = realloc(b->p, cap);
    if (!p) {
        fprintf(stderr, "prueba: sin memoria\n");
        exit(2);
    }
    b->p = p;
    b->cap = cap;
}

static void b_datos(Buf *b, const void *d, size_t n) {
    b_reservar(b, n);
    if (n) memcpy(b->p + b->n, d, n);
    b->n += n;
}

static void b_texto(Buf *b, const char *s) { b_datos(b, s, strlen(s)); }

static void b_printf(Buf *b, const char *formato, ...) {
    va_list ap;
    char tmp[512];
    va_start(ap, formato);
    int r = vsnprintf(tmp, sizeof tmp, formato, ap);
    va_end(ap);
    if (r < 0) exit(2);
    if ((size_t)r < sizeof tmp) {
        b_datos(b, tmp, (size_t)r);
        return;
    }
    char *grande = malloc((size_t)r + 1);
    if (!grande) exit(2);
    va_start(ap, formato);
    vsnprintf(grande, (size_t)r + 1, formato, ap);
    va_end(ap);
    b_datos(b, grande, (size_t)r);
    free(grande);
}

// ------------------------------------------------------------------ PDF mínimo

// Objetos: 1 catálogo, 2 árbol de páginas, 3 página, 4 contenido, 5 ExtGState
// con /SMask y 6 formulario /G de la máscara.
static void escribe_pdf(Buf *b, size_t *off) {
    b_texto(b, "%PDF-1.7\n");
    off[1] = b->n;
    b_texto(b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b->n;
    b_texto(b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = b->n;
    b_texto(b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
               "/Resources << /ExtGState << /GS1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");

    // Volteo de página como el del adaptador (PDF con y hacia arriba, píxeles
    // hacia abajo) en la matriz del dispositivo: con él, el cuadrante inferior
    // izquierdo de la máscara cae en la mitad inferior del lienzo.
    static const char contenido[] = "q /GS1 gs 1 0 0 rg 0 0 100 100 re f Q";
    off[4] = b->n;
    b_printf(b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             sizeof contenido - 1, contenido);

    off[5] = b->n;
    b_texto(b, "5 0 obj\n<< /Type /ExtGState /SMask << /S /Luminosity /G 6 0 R >> >>\n"
               "endobj\n");

    // La máscara mide el doble que el grupo (BBox 200x200 frente a 100x100) y
    // pinta solo el cuadrante inferior izquierdo: el ajuste la escala a la mitad
    // y, con el volteo de la página, cae en la mitad inferior del lienzo.
    static const char mascara[] = "0.5 g 0 0 100 100 re f";
    off[6] = b->n;
    b_printf(b, "6 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 200 200] "
                "/Group << /S /Transparency /CS /DeviceGray >> /Resources << >> "
                "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             sizeof mascara - 1, mascara);

    size_t inicio = b->n;
    b_texto(b, "xref\n0 7\n");
    b_texto(b, "0000000000 65535 f \n");
    for (int i = 1; i <= 6; i++) b_printf(b, "%010zu 00000 n \n", off[i]);
    b_printf(b, "trailer\n<< /Size 7 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);
}

// Escribe el búfer en un temporal y devuelve su ruta por `ruta`.
static int escribe_temporal(const Buf *b, char *ruta, size_t cap) {
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = ".";
    int escrito = snprintf(ruta, cap, "%s/anacleto_dispositivo_XXXXXX", dir);
    if (escrito < 0 || (size_t)escrito >= cap) return -1;
    int fd = mkstemp(ruta);
    if (fd < 0) return -1;
    size_t puesto = 0;
    while (puesto < b->n) {
        ssize_t r = write(fd, b->p + puesto, b->n - puesto);
        if (r <= 0) {
            close(fd);
            unlink(ruta);
            return -1;
        }
        puesto += (size_t)r;
    }
    if (close(fd) != 0) {
        unlink(ruta);
        return -1;
    }
    return 0;
}

// ------------------------------------------------------------------ máscara en grupo

static void prueba_mascara_de_grupo(void) {
    Buf b = {0};
    size_t off[7] = {0};
    escribe_pdf(&b, off);
    char ruta[4096];
    int listo = escribe_temporal(&b, ruta, sizeof ruta);
    COMPROBAR(listo == 0, "máscara: no se pudo escribir el PDF temporal");
    free(b.p);
    if (listo != 0) return;

    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);  // el mmap sigue vivo
    COMPROBAR(e == A_OK && doc != NULL, "máscara: abre el PDF (%d)", (int)e);
    if (!doc) return;
    PdfPagina *pagina = pdf_pagina(doc, 1);
    COMPROBAR(pagina != NULL, "máscara: página 1");
    Lienzo *lienzo = pagina ? lienzo_nuevo(100, 100) : NULL;
    COMPROBAR(lienzo != NULL, "máscara: lienzo");
    Dispositivo *disp = lienzo ? dispositivo_nuevo(lienzo, NULL) : NULL;
    COMPROBAR(disp != NULL, "máscara: dispositivo");
    if (pagina && disp && lienzo) {
        dispositivo_documento(disp, doc);
        dispositivo_matriz(disp, (Matriz){1, 0, 0, -1, 0, 100});  // volteo de página
        e = contenido_ejecutar(doc, pagina, disp, disp);
        COMPROBAR(e == A_OK, "máscara: ejecuta el contenido (%d)", (int)e);
        const uint8_t *datos = lienzo_datos_const(lienzo);
        const uint8_t *abajo = datos + ((size_t)75 * 100 + 10) * 4;
        const uint8_t *arriba = datos + ((size_t)25 * 100 + 10) * 4;
        const uint8_t *der = datos + ((size_t)75 * 100 + 90) * 4;
        COMPROBAR(abajo[3] > 100 && abajo[3] < 160, "máscara: alfa abajo a la izquierda (%d)",
                  abajo[3]);
        COMPROBAR(abajo[0] == abajo[3] && abajo[1] == 0 && abajo[2] == 0,
                  "máscara: rojo premultiplicado (%d %d %d %d)", abajo[0], abajo[1],
                  abajo[2], abajo[3]);
        // Detecta el espejo vertical: la máscara solo pinta la mitad inferior.
        COMPROBAR(arriba[3] == 0, "máscara: la mitad superior no se pinta (%d)", arriba[3]);
        COMPROBAR(der[0] == 0 && der[1] == 0 && der[2] == 0 && der[3] == 0,
                  "máscara: fuera de la máscara queda transparente (%d %d %d %d)",
                  der[0], der[1], der[2], der[3]);
    }
    if (disp) dispositivo_libre(disp);
    if (lienzo) lienzo_libre(lienzo);
    if (pagina) pdf_pagina_libre(pagina);
    pdf_cerrar(doc);
}

int main(void) {
    prueba_conversion();
    prueba_mascara_de_grupo();
    if (fallos) {
        fprintf(stderr, "%d fallo(s)\n", fallos);
        return 1;
    }
    printf("test_dispositivo: todo correcto\n");
    return 0;
}
