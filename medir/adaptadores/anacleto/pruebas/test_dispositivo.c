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
                "/Matrix [0.5 0 0 0.5 0 0] "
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

static void escribe_pdf_patron_hueco(Buf *b, size_t off[7]) {
    b_texto(b, "%PDF-1.4\n");
    off[1] = b->n;
    b_texto(b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b->n;
    b_texto(b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = b->n;
    b_texto(b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
               "/Resources << /Pattern << /P 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
    static const char contenido[] =
        "q 0.5 0 0 0.5 0 0 cm /Pattern cs /P scn "
        "20 20 160 160 re 60 60 80 80 re f* Q";
    off[4] = b->n;
    b_printf(b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             sizeof contenido - 1, contenido);
    static const char pat[] = "0 1 0 rg 0 0 10 10 re f";
    off[5] = b->n;
    b_printf(b, "5 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 2 "
                "/BBox [0 0 10 10] /XStep 10 /YStep 10 /Resources << >> "
                "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             sizeof pat - 1, pat);
    size_t inicio = b->n;
    b_texto(b, "xref\n0 6\n0000000000 65535 f \n");
    for (int i = 1; i <= 5; i++) b_printf(b, "%010zu 00000 n \n", off[i]);
    b_printf(b, "trailer\n<< /Size 6 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);
}

static void prueba_patron_hueco_y_rect_y_guion(void) {
    // 1. Patrón con agujero par-impar (f*) y CTM 0.5 en el stream.
    Buf b = {0};
    size_t off[7] = {0};
    escribe_pdf_patron_hueco(&b, off);
    char ruta[4096];
    int listo = escribe_temporal(&b, ruta, sizeof ruta);
    COMPROBAR(listo == 0, "patrón hueco: temporal");
    free(b.p);
    if (listo == 0) {
        PdfDoc *doc = NULL;
        AEstado e = pdf_abrir(ruta, &doc);
        unlink(ruta);
        COMPROBAR(e == A_OK && doc != NULL, "patrón hueco: abre PDF");
        if (doc) {
            PdfPagina *pag = pdf_pagina(doc, 1);
            Lienzo *lz = pag ? lienzo_nuevo(100, 100) : NULL;
            Dispositivo *disp = lz ? dispositivo_nuevo(lz, NULL) : NULL;
            if (pag && lz && disp) {
                dispositivo_documento(disp, doc);
                dispositivo_matriz(disp, (Matriz){1, 0, 0, -1, 0, 100});
                e = contenido_ejecutar(doc, pag, disp, disp);
                dispositivo_reiniciar(disp, NULL);
                COMPROBAR(e == A_OK, "patrón hueco: ejecuta");
                const uint8_t *px = lienzo_datos_const(lz);
                const uint8_t *borde = px + ((size_t)50 * 100 + 20) * 4;
                const uint8_t *centro = px + ((size_t)50 * 100 + 50) * 4;
                COMPROBAR(borde[1] > 240 && borde[0] < 10 && borde[3] > 240,
                          "patrón hueco: anillo verde (%d %d %d %d)",
                          borde[0], borde[1], borde[2], borde[3]);
                COMPROBAR(centro[3] == 0, "patrón hueco: centro vacío (%d)", centro[3]);
            }
            if (disp) dispositivo_libre(disp);
            if (lz) lienzo_libre(lz);
            if (pag) pdf_pagina_libre(pag);
            pdf_cerrar(doc);
        }
    }

    // 2. Rectángulo opaco alineado a ejes (entero + fraccional) y
    // 3. Dos franjas disjuntas adyacentes con micro-guiones (sin costura).
    Lienzo *lz = lienzo_nuevo(40, 40);
    Dispositivo *disp = lz ? dispositivo_nuevo(lz, NULL) : NULL;
    COMPROBAR(lz && disp, "rect/guion: crea lienzo y dispositivo");
    if (lz && disp) {
        Segmento rs[5] = {
            {SEG_MOVER, {5, 5}, {5, 5}, {5, 5}},
            {SEG_LINEA, {15, 5}, {15, 5}, {15, 5}},
            {SEG_LINEA, {15, 15}, {15, 15}, {15, 15}},
            {SEG_LINEA, {5, 15}, {5, 15}, {5, 15}},
            {SEG_CERRAR, {5, 5}, {5, 5}, {5, 5}},
        };
        RutaContenido rr = {rs, 5, 5, {5, 5, 15, 15}};
        disp->rellenar(disp, &rr, REGLA_NO_CERO, (Color){1, 0, 0, 1}, 1.0, NULL);
        const uint8_t *px = lienzo_datos_const(lz);
        const uint8_t *in = px + ((size_t)10 * 40 + 10) * 4;
        const uint8_t *out = px + ((size_t)2 * 40 + 2) * 4;
        COMPROBAR(in[0] == 255 && in[1] == 0 && in[3] == 255 && out[3] == 0,
                  "rect opaco entero: dentro=(%d %d %d %d) fuera=%d",
                  in[0], in[1], in[2], in[3], out[3]);

        // Micro-guiones adyacentes en y=20.5..25.5 y y=25.5..30.5, centrados en 23 y 28
        // (misma familia, duty 0.5). En y=25 (py=25.5) ambas aportan 0.5*0.5=0.25:
        // suma aditiva = 0.50 (~128), frente a Source-Over = 0.4375 (~112).
        double gd[2] = {0.01, 0.01};
        Segmento s1[2] = {{SEG_MOVER, {0, 23.0}, {0, 23.0}, {0, 23.0}},
                          {SEG_LINEA, {40, 23.0}, {40, 23.0}, {40, 23.0}}};
        Segmento s2[2] = {{SEG_MOVER, {0, 28.0}, {0, 28.0}, {0, 28.0}},
                          {SEG_LINEA, {40, 28.0}, {40, 28.0}, {40, 28.0}}};
        RutaContenido r1 = {s1, 2, 2, {0, 23.0, 40, 23.0}};
        RutaContenido r2 = {s2, 2, 2, {0, 28.0, 40, 28.0}};
        disp->trazar(disp, &r1, (Color){0, 0, 1, 1}, 1.0, 5.0, 0, 0, 10.0, gd, 2, 0.0, NULL);
        disp->trazar(disp, &r2, (Color){0, 0, 1, 1}, 1.0, 5.0, 0, 0, 10.0, gd, 2, 0.0, NULL);
        dispositivo_reiniciar(disp, NULL);
        const uint8_t *seam = px + ((size_t)25 * 40 + 20) * 4;
        const uint8_t *mid = px + ((size_t)22 * 40 + 20) * 4;
        COMPROBAR(seam[3] == mid[3] && seam[3] >= 125 && seam[3] <= 130,
                  "micro-guion costura: seam=%d mid=%d", seam[3], mid[3]);
    }
    if (disp) dispositivo_libre(disp);
    if (lz) lienzo_libre(lz);
}

static Lienzo *renderizar_pdf(const Buf *b, int w, int h) {
    char ruta[4096];
    if (escribe_temporal(b, ruta, sizeof ruta) != 0) return NULL;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    if (e != A_OK || !doc) return NULL;
    PdfPagina *pag = pdf_pagina(doc, 1);
    Lienzo *lz = pag ? lienzo_nuevo(w, h) : NULL;
    Dispositivo *disp = lz ? dispositivo_nuevo(lz, NULL) : NULL;
    if (pag && lz && disp) {
        dispositivo_documento(disp, doc);
        dispositivo_matriz(disp, (Matriz){1, 0, 0, -1, 0, (double)h});
        e = contenido_ejecutar(doc, pag, disp, disp);
        dispositivo_reiniciar(disp, NULL);
        COMPROBAR(e == A_OK, "renderizar_pdf: estado %d", (int)e);
    }
    if (disp) dispositivo_libre(disp);
    if (pag) pdf_pagina_libre(pag);
    pdf_cerrar(doc);
    return lz;
}

static void pdf_con_objetos(Buf *b, const char *media, const char *recursos,
                            const char *cont, const char *extra_objs[], int n_extra) {
    size_t off[16] = {0};
    int n_obj = 4 + n_extra;
    b_texto(b, "%PDF-1.4\n");
    off[1] = b->n;
    b_texto(b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b->n;
    b_texto(b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = b->n;
    b_printf(b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [%s] "
                "/Resources << %s >> /Contents 4 0 R >>\nendobj\n",
             media, recursos);
    off[4] = b->n;
    b_printf(b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             strlen(cont), cont);
    for (int i = 0; i < n_extra; i++) {
        off[5 + i] = b->n;
        b_printf(b, "%d 0 obj\n%s\nendobj\n", 5 + i, extra_objs[i]);
    }
    size_t xref = b->n;
    b_printf(b, "xref\n0 %d\n0000000000 65535 f \n", n_obj + 1);
    for (int i = 1; i <= n_obj; i++) b_printf(b, "%010zu 00000 n \n", off[i]);
    b_printf(b, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
             n_obj + 1, xref);
}

static void prueba_recorte_arbitrario(void) {
    // Recorte par-impar con agujero central + trazo, patrón y sombreado recortados.
    Buf b = {0};
    const char *cont =
        "0 0 1 rg 0 0 100 100 re f "
        "q 0 0 100 100 re 30 30 40 40 re W* n "
        "1 0 0 rg 0 0 100 100 re f "
        "0 1 0 RG 10 w 0 50 m 100 50 l S "
        "Q";
    pdf_con_objetos(&b, "0 0 100 100", "", cont, NULL, 0);
    Lienzo *lz = renderizar_pdf(&b, 100, 100);
    free(b.p);
    COMPROBAR(lz != NULL, "recorte hueco: lienzo");
    if (lz) {
        const uint8_t *px = lienzo_datos_const(lz);
        const uint8_t *centro = px + ((size_t)50 * 100 + 50) * 4;
        const uint8_t *fuera = px + ((size_t)50 * 100 + 15) * 4;
        const uint8_t *esq = px + ((size_t)10 * 100 + 10) * 4;
        COMPROBAR(centro[2] > 240 && centro[0] < 10 && centro[1] < 10,
                  "recorte hueco: centro azul (%d %d %d)", centro[0], centro[1], centro[2]);
        COMPROBAR(fuera[1] > 240 && fuera[0] < 10,
                  "recorte hueco: trazo verde fuera (%d %d %d)", fuera[0], fuera[1], fuera[2]);
        COMPROBAR(esq[0] > 240 && esq[1] < 10 && esq[2] < 10,
                  "recorte hueco: esquina roja (%d %d %d)", esq[0], esq[1], esq[2]);
        lienzo_libre(lz);
    }

    // Recorte triangular con sombreado axial y patron Type 1.
    Buf b2 = {0};
    const char *extras[3] = {
        "<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] /Extend [true true] /Function 6 0 R >>",
        "<< /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [1 0 0] /N 1 >>",
        ("<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 /BBox [0 0 10 10] "
         "/XStep 10 /YStep 10 /Resources << >> /Length 23 >>\nstream\n0 1 0 rg 0 0 10 10 re f\nendstream"),
    };
    const char *cont2 =
        "0 0 1 rg 0 0 100 100 re f "
        "q 10 10 m 90 10 l 50 90 l h W n /S sh Q "
        "q 0 60 m 40 60 l 20 100 l h W n /Pattern cs /P scn 0 60 40 40 re f Q";
    pdf_con_objetos(&b2, "0 0 100 100",
                    "/Shading << /S 5 0 R >> /Pattern << /P 7 0 R >>",
                    cont2, extras, 3);
    Lienzo *lz2 = renderizar_pdf(&b2, 100, 100);
    free(b2.p);
    COMPROBAR(lz2 != NULL, "recorte triangulo: lienzo");
    if (lz2) {
        const uint8_t *px = lienzo_datos_const(lz2);
        const uint8_t *in_sh = px + ((size_t)70 * 100 + 50) * 4;
        const uint8_t *out_sh = px + ((size_t)20 * 100 + 85) * 4;
        const uint8_t *in_pat = px + ((size_t)25 * 100 + 20) * 4;
        const uint8_t *out_pat = px + ((size_t)5 * 100 + 5) * 4;
        COMPROBAR(in_sh[0] > 240 && in_sh[2] < 10, "recorte sh dentro (%d %d %d)",
                  in_sh[0], in_sh[1], in_sh[2]);
        COMPROBAR(out_sh[2] > 240 && out_sh[0] < 10, "recorte sh fuera (%d %d %d)",
                  out_sh[0], out_sh[1], out_sh[2]);
        COMPROBAR(in_pat[1] > 240 && in_pat[2] < 10, "recorte pat dentro (%d %d %d)",
                  in_pat[0], in_pat[1], in_pat[2]);
        COMPROBAR(out_pat[2] > 240 && out_pat[1] < 10, "recorte pat fuera (%d %d %d)",
                  out_pat[0], out_pat[1], out_pat[2]);
        lienzo_libre(lz2);
    }

    // Recorte sobre imagen inline (RGB 2x2 rojo).
    Buf b3 = {0};
    const char *cont3 =
        "0 0 1 rg 0 0 100 100 re f "
        "q 50 10 m 90 90 l 10 90 l h W n "
        "q 100 0 0 100 0 0 cm BI /W 1 /H 1 /CS /RGB /BPC 8 /F /AHx ID FF0000> EI Q Q";
    pdf_con_objetos(&b3, "0 0 100 100", "", cont3, NULL, 0);
    Lienzo *lz3 = renderizar_pdf(&b3, 100, 100);
    free(b3.p);
    COMPROBAR(lz3 != NULL, "recorte imagen: lienzo");
    if (lz3) {
        const uint8_t *px = lienzo_datos_const(lz3);
        const uint8_t *in_im = px + ((size_t)30 * 100 + 50) * 4;
        const uint8_t *out_im = px + ((size_t)80 * 100 + 10) * 4;
        COMPROBAR(in_im[0] > 240 && in_im[2] < 10, "recorte img dentro (%d %d %d)",
                  in_im[0], in_im[1], in_im[2]);
        COMPROBAR(out_im[2] > 240 && out_im[0] < 10, "recorte img fuera (%d %d %d)",
                  out_im[0], out_im[1], out_im[2]);
        lienzo_libre(lz3);
    }
}

static void prueba_punto_guion_y_dominio_ancho(void) {
    // Regresión punto_guion (UAF en trazar_guion_micro) bajo ASan.
    Buf b = {0};
    const char *cont =
        "0 G "
        "[] 0 d 1 J 4 w 20 20 m 20 20 l S "
        "0 J 2 w [0.0002 0.0002] 0 d 30 20 m 90 20 l S "
        "[] 0 d 1 J 4 w 80 60 m 80 60 l S "
        "0 J 2 w [0.0002 0.0002] 0 d 30 60 m 90 60 l S "
        "[] 0 d 1 J 4 w 20 80 m 20 80 l S";
    pdf_con_objetos(&b, "0 0 100 100", "", cont, NULL, 0);
    Lienzo *lz = renderizar_pdf(&b, 100, 100);
    free(b.p);
    COMPROBAR(lz != NULL, "punto_guion: lienzo");
    if (lz) lienzo_libre(lz);

    // Regresión dominio_ancho (stack-buffer-overflow) + e_tramo (Type 2 y Type 3).
    Buf b2 = {0};
    const char *dom32 =
        "<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] /Extend [true true] "
        "/Function << /FunctionType 2 /Domain ["
        "0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 "
        "0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1"
        "] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> >>";
    pdf_con_objetos(&b2, "0 0 100 100", "/Shading << /S 5 0 R >>", "/S sh", &dom32, 1);
    Lienzo *lz2 = renderizar_pdf(&b2, 100, 100);
    free(b2.p);
    COMPROBAR(lz2 != NULL, "dominio_ancho: lienzo");
    if (lz2) {
        const uint8_t *px = lienzo_datos_const(lz2);
        const uint8_t *der = px + ((size_t)50 * 100 + 99) * 4;
        COMPROBAR(der[2] > 240 && der[0] < 10, "dominio_ancho: extremo azul (%d %d %d)",
                  der[0], der[1], der[2]);
        lienzo_libre(lz2);
    }

    // e_tramo: Type 2 con /Domain [0 2.5] -> en x=1 debe valer C1 (azul), no 0.4.
    Buf b3 = {0};
    const char *sh_dom =
        "<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] /Extend [true true] "
        "/Function << /FunctionType 2 /Domain [0 2.5] /C0 [1 0 0] /C1 [0 0 1] /N 1 >> >>";
    pdf_con_objetos(&b3, "0 0 100 100", "/Shading << /S 5 0 R >>", "/S sh", &sh_dom, 1);
    Lienzo *lz3 = renderizar_pdf(&b3, 100, 100);
    free(b3.p);
    COMPROBAR(lz3 != NULL, "e_tramo type2: lienzo");
    if (lz3) {
        const uint8_t *px = lienzo_datos_const(lz3);
        const uint8_t *der = px + ((size_t)50 * 100 + 99) * 4;
        COMPROBAR(der[2] > 245 && der[0] < 10, "e_tramo type2: x=1 -> C1 (%d %d %d)",
                  der[0], der[1], der[2]);
        lienzo_libre(lz3);
    }

    // e_tramo: Type 3 stitching con shading /Domain [2 6].
    Buf b4 = {0};
    const char *sh_st =
        "<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] /Domain [2 6] "
        "/Extend [true true] /Function << /FunctionType 3 /Domain [0 10] "
        "/Functions [<< /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [0 1 0] /N 1 >> "
        "<< /FunctionType 2 /Domain [0 1] /C0 [0 1 0] /C1 [0 0 1] /N 1 >>] "
        "/Bounds [4] /Encode [0 1 0 1] >> >>";
    pdf_con_objetos(&b4, "0 0 100 100", "/Shading << /S 5 0 R >>", "/S sh", &sh_st, 1);
    Lienzo *lz4 = renderizar_pdf(&b4, 100, 100);
    free(b4.p);
    COMPROBAR(lz4 != NULL, "e_tramo type3: lienzo");
    if (lz4) {
        const uint8_t *px = lienzo_datos_const(lz4);
        const uint8_t *mid = px + ((size_t)50 * 100 + 50) * 4;  // t=0.5 -> u=4 -> verde
        COMPROBAR(mid[1] > 240 && mid[0] < 15 && mid[2] < 15,
                  "e_tramo type3: u=4 verde (%d %d %d)", mid[0], mid[1], mid[2]);
        lienzo_libre(lz4);
    }
}

static void prueba_fondo_inglete_smask_knockout(void) {
    // fondo_patron: /Background visible en PatternType 2, ignorado en `sh`.
    Buf bf = {0};
    const char *extras_f[2] = {
        "<< /Type /Pattern /PatternType 2 /Shading 6 0 R >>",
        ("<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 20 0] /Background [0.8 0.5 0.1] "
         "/Function << /FunctionType 2 /Domain [0 1] /C0 [0 1 0] /C1 [0 1 0] /N 1 >> >>"),
    };
    const char *cont_f =
        "0 0 1 rg 0 0 100 100 re f /Pattern cs /P scn 0 0 100 100 re f";
    pdf_con_objetos(&bf, "0 0 100 100", "/Pattern << /P 5 0 R >>", cont_f, extras_f, 2);
    Lienzo *lzf = renderizar_pdf(&bf, 100, 100);
    free(bf.p);
    COMPROBAR(lzf != NULL, "fondo_patron: lienzo");
    if (lzf) {
        const uint8_t *px = lienzo_datos_const(lzf);
        const uint8_t *banda = px + ((size_t)50 * 100 + 10) * 4;
        const uint8_t *fuera = px + ((size_t)50 * 100 + 60) * 4;
        COMPROBAR(banda[1] > 240 && banda[0] < 10, "fondo_patron: banda verde (%d %d %d)",
                  banda[0], banda[1], banda[2]);
        COMPROBAR(abs((int)fuera[0] - 204) <= 2 && abs((int)fuera[1] - 128) <= 2 &&
                      abs((int)fuera[2] - 26) <= 2,
                  "fondo_patron: /Background naranja (%d %d %d)",
                  fuera[0], fuera[1], fuera[2]);
        lienzo_libre(lzf);
    }

    // inglete_largo: punta de inglete largo M=600 llena el centro; M=150 bisela fuera.
    Buf bi = {0};
    const char *cont_i =
        "0.9 0.9 0.3 rg 0 0 200 200 re f "
        "160 w 0 j 0 J 600 M 0.6 0.1 0.5 RG -2060 106.6667 m -60 100 l -2060 93.3333 l S "
        "150 M 0.1 0.5 0.9 RG -2060 106.6667 m -60 100 l -2060 93.3333 l S";
    pdf_con_objetos(&bi, "0 0 200 200", "", cont_i, NULL, 0);
    Lienzo *lzi = renderizar_pdf(&bi, 200, 200);
    free(bi.p);
    COMPROBAR(lzi != NULL, "inglete_largo: lienzo");
    if (lzi) {
        const uint8_t *px = lienzo_datos_const(lzi);
        const uint8_t *c = px + ((size_t)100 * 200 + 100) * 4;
        COMPROBAR(abs((int)c[0] - 153) <= 3 && abs((int)c[1] - 26) <= 3 &&
                      abs((int)c[2] - 128) <= 3,
                  "inglete_largo: centro morado (%d %d %d)", c[0], c[1], c[2]);
        lienzo_libre(lzi);
    }

    // smask_bc: /BC [1] deja la mitad derecha visible y la izquierda oculta (negro).
    Buf bbc = {0};
    const char *extras_bc[2] = {
        "<< /Type /ExtGState /SMask << /S /Luminosity /G 6 0 R /BC [1] >> >>",
        ("<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
         "/Group << /S /Transparency /CS /DeviceGray >> /Resources << >> /Length 19 >>\n"
         "stream\n0 g 0 0 50 100 re f\nendstream"),
    };
    const char *cont_bc = "0 0 1 rg 0 0 100 100 re f /GS gs 1 0 0 rg 0 0 100 100 re f";
    pdf_con_objetos(&bbc, "0 0 100 100", "/ExtGState << /GS 5 0 R >>",
                    cont_bc, extras_bc, 2);
    Lienzo *lzbc = renderizar_pdf(&bbc, 100, 100);
    free(bbc.p);
    COMPROBAR(lzbc != NULL, "smask_bc: lienzo");
    if (lzbc) {
        const uint8_t *px = lienzo_datos_const(lzbc);
        const uint8_t *izq = px + ((size_t)50 * 100 + 25) * 4;
        const uint8_t *der = px + ((size_t)50 * 100 + 75) * 4;
        COMPROBAR(izq[2] > 240 && izq[0] < 10, "smask_bc: izq azul (%d %d %d)",
                  izq[0], izq[1], izq[2]);
        COMPROBAR(der[0] > 240 && der[2] < 10, "smask_bc: der rojo (%d %d %d)",
                  der[0], der[1], der[2]);
        lienzo_libre(lzbc);
    }

    // smask_tr: gris 0.3 invertido por /TR (1 - x) -> mascara ~0.7.
    Buf btr = {0};
    const char *extras_tr[3] = {
        "<< /Type /ExtGState /SMask << /S /Luminosity /G 6 0 R /TR 7 0 R >> >>",
        ("<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
         "/Group << /S /Transparency /CS /DeviceGray >> /Resources << >> /Length 22 >>\n"
         "stream\n0.3 g 0 0 100 100 re f\nendstream"),
        "<< /FunctionType 2 /Domain [0 1] /C0 [1] /C1 [0] /N 1 >>",
    };
    const char *cont_tr = "0 0 1 rg 0 0 100 100 re f /GS gs 1 0 0 rg 0 0 100 100 re f";
    pdf_con_objetos(&btr, "0 0 100 100", "/ExtGState << /GS 5 0 R >>",
                    cont_tr, extras_tr, 3);
    Lienzo *lztr = renderizar_pdf(&btr, 100, 100);
    free(btr.p);
    COMPROBAR(lztr != NULL, "smask_tr: lienzo");
    if (lztr) {
        const uint8_t *px = lienzo_datos_const(lztr);
        const uint8_t *c = px + ((size_t)50 * 100 + 50) * 4;
        // 0.7 * (255, 0, 0) + 0.3 * (0, 0, 255) = (178, 0, 77)
        COMPROBAR(abs((int)c[0] - 178) <= 4 && abs((int)c[2] - 77) <= 4,
                  "smask_tr: mezcla 0.7 (%d %d %d)", c[0], c[1], c[2]);
        lienzo_libre(lztr);
    }

    // grupo_knockout aislado (/I true /K true) y gancho dispositivo_siguiente_grupo_knockout.
    Buf bko = {0};
    const char *extras_ko[1] = {
        ("<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
         "/Group << /S /Transparency /I true /K true >> "
         "/Resources << /ExtGState << /A << /ca 0.5 >> >> >> /Length 57 >>\n"
         "stream\n/A gs 1 1 0 rg 0 0 100 100 re f 0 1 0 rg 0 0 100 100 re f\nendstream"),
    };
    const char *cont_ko = "0 0 1 rg 0 0 100 100 re f q /Fm Do Q";
    pdf_con_objetos(&bko, "0 0 100 100", "/XObject << /Fm 5 0 R >>",
                    cont_ko, extras_ko, 1);
    Lienzo *lzko = renderizar_pdf(&bko, 100, 100);
    free(bko.p);
    COMPROBAR(lzko != NULL, "grupo_knockout: lienzo");
    if (lzko) {
        const uint8_t *px = lienzo_datos_const(lzko);
        const uint8_t *c = px + ((size_t)50 * 100 + 50) * 4;
        // 0.5 * (0, 255, 0) + 0.5 * (0, 0, 255) = (0, 128, 128)
        COMPROBAR(c[0] <= 2 && abs((int)c[1] - 128) <= 3 && abs((int)c[2] - 128) <= 3,
                  "grupo_knockout: 0.5 verde + 0.5 azul (%d %d %d)", c[0], c[1], c[2]);
        lienzo_libre(lzko);
    }

    // Gancho directo dispositivo_siguiente_grupo_knockout (para Wave 1 contenido.c).
    Lienzo *lzh = lienzo_nuevo(10, 10);
    Dispositivo *dh = lzh ? dispositivo_nuevo(lzh, NULL) : NULL;
    if (lzh && dh) {
        Segmento rs[5] = {
            {SEG_MOVER, {0, 0}, {0, 0}, {0, 0}},
            {SEG_LINEA, {10, 0}, {10, 0}, {10, 0}},
            {SEG_LINEA, {10, 10}, {10, 10}, {10, 10}},
            {SEG_LINEA, {0, 10}, {0, 10}, {0, 10}},
            {SEG_CERRAR, {0, 0}, {0, 0}, {0, 0}},
        };
        RutaContenido rr = {rs, 5, 5, {0, 0, 10, 10}};
        dh->rellenar(dh, &rr, REGLA_NO_CERO, (Color){0, 0, 1, 1}, 1.0, NULL);
        dispositivo_siguiente_grupo_knockout((DispositivoAnacleto *)dh, 1);
        Grupo gr = {0};
        gr.aislado = 1;
        gr.fusion = "Normal";
        gr.alfa = 1.0;
        gr.caja = (Rect){0, 0, 10, 10};
        dh->grupo_inicio(dh, &gr);
        dh->rellenar(dh, &rr, REGLA_NO_CERO, (Color){1, 1, 0, 1}, 0.5, NULL);
        dh->rellenar(dh, &rr, REGLA_NO_CERO, (Color){0, 1, 0, 1}, 0.5, NULL);
        dh->grupo_fin(dh);
        const uint8_t *px = lienzo_datos_const(lzh) + ((size_t)5 * 10 + 5) * 4;
        COMPROBAR(px[0] <= 2 && abs((int)px[1] - 128) <= 3 && abs((int)px[2] - 128) <= 3,
                  "hook knockout: (%d %d %d)", px[0], px[1], px[2]);
    }
    if (dh) dispositivo_libre(dh);
    if (lzh) lienzo_libre(lzh);
}

static void prueba_wt25b_regresiones(void) {
    // 1. Tr 1 usa color_trazo y grosor_trazo (no color de relleno).
    {
        Buf b = {0};
        const char *cont =
            "1 0 0 rg 0 1 0 RG 2 w 1 j "
            "BT /F1 40 Tf 1 Tr 10 30 Td (A) Tj ET";
        const char *extras[] = {"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"};
        pdf_con_objetos(&b, "0 0 80 80", "/Font << /F1 5 0 R >>", cont, extras, 1);
        Lienzo *lz = renderizar_pdf(&b, 80, 80);
        free(b.p);
        COMPROBAR(lz != NULL, "wt25b tr1: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            int verdes = 0, rojos = 0;
            for (int i = 0; i < 80 * 80; i++) {
                if (px[i * 4 + 1] > 180 && px[i * 4 + 0] < 80) verdes++;
                if (px[i * 4 + 0] > 180 && px[i * 4 + 1] < 80) rojos++;
            }
            COMPROBAR(verdes > 20 && rojos == 0, "wt25b tr1: v=%d r=%d", verdes, rojos);
            lienzo_libre(lz);
        }
    }

    // 2. Form con /Group /I true que hereda color: no reutiliza textura de otro color.
    {
        Buf b = {0};
        const char *f_body = "0 0 30 30 re f";
        char f_obj[256];
        snprintf(f_obj, sizeof f_obj,
                 "<< /Type /XObject /Subtype /Form /BBox [0 0 30 30] "
                 "/Group << /S /Transparency /CS /DeviceRGB /I true >> "
                 "/Length %zu >>\nstream\n%s\nendstream",
                 strlen(f_body), f_body);
        const char *extras[] = {f_obj};
        const char *cont =
            "q 1 0 0 rg 1 0 0 1 5 5 cm /Fm Do Q "
            "q 0 0 1 rg 1 0 0 1 45 5 cm /Fm Do Q";
        pdf_con_objetos(&b, "0 0 80 40", "/XObject << /Fm 5 0 R >>", cont, extras, 1);
        Lienzo *lz = renderizar_pdf(&b, 80, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "wt25b heredado: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            const uint8_t *p1 = px + ((size_t)20 * 80 + 20) * 4;
            const uint8_t *p2 = px + ((size_t)20 * 80 + 60) * 4;
            COMPROBAR(p1[0] > 240 && p1[2] < 10, "wt25b heredado rojo: %d %d %d", p1[0], p1[1], p1[2]);
            COMPROBAR(p2[2] > 240 && p2[0] < 10, "wt25b heredado azul: %d %d %d", p2[0], p2[1], p2[2]);
            lienzo_libre(lz);
        }
    }

    // 3. Rectángulo rotado dentro de Form /I true sin_rotar no infla a su BBox.
    {
        Buf b = {0};
        const char *f_body = "-20 -20 40 40 re f";
        char f_obj[256];
        snprintf(f_obj, sizeof f_obj,
                 "<< /Type /XObject /Subtype /Form /BBox [-30 -30 30 30] "
                 "/Group << /S /Transparency /CS /DeviceRGB /I true >> "
                 "/Length %zu >>\nstream\n%s\nendstream",
                 strlen(f_body), f_body);
        const char *extras[] = {f_obj};
        const char *cont = "q 1 0 0 rg 0.7071 0.7071 -0.7071 0.7071 50 50 cm /Fm Do Q";
        pdf_con_objetos(&b, "0 0 100 100", "/XObject << /Fm 5 0 R >>", cont, extras, 1);
        Lienzo *lz = renderizar_pdf(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "wt25b sin_rotar: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            int rojos = 0;
            for (int i = 0; i < 100 * 100; i++)
                if (px[i * 4 + 0] > 200 && px[i * 4 + 3] > 200) rojos++;
            // Área real = 40*40 = 1600 px (no la BBox rotada ~3200 px).
            COMPROBAR(rojos >= 1500 && rojos <= 1700, "wt25b sin_rotar area=%d", rojos);
            lienzo_libre(lz);
        }
    }
}

static void prueba_wt2_060(void) {
    // 1. grupo_fin con sucio_grupo vacío y pequeño sobre lienzo grande.
    {
        Buf b = {0};
        const char *f_vacio = " ";
        const char *f_chico = "1 0 0 rg 10 10 10 10 re f";
        char obj5[256], obj6[256];
        snprintf(obj5, sizeof obj5,
                 "<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                 "/Group << /S /Transparency /CS /DeviceRGB /I true >> "
                 "/Length %zu >>\nstream\n%s\nendstream",
                 strlen(f_vacio), f_vacio);
        snprintf(obj6, sizeof obj6,
                 "<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                 "/Group << /S /Transparency /CS /DeviceRGB /I true >> "
                 "/Length %zu >>\nstream\n%s\nendstream",
                 strlen(f_chico), f_chico);
        const char *extras[] = {obj5, obj6};
        const char *cont = "0 0 1 rg 0 0 100 100 re f /Fv Do /Fc Do";
        pdf_con_objetos(&b, "0 0 100 100",
                        "/XObject << /Fv 5 0 R /Fc 6 0 R >>", cont, extras, 2);
        Lienzo *lz = renderizar_pdf(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 grupo_fin sucio: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            // (15, 85) en píxeles (y invertida): dentro de [10,20]x[10,20] -> rojo
            const uint8_t *pin = px + ((size_t)85 * 100 + 15) * 4;
            // (75, 25): fuera del sucio_grupo -> azul intacto
            const uint8_t *pout = px + ((size_t)25 * 100 + 75) * 4;
            COMPROBAR(pin[0] > 240 && pin[2] < 10,
                      "wt2 grupo_fin sucio dentro: %d %d %d", pin[0], pin[1], pin[2]);
            COMPROBAR(pout[2] > 240 && pout[0] < 10,
                      "wt2 grupo_fin sucio fuera: %d %d %d", pout[0], pout[1], pout[2]);
            lienzo_libre(lz);
        }
    }

    // 2. Guardia de ciclos en Form XObject y Patrón recursivo (no cuelga).
    {
        Buf b = {0};
        const char *f_cyc = "1 0 0 rg 10 10 20 20 re f /Fm Do";
        const char *p_cyc = "/Pattern cs /P0 scn 0 0 10 10 re f";
        char obj5[384], obj6[384];
        snprintf(obj5, sizeof obj5,
                 "<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                 "/Group << /S /Transparency /I true >> "
                 "/Resources << /XObject << /Fm 5 0 R >> >> "
                 "/Length %zu >>\nstream\n%s\nendstream",
                 strlen(f_cyc), f_cyc);
        snprintf(obj6, sizeof obj6,
                 "<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 "
                 "/BBox [0 0 10 10] /XStep 10 /YStep 10 "
                 "/Resources << /Pattern << /P0 6 0 R >> >> "
                 "/Length %zu >>\nstream\n%s\nendstream",
                 strlen(p_cyc), p_cyc);
        const char *extras[] = {obj5, obj6};
        const char *cont = "/Fm Do /Pattern cs /P0 scn 0 0 50 50 re f";
        pdf_con_objetos(&b, "0 0 100 100",
                        "/XObject << /Fm 5 0 R >> /Pattern << /P0 6 0 R >>",
                        cont, extras, 2);
        Lienzo *lz = renderizar_pdf(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 ciclo: termina sin colgarse");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            const uint8_t *p = px + ((size_t)80 * 100 + 20) * 4;
            COMPROBAR(p[0] > 240 && p[3] > 240, "wt2 ciclo: p=%d %d %d %d",
                      p[0], p[1], p[2], p[3]);
            lienzo_libre(lz);
        }
    }

    // 3. Trazo con patrón de mosaico PatternType 1 (scorecard_reduced).
    {
        Buf b = {0};
        const char *pat_s = "1 0 0 rg 0 0 10 10 re f";
        char obj5[384];
        snprintf(obj5, sizeof obj5,
                 "<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 "
                 "/BBox [0 0 10 10] /XStep 10 /YStep 10 /Resources << >> "
                 "/Length %zu >>\nstream\n%s\nendstream",
                 strlen(pat_s), pat_s);
        const char *extras[] = {obj5};
        const char *cont = "/Pattern CS /P0 SCN 12 w 10 50 m 90 50 l S";
        pdf_con_objetos(&b, "0 0 100 100", "/Pattern << /P0 5 0 R >>",
                        cont, extras, 1);
        Lienzo *lz = renderizar_pdf(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 trazar_patron tiling: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            const uint8_t *pon = px + ((size_t)50 * 100 + 50) * 4;
            const uint8_t *poff = px + ((size_t)10 * 100 + 50) * 4;
            COMPROBAR(pon[0] > 230 && pon[3] > 230,
                      "wt2 trazar_patron tiling en linea: %d %d %d %d",
                      pon[0], pon[1], pon[2], pon[3]);
            COMPROBAR(poff[3] == 0,
                      "wt2 trazar_patron tiling fuera: a=%d", poff[3]);
            lienzo_libre(lz);
        }
    }

    // 4. Micro-guion con recorte arbitrario W* con agujero (guiones).
    {
        Buf b = {0};
        const char *cont =
            "q 0 0 100 100 re 30 30 40 40 re W* n "
            "0 0 1 RG 20 w [0.1 0.1] 0 d 0 50 m 100 50 l S Q";
        pdf_con_objetos(&b, "0 0 100 100", "", cont, NULL, 0);
        Lienzo *lz = renderizar_pdf(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 guion hueco: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            const uint8_t *pfuera = px + ((size_t)50 * 100 + 15) * 4;
            const uint8_t *phueco = px + ((size_t)50 * 100 + 50) * 4;
            COMPROBAR(pfuera[2] > 100 && pfuera[3] > 100,
                      "wt2 guion fuera del hueco: %d %d %d %d",
                      pfuera[0], pfuera[1], pfuera[2], pfuera[3]);
            COMPROBAR(phueco[3] == 0,
                      "wt2 guion dentro del hueco vacio: a=%d", phueco[3]);
            lienzo_libre(lz);
        }
    }

    // 5. PatDag con círculo (4 Bézier), triángulo (3 vértices) y trazo S (babel).
    {
        Buf b = {0};
        const char *pat_s =
            "1 1 1 rg 0 0 100 100 re f "
            "0 0 1 rg 60 80 m 60 85.5228 55.5228 90 50 90 c "
            "44.4772 90 40 85.5228 40 80 c "
            "40 74.4772 44.4772 70 50 70 c "
            "55.5228 70 60 74.4772 60 80 c h f "
            "0 1 0 rg 10 10 m 50 10 l 30 50 l f "
            "1 0 0 RG 4 w 2 2 96 96 re S";
        char obj5[640];
        snprintf(obj5, sizeof obj5,
                 "<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 "
                 "/BBox [0 0 100 100] /XStep 100 /YStep 100 /Resources << >> "
                 "/Length %zu >>\nstream\n%s\nendstream",
                 strlen(pat_s), pat_s);
        const char *extras[] = {obj5};
        const char *cont = "/Pattern cs /P0 scn 0 0 100 100 re f";
        pdf_con_objetos(&b, "0 0 100 100", "/Pattern << /P0 5 0 R >>",
                        cont, extras, 1);
        Lienzo *lz = renderizar_pdf(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 babel PatDag: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            // Centro del círculo (50, 80) -> y_px = 100 - 80 = 20 -> azul
            const uint8_t *pc = px + ((size_t)20 * 100 + 50) * 4;
            // Centro del triángulo (30, 20) -> y_px = 100 - 20 = 80 -> verde
            const uint8_t *pt = px + ((size_t)80 * 100 + 30) * 4;
            // Borde izquierdo (2, 50) -> y_px = 50, x = 2 -> rojo
            const uint8_t *pb = px + ((size_t)50 * 100 + 2) * 4;
            COMPROBAR(pc[2] > 230 && pc[0] < 20,
                      "wt2 babel circulo azul: %d %d %d", pc[0], pc[1], pc[2]);
            COMPROBAR(pt[1] > 230 && pt[0] < 20,
                      "wt2 babel triangulo verde: %d %d %d", pt[0], pt[1], pt[2]);
            COMPROBAR(pb[0] > 230 && pb[2] < 20,
                      "wt2 babel marco rojo: %d %d %d", pb[0], pb[1], pb[2]);
            lienzo_libre(lz);
        }
    }

    // 6. Recorte W* de 5 segmentos cerrado con SEG_LINEA (issue16500).
    {
        Buf b = {0};
        const char *cont =
            "q 10 90 m 90 90 l 90 10 l 10 10 l 10 90 l W* n "
            "0 1 0 rg 0 0 100 100 re f Q";
        pdf_con_objetos(&b, "0 0 100 100", "", cont, NULL, 0);
        Lienzo *lz = renderizar_pdf(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 W* 5seg: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            const uint8_t *pin = px + ((size_t)50 * 100 + 50) * 4;
            const uint8_t *pout = px + ((size_t)2 * 100 + 2) * 4;
            COMPROBAR(pin[1] > 240 && pin[3] > 240,
                      "wt2 W* 5seg dentro: %d %d %d %d", pin[0], pin[1], pin[2], pin[3]);
            COMPROBAR(pout[3] == 0, "wt2 W* 5seg fuera: a=%d", pout[3]);
            lienzo_libre(lz);
        }
    }

    // 7. Standard 14 AFM + negrita/cursiva sintética + caché de glifos.
    {
        Buf b = {0};
        const char *cont =
            "0 0 0 rg BT /F1 24 Tf 5 60 Td (Hello Hello) Tj ET "
            "BT /F2 24 Tf 5 20 Td (World World) Tj ET";
        const char *extras[] = {
            "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica-Bold >>",
            "<< /Type /Font /Subtype /Type1 /BaseFont /Times-BoldItalic >>",
        };
        pdf_con_objetos(&b, "0 0 160 100",
                        "/Font << /F1 5 0 R /F2 6 0 R >>", cont, extras, 2);
        Lienzo *lz = renderizar_pdf(&b, 160, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 std14/cache: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            int pintados = 0;
            for (int i = 0; i < 160 * 100; i++)
                if (px[i * 4 + 3] > 32) pintados++;
            COMPROBAR(pintados > 100, "wt2 std14/cache pixeles=%d", pintados);
            lienzo_libre(lz);
        }
    }
    // 5. ImageMask rellenado con PatternType 2 (sombreado axial): solo pinta bits 0.
    {
        Buf b = {0};
        const char *cont =
            "/Pattern cs /P1 scn q 80 0 0 80 10 10 cm /IM1 Do Q";
        const char *extras[3] = {
            "<< /Type /Pattern /PatternType 2 /Shading 6 0 R >>",
            ("<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] "
             "/Extend [true true] /Function << /FunctionType 2 /Domain [0 1] "
             "/C0 [1 0 0] /C1 [0 0 1] /N 1 >> >>"),
            ("<< /Type /XObject /Subtype /Image /Width 2 /Height 1 "
             "/BitsPerComponent 1 /ImageMask true /Length 1 >>\nstream\n\x40\nendstream"),
        };
        pdf_con_objetos(&b, "0 0 100 100",
                        "/Pattern << /P1 5 0 R >> /XObject << /IM1 7 0 R >>",
                        cont, extras, 3);
        Lienzo *lz = renderizar_pdf(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "imagemask patron: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            // Mitad izquierda (bit 0 = pinta): rojo-azulado del gradiente.
            const uint8_t *izq = px + (50 * 100 + 25) * 4;
            // Mitad derecha (bit 1 = oculta): transparente (sin pintar).
            const uint8_t *der = px + (50 * 100 + 75) * 4;
            COMPROBAR(izq[3] > 200 && izq[0] > izq[2],
                      "imagemask patron izq rgba=(%u,%u,%u,%u)",
                      izq[0], izq[1], izq[2], izq[3]);
            COMPROBAR(der[3] < 20, "imagemask patron der a=%u", der[3]);
            lienzo_libre(lz);
        }
    }
}

static void prueba_v070_grupos_y_guion(void) {
    // 1. knockout_anidado (/I false dentro de /I false /K true), con /ca 0.5 y /BM /Multiply.
    {
        Buf b = {0};
        const char *fA = "0.2353 0.6667 0.8235 rg 0 0 100 100 re f /B Do";
        const char *fB = "/H gs 0.6667 0.3529 0.9020 rg 0 0 100 100 re f";
        const char *fM = "0.2353 0.6667 0.8235 rg 100 0 100 100 re f /BM Do";
        const char *fBM = "/HM gs 0.6667 0.3529 0.9020 rg 100 0 100 100 re f";
        char o5[320], o6[256], o7[320], o8[256];
        snprintf(o5, sizeof o5,
                 "<< /Type /XObject /Subtype /Form /BBox [0 0 200 100] "
                 "/Group << /S /Transparency /K true >> "
                 "/Resources << /XObject << /B 6 0 R >> >> /Length %zu >>\nstream\n%s\nendstream",
                 strlen(fA), fA);
        snprintf(o6, sizeof o6,
                 "<< /Type /XObject /Subtype /Form /BBox [0 0 200 100] "
                 "/Group << /S /Transparency >> "
                 "/Resources << /ExtGState << /H << /ca 0.5 >> >> >> /Length %zu >>\nstream\n%s\nendstream",
                 strlen(fB), fB);
        snprintf(o7, sizeof o7,
                 "<< /Type /XObject /Subtype /Form /BBox [0 0 200 100] "
                 "/Group << /S /Transparency /K true >> "
                 "/Resources << /XObject << /BM 8 0 R >> >> /Length %zu >>\nstream\n%s\nendstream",
                 strlen(fM), fM);
        snprintf(o8, sizeof o8,
                 "<< /Type /XObject /Subtype /Form /BBox [0 0 200 100] "
                 "/Group << /S /Transparency >> "
                 "/Resources << /ExtGState << /HM << /BM /Multiply >> >> >> /Length %zu >>\nstream\n%s\nendstream",
                 strlen(fBM), fBM);
        const char *extras[] = {o5, o6, o7, o8};
        const char *cont = "0.9412 0.7843 0.4314 rg 0 0 200 100 re f /A Do /M Do";
        pdf_con_objetos(&b, "0 0 200 100", "/XObject << /A 5 0 R /M 7 0 R >>",
                        cont, extras, 4);
        Lienzo *lz = renderizar_pdf(&b, 200, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "knockout_anidado: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            // Izq: 0.5 * (240,200,110) + 0.5 * (170,90,230) = (205,145,170).
            const uint8_t *izq = px + (50 * 200 + 50) * 4;
            // Der: Multiply((240,200,110), (170,90,230)) = (160,71,99).
            const uint8_t *der = px + (50 * 200 + 150) * 4;
            COMPROBAR(abs((int)izq[0] - 205) <= 4 && abs((int)izq[1] - 145) <= 4 &&
                          abs((int)izq[2] - 170) <= 4,
                      "knockout_anidado izq=(%u,%u,%u) esp (205,145,170)",
                      izq[0], izq[1], izq[2]);
            COMPROBAR(abs((int)der[0] - 160) <= 4 && abs((int)der[1] - 71) <= 4 &&
                          abs((int)der[2] - 99) <= 4,
                      "knockout_anidado der=(%u,%u,%u) esp (160,71,99)",
                      der[0], der[1], der[2]);
            lienzo_libre(lz);
        }
    }

    // 2. copias clase 2: 8 grupos /I false con /BM /Multiply /ca 0.98 sobre papel claro.
    {
        Buf b = {0};
        const char *leaf = "0.2 0.4 0.8 rg 0 0 100 100 re f";
        char objs[9][280];
        snprintf(objs[0], sizeof objs[0],
                 "<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                 "/Length %zu >>\nstream\n%s\nendstream",
                 strlen(leaf), leaf);
        for (int k = 1; k <= 8; k++) {
            char body[64];
            snprintf(body, sizeof body, "/G gs /F Do");
            snprintf(objs[k], sizeof objs[k],
                     "<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                     "/Group << /S /Transparency /I false >> "
                     "/Resources << /ExtGState << /G << /BM /Multiply /ca 0.98 >> >> "
                     "/XObject << /F %d 0 R >> >> /Length %zu >>\nstream\n%s\nendstream",
                     4 + k, strlen(body), body);
        }
        const char *extras[9];
        for (int k = 0; k < 9; k++) extras[k] = objs[k];
        const char *cont =
            "0.85 0.9 0.8 rg 0 0 100 100 re f /GM gs /Top Do";
        pdf_con_objetos(&b, "0 0 100 100",
                        "/ExtGState << /GM << /BM /Multiply >> >> "
                        "/XObject << /Top 13 0 R >>",
                        cont, extras, 9);
        Lienzo *lz = renderizar_pdf(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "copias clase 2: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz) + (50 * 100 + 50) * 4;
            // papel=0.85^9*0.2 = 0.046 -> R mucho menor que 0.85*0.2*255 = 43.
            // (con a=0.98^8=0.851, R ≈ 0.149*0.85 + 0.851*0.046 ≈ 0.166 -> ~42,
            //  pero B: papel=0.8^9*0.8=0.107 -> ~53 vs sin retirada ~163).
            COMPROBAR(px[2] < 100 && px[1] < 130,
                      "copias clase 2 rgba=(%u,%u,%u,%u)", px[0], px[1], px[2], px[3]);
            lienzo_libre(lz);
        }
    }

    // 3. Guion micro de longitud impar ([0.1 0.05 0.05] -> duty 0.5, no 0.75).
    {
        Buf b = {0};
        const char *cont =
            "1 1 1 rg 0 0 100 100 re f 0 0 0 RG 2 w [0.1 0.05 0.05] 0 d "
            "0 50 m 100 50 l S";
        pdf_con_objetos(&b, "0 0 100 100", "", cont, NULL, 0);
        Lienzo *lz = renderizar_pdf(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "guion micro impar: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz) + (50 * 100 + 50) * 4;
            // duty=0.5 sobre blanco -> gris ~128 (si usara 0.75 sería ~64).
            COMPROBAR(abs((int)px[0] - 128) <= 8, "guion impar r=%u esp ~128", px[0]);
            lienzo_libre(lz);
        }
    }

    // 4. /Differences con nombre desconocido cae al código base en vez de desaparecer.
    {
        Buf b = {0};
        const char *f5 =
            "<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica "
            "/Encoding << /Type /Encoding /BaseEncoding /WinAnsiEncoding "
            "/Differences [65 /NombreInexistenteV070] >> >>";
        const char *extras[] = {f5};
        const char *cont = "0 0 0 rg BT /F1 48 Tf 10 20 Td (A) Tj ET";
        pdf_con_objetos(&b, "0 0 100 100", "/Font << /F1 5 0 R >>", cont, extras, 1);
        Lienzo *lz = renderizar_pdf(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "differences fallback: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz);
            int pintados = 0;
            for (int i = 0; i < 100 * 100; i++)
                if (px[i * 4 + 3] > 32) pintados++;
            COMPROBAR(pintados > 50, "differences fallback pintados=%d", pintados);
            lienzo_libre(lz);
        }
    }
}

static void prueba_cache_textura_multipagina(void) {
    // Form 100x100 compartido entre 3 páginas (sin_rotar=0 por ser >64 eje-alineado):
    //   p1 y p2 con la misma CTM deben reutilizar la textura cacheada;
    //   p3 con giro de 180° NO debe reutilizarla (mitades roja/azul invertidas).
    Buf b = {0};
    size_t off[10] = {0};
    static const char c12[] = "q 1 0 0 1 0 0 cm /Fr Do Q";
    static const char c3[] = "q -1 0 0 -1 100 100 cm /Fr Do Q";
    static const char form[] =
        "1 0 0 rg 0 0 50 100 re f 0 0 1 rg 50 0 50 100 re f";
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R] /Count 3 >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                "/Resources << /XObject << /Fr 9 0 R >> >> /Contents 6 0 R >>\nendobj\n");
    off[4] = b.n;
    b_texto(&b, "4 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                "/Resources << /XObject << /Fr 9 0 R >> >> /Contents 7 0 R >>\nendobj\n");
    off[5] = b.n;
    b_texto(&b, "5 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                "/Resources << /XObject << /Fr 9 0 R >> >> /Contents 8 0 R >>\nendobj\n");
    off[6] = b.n;
    b_printf(&b, "6 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             sizeof c12 - 1, c12);
    off[7] = b.n;
    b_printf(&b, "7 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             sizeof c12 - 1, c12);
    off[8] = b.n;
    b_printf(&b, "8 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             sizeof c3 - 1, c3);
    off[9] = b.n;
    b_printf(&b, "9 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 100 100] "
                 "/Group << /S /Transparency /I true >> /Resources << >> "
                 "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             sizeof form - 1, form);
    size_t inicio = b.n;
    b_texto(&b, "xref\n0 10\n0000000000 65535 f \n");
    for (int i = 1; i <= 9; i++) b_printf(&b, "%010zu 00000 n \n", off[i]);
    b_printf(&b, "trailer\n<< /Size 10 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", inicio);

    char ruta[4096];
    int listo = escribe_temporal(&b, ruta, sizeof ruta);
    free(b.p);
    COMPROBAR(listo == 0, "cache_multipag: temporal");
    if (listo != 0) return;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    COMPROBAR(e == A_OK && doc != NULL, "cache_multipag: abrir pdf");
    if (!doc) return;
    Lienzo *lz[3] = {lienzo_nuevo(100, 100), lienzo_nuevo(100, 100), lienzo_nuevo(100, 100)};
    Dispositivo *disp = lz[0] ? dispositivo_nuevo(lz[0], NULL) : NULL;
    if (lz[0] && lz[1] && lz[2] && disp) {
        dispositivo_documento(disp, doc);
        unsigned long reu[3] = {0, 0, 0};
        for (int p = 0; p < 3; p++) {
            if (p > 0) dispositivo_reiniciar(disp, lz[p]);
            dispositivo_matriz(disp, (Matriz){1, 0, 0, -1, 0, 100});
            PdfPagina *pag = pdf_pagina(doc, p + 1);
            COMPROBAR(pag != NULL, "cache_multipag: abrir pag %d", p + 1);
            if (pag) {
                e = contenido_ejecutar(doc, pag, disp, disp);
                dispositivo_reiniciar(disp, NULL);
                COMPROBAR(e == A_OK, "cache_multipag: ejecutar pag %d", p + 1);
                pdf_pagina_libre(pag);
            }
            reu[p] = dispositivo_texturas_reutilizadas(disp);
        }
        COMPROBAR(reu[0] == 0 && reu[1] == 1 && reu[2] == 1,
                  "cache_multipag: reuso=(%lu,%lu,%lu) esp=(0,1,1)",
                  reu[0], reu[1], reu[2]);
        const uint8_t *p2l = lienzo_datos_const(lz[1]) + (50 * 100 + 25) * 4;
        const uint8_t *p2r = lienzo_datos_const(lz[1]) + (50 * 100 + 75) * 4;
        const uint8_t *p3l = lienzo_datos_const(lz[2]) + (50 * 100 + 25) * 4;
        const uint8_t *p3r = lienzo_datos_const(lz[2]) + (50 * 100 + 75) * 4;
        COMPROBAR(p2l[0] > 240 && p2l[2] < 10 && p2r[2] > 240 && p2r[0] < 10,
                  "cache_multipag: p2 colores izq=(%u,%u,%u) der=(%u,%u,%u)",
                  p2l[0], p2l[1], p2l[2], p2r[0], p2r[1], p2r[2]);
        COMPROBAR(p3l[2] > 240 && p3l[0] < 10 && p3r[0] > 240 && p3r[2] < 10,
                  "cache_multipag: p3 rot180 izq=(%u,%u,%u) der=(%u,%u,%u)",
                  p3l[0], p3l[1], p3l[2], p3r[0], p3r[1], p3r[2]);
    }
    if (disp) dispositivo_libre(disp);
    for (int p = 0; p < 3; p++) if (lz[p]) lienzo_libre(lz[p]);
    pdf_cerrar(doc);
}

static void prueba_pool_no_aislado_limpio_v070(void) {
    Lienzo *lz = lienzo_nuevo(40, 40);
    Dispositivo *d = lz ? dispositivo_nuevo(lz, NULL) : NULL;
    COMPROBAR(lz != NULL && d != NULL, "pool_b0: crear lienzo y dispositivo");
    if (lz && d) {
        Segmento rf[5] = {
            {SEG_MOVER, {0, 0}, {0, 0}, {0, 0}},
            {SEG_LINEA, {40, 0}, {40, 0}, {40, 0}},
            {SEG_LINEA, {40, 40}, {40, 40}, {40, 40}},
            {SEG_LINEA, {0, 40}, {0, 40}, {0, 40}},
            {SEG_CERRAR, {0, 0}, {0, 0}, {0, 0}},
        };
        Segmento rb[5] = {
            {SEG_MOVER, {0, 0}, {0, 0}, {0, 0}},
            {SEG_LINEA, {5, 0}, {5, 0}, {5, 0}},
            {SEG_LINEA, {5, 5}, {5, 5}, {5, 5}},
            {SEG_LINEA, {0, 5}, {0, 5}, {0, 5}},
            {SEG_CERRAR, {0, 0}, {0, 0}, {0, 0}},
        };
        Segmento rg[5] = {
            {SEG_MOVER, {30, 30}, {0, 0}, {0, 0}},
            {SEG_LINEA, {35, 30}, {0, 0}, {0, 0}},
            {SEG_LINEA, {35, 35}, {0, 0}, {0, 0}},
            {SEG_LINEA, {30, 35}, {0, 0}, {0, 0}},
            {SEG_CERRAR, {0, 0}, {0, 0}, {0, 0}},
        };
        RutaContenido rfull = {rf, 5, 5, {0, 0, 40, 40}};
        RutaContenido rblue = {rb, 5, 5, {0, 0, 5, 5}};
        RutaContenido rgreen = {rg, 5, 5, {30, 30, 35, 35}};
        d->rellenar(d, &rfull, REGLA_NO_CERO, (Color){1, 0, 0, 1}, 1.0, NULL);
        Grupo g1 = {0};
        g1.aislado = 0;
        g1.fusion = "Normal";
        g1.alfa = 0.5;
        g1.caja = (Rect){0, 0, 40, 40};
        d->grupo_inicio(d, &g1);
        d->rellenar(d, &rblue, REGLA_NO_CERO, (Color){0, 0, 1, 1}, 1.0, NULL);
        d->grupo_fin(d);
        d->rellenar(d, &rfull, REGLA_NO_CERO, (Color){1, 1, 1, 1}, 1.0, NULL);
        Grupo g2 = {0};
        g2.aislado = 1;
        g2.fusion = "Normal";
        g2.alfa = 1.0;
        g2.caja = (Rect){0, 0, 40, 40};
        d->grupo_inicio(d, &g2);
        d->rellenar(d, &rgreen, REGLA_NO_CERO, (Color){0, 1, 0, 1}, 1.0, NULL);
        d->grupo_fin(d);
        const uint8_t *px = lienzo_datos_const(lz) +
                            (size_t)15 * (size_t)lienzo_paso(lz) + (size_t)15 * 4u;
        COMPROBAR(px[0] == 255 && px[1] == 255 && px[2] == 255,
                  "pool_b0: (15,15) sigue blanco (%u,%u,%u)", px[0], px[1], px[2]);
    }
    if (d) dispositivo_libre(d);
    if (lz) lienzo_libre(lz);
}

static Lienzo *ejecutar_pdf_mem(const Buf *b, int w, int h) {
    char ruta[4096];
    if (escribe_temporal(b, ruta, sizeof ruta) != 0) return NULL;
    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);
    if (e != A_OK || !doc) return NULL;
    PdfPagina *pag = pdf_pagina(doc, 1);
    Lienzo *lz = pag ? lienzo_nuevo(w, h) : NULL;
    Dispositivo *disp = lz ? dispositivo_nuevo(lz, NULL) : NULL;
    if (pag && lz && disp) {
        dispositivo_documento(disp, doc);
        dispositivo_matriz(disp, (Matriz){1, 0, 0, -1, 0, (double)h});
        e = contenido_ejecutar(doc, pag, disp, disp);
        COMPROBAR(e == A_OK, "pdf_mem: contenido_ejecutar (%d)", (int)e);
    }
    if (disp) dispositivo_libre(disp);
    if (pag) pdf_pagina_libre(pag);
    pdf_cerrar(doc);
    return lz;
}

static void cerrar_pdf_buf(Buf *b, const size_t *off, int n_obj) {
    size_t inicio = b->n;
    b_printf(b, "xref\n0 %d\n0000000000 65535 f \n", n_obj + 1);
    for (int i = 1; i <= n_obj; i++) b_printf(b, "%010zu 00000 n \n", off[i]);
    b_printf(b, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
             n_obj + 1, inicio);
}

static void prueba_regresiones_v080(void) {
    // 1. mascara_vacia: una /SMask /Luminosity vacía debe ocultar todo.
    {
        Buf b = {0};
        size_t off[7] = {0};
        const char cont[] = "0 0 1 rg 0 0 40 40 re f /M gs 1 0 0 rg 0 0 40 40 re f";
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 40] "
                                  "/Resources << /ExtGState << /M 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof cont - 1, cont);
        off[5] = b.n; b_texto(&b, "5 0 obj\n<< /Type /ExtGState /SMask << /S /Luminosity /G 6 0 R >> >>\nendobj\n");
        off[6] = b.n; b_texto(&b, "6 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 40 40] "
                                  "/Group << /S /Transparency /CS /DeviceGray >> /Resources << >> "
                                  "/Length 0 >>\nstream\n\nendstream\nendobj\n");
        cerrar_pdf_buf(&b, off, 6);
        Lienzo *lz = ejecutar_pdf_mem(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "mascara_vacia: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz) + (size_t)(20 * lienzo_paso(lz) + 20 * 4);
            COMPROBAR(px[0] < 5 && px[2] > 250, "mascara_vacia: pixel=(%u,%u,%u)", px[0], px[1], px[2]);
            lienzo_libre(lz);
        }
    }

    // 2. forms_cuarenta: 40 Forms anidados con /Group no deben cortarse en 32.
    {
        Buf b = {0};
        size_t off[46] = {0};
        const char cont[] = "0 0 1 rg 0 0 40 40 re f /F Do";
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 40] "
                                  "/Resources << /XObject << /F 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof cont - 1, cont);
        for (int i = 0; i < 39; i++) {
            const char f[] = "/F Do";
            off[5 + i] = b.n;
            b_printf(&b, "%d 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 40 40] "
                         "/Group << /S /Transparency /I true >> "
                         "/Resources << /XObject << /F %d 0 R >> >> "
                         "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     5 + i, 6 + i, sizeof f - 1, f);
        }
        {
            const char leaf[] = "1 0 0 rg 0 0 40 40 re f";
            off[44] = b.n;
            b_printf(&b, "44 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 40 40] "
                         "/Group << /S /Transparency /I true >> /Resources << >> "
                         "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     sizeof leaf - 1, leaf);
        }
        cerrar_pdf_buf(&b, off, 44);
        Lienzo *lz = ejecutar_pdf_mem(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "forms_cuarenta: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz) + (size_t)(20 * lienzo_paso(lz) + 20 * 4);
            COMPROBAR(px[0] > 250 && px[2] < 5, "forms_cuarenta: pixel=(%u,%u,%u)", px[0], px[1], px[2]);
            lienzo_libre(lz);
        }
    }

    // 3. knockout_mosaico: un mosaico translúcido en un grupo knockout expulsa
    //    lo pintado debajo y se mezcla con B_0.
    {
        Buf b = {0};
        size_t off[7] = {0};
        const char cont[] = "0 0 1 rg 0 0 40 40 re f /K Do";
        const char ko[] = "0 1 0 rg 0 0 40 40 re f /Pattern cs /P scn 0 0 40 40 re f";
        const char pat[] = "/A gs 1 0 0 rg 0 0 4 4 re f";
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 40] "
                                  "/Resources << /XObject << /K 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof cont - 1, cont);
        off[5] = b.n; b_printf(&b, "5 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 40 40] "
                                   "/Group << /S /Transparency /I false /K true >> "
                                   "/Resources << /Pattern << /P 6 0 R >> >> "
                                   "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof ko - 1, ko);
        off[6] = b.n; b_printf(&b, "6 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 "
                                   "/TilingType 1 /BBox [0 0 4 4] /XStep 4 /YStep 4 "
                                   "/Resources << /ExtGState << /A << /ca 0.5 >> >> >> "
                                   "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof pat - 1, pat);
        cerrar_pdf_buf(&b, off, 6);
        Lienzo *lz = ejecutar_pdf_mem(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "knockout_mosaico: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz) + (size_t)(20 * lienzo_paso(lz) + 20 * 4);
            COMPROBAR(px[0] > 110 && px[1] < 15 && px[2] > 110,
                      "knockout_mosaico: pixel=(%u,%u,%u) esp~(128,0,128)", px[0], px[1], px[2]);
            lienzo_libre(lz);
        }
    }

    // 4. borde_en_grupo: grupo knockout dentro de grupo no aislado translúcido.
    {
        Buf b = {0};
        size_t off[7] = {0};
        const char cont[] = "0 0 1 rg 0 0 40 40 re f /A gs /H Do";
        const char fh[] = "/K Do";
        const char fk[] = "1 0 0 rg 0 0 40 40 re f";
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 40] "
                                  "/Resources << /ExtGState << /A << /ca 0.5 >> >> "
                                  "/XObject << /H 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof cont - 1, cont);
        off[5] = b.n; b_printf(&b, "5 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 40 40] "
                                   "/Group << /S /Transparency /I false >> "
                                   "/Resources << /XObject << /K 6 0 R >> >> "
                                   "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof fh - 1, fh);
        off[6] = b.n; b_printf(&b, "6 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 40 40] "
                                   "/Group << /S /Transparency /I false /K true >> "
                                   "/Resources << >> /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof fk - 1, fk);
        cerrar_pdf_buf(&b, off, 6);
        Lienzo *lz = ejecutar_pdf_mem(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "borde_en_grupo: lienzo");
        if (lz) {
            const uint8_t *px = lienzo_datos_const(lz) + (size_t)(20 * lienzo_paso(lz) + 20 * 4);
            COMPROBAR(px[0] > 110 && px[2] > 110,
                      "borde_en_grupo: pixel=(%u,%u,%u) esp~(128,0,128)", px[0], px[1], px[2]);
            lienzo_libre(lz);
        }
    }

    // 5. mosaico_estrecho: eje X subpíxel no debe colapsar las bandas en Y.
    {
        Buf b = {0};
        size_t off[6] = {0};
        const char cont[] = "0 0 1 rg 0 0 40 40 re f /Pattern cs /P scn 0 0 40 40 re f";
        const char pat[] = "1 0 0 rg 0 1 1 1 re f";
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 40] "
                                  "/Resources << /Pattern << /P 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof cont - 1, cont);
        off[5] = b.n; b_printf(&b, "5 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 "
                                   "/TilingType 1 /BBox [0 0 1 2] /XStep 1 /YStep 2 "
                                   "/Matrix [0.001 0 0 1 0 0] /Resources << >> "
                                   "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof pat - 1, pat);
        cerrar_pdf_buf(&b, off, 5);
        Lienzo *lz = ejecutar_pdf_mem(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "mosaico_estrecho: lienzo");
        if (lz) {
            int paso = lienzo_paso(lz);
            const uint8_t *p0 = lienzo_datos_const(lz) + (size_t)(20 * paso + 20 * 4);
            const uint8_t *p1 = lienzo_datos_const(lz) + (size_t)(21 * paso + 20 * 4);
            COMPROBAR(abs((int)p0[0] - (int)p1[0]) > 200,
                      "mosaico_estrecho: bandas colapsadas r0=%u r1=%u", p0[0], p1[0]);
            lienzo_libre(lz);
        }
    }

    // 6. patrones_dobles: cadena exponencial 2^30 debe terminar al instante.
    {
        Buf b = {0};
        size_t off[36] = {0};
        const char cont[] = "/Pattern cs /P scn 0 0 40 40 re f";
        const char celda[] = "/Pattern cs /P scn 0 0 40 40 re f /P scn 0 0 40 40 re f";
        const char hoja[] = "0 g 0 0 4 4 re f";
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 40] "
                                  "/Resources << /Pattern << /P 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof cont - 1, cont);
        for (int i = 0; i < 29; i++) {
            off[5 + i] = b.n;
            b_printf(&b, "%d 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 "
                         "/TilingType 1 /BBox [0 0 40 40] /XStep 40 /YStep 40 "
                         "/Resources << /Pattern << /P %d 0 R >> >> "
                         "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     5 + i, 6 + i, sizeof celda - 1, celda);
        }
        off[34] = b.n;
        b_printf(&b, "34 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 "
                     "/TilingType 1 /BBox [0 0 40 40] /XStep 40 /YStep 40 "
                     "/Resources << >> /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof hoja - 1, hoja);
        cerrar_pdf_buf(&b, off, 34);
        Lienzo *lz = ejecutar_pdf_mem(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "patrones_dobles: lienzo");
        if (lz) lienzo_libre(lz);
    }

    // 7. trazos_anchos: fusión exacta de trazos idénticos consecutivos translúcidos.
    {
        Lienzo *lz = lienzo_nuevo(40, 40);
        Dispositivo *d = lz ? dispositivo_nuevo(lz, NULL) : NULL;
        COMPROBAR(lz != NULL && d != NULL, "trazos_anchos: crear");
        if (lz && d) {
            Segmento s[2] = {
                {SEG_MOVER, {0, 0}, {0, 0}, {0, 0}},
                {SEG_LINEA, {40, 40}, {40, 40}, {40, 40}},
            };
            RutaContenido r = {s, 2, 2, {0, 0, 40, 40}};
            for (int i = 0; i < 1000; i++)
                d->trazar(d, &r, (Color){1, 0, 0, 1}, 0.01, 30.0,
                          EXTREMO_RECTO, UNION_MITER, 10.0, NULL, 0, 0.0, NULL);
            dispositivo_reiniciar(d, NULL);
            const uint8_t *px = lienzo_datos_const(lz) + (size_t)(20 * lienzo_paso(lz) + 20 * 4);
            COMPROBAR(px[0] > 240 && px[3] > 240,
                      "trazos_anchos: pixel=(%u,%u,%u,%u)", px[0], px[1], px[2], px[3]);
        }
        if (d) dispositivo_libre(d);
        if (lz) lienzo_libre(lz);
    }

    // 8. patrones_triangulo: 30 patrones triangulares anidados con alfa (ASan UAF).
    {
        Buf b = {0};
        size_t off[37] = {0};
        const char cont[] = "/GS gs /Pattern cs /P scn 0 0 m 40 0 l 20 40 l h f";
        const char celda[] = "/GS gs /Pattern cs /P scn 0 0 m 40 0 l 20 40 l h f";
        const char hoja[] = "1 0 0 rg 0 0 m 40 0 l 20 40 l h f";
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 40] "
                                  "/Resources << /ExtGState << /GS 35 0 R >> "
                                  "/Pattern << /P 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof cont - 1, cont);
        for (int i = 0; i < 29; i++) {
            off[5 + i] = b.n;
            b_printf(&b, "%d 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 "
                         "/TilingType 1 /BBox [0 0 40 40] /XStep 40 /YStep 40 "
                         "/Resources << /ExtGState << /GS 35 0 R >> "
                         "/Pattern << /P %d 0 R >> >> "
                         "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                     5 + i, 6 + i, sizeof celda - 1, celda);
        }
        off[34] = b.n;
        b_printf(&b, "34 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 "
                     "/TilingType 1 /BBox [0 0 40 40] /XStep 40 /YStep 40 "
                     "/Resources << >> /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 sizeof hoja - 1, hoja);
        off[35] = b.n;
        b_texto(&b, "35 0 obj\n<< /Type /ExtGState /ca 0.5 /CA 0.5 >>\nendobj\n");
        cerrar_pdf_buf(&b, off, 35);
        Lienzo *lz = ejecutar_pdf_mem(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "patrones_triangulo: lienzo");
        if (lz) lienzo_libre(lz);
    }

    // 9. tw_single_byte_cmap: Tw solo aplica a código codificado 0x20 de 1 byte.
    {
        Buf b = {0};
        size_t off[10] = {0};
        const char cont[] =
            "0 g "
            "BT /F1 10 Tf 100 Tw 10 10 Td <2041> Tj ET "
            "BT /F1 10 Tf 100 Tw 10 28 Td <002041> Tj ET";
        const char cmap[] =
            "/CIDInit /ProcSet findresource begin\n"
            "12 dict begin\n"
            "begincmap\n"
            "2 begincodespacerange\n"
            "<0000> <00FF>\n"
            "<01> <FF>\n"
            "endcodespacerange\n"
            "3 begincidchar\n"
            "<20> 500\n"
            "<41> 65\n"
            "<0020> 32\n"
            "endcidchar\n"
            "endcmap\n"
            "end end\n";
        const char tounicode[] =
            "/CIDInit /ProcSet findresource begin\n"
            "12 dict begin\n"
            "begincmap\n"
            "1 begincodespacerange\n"
            "<00> <FF>\n"
            "endcodespacerange\n"
            "2 beginbfchar\n"
            "<20> <0020>\n"
            "<41> <0041>\n"
            "endbfchar\n"
            "endcmap\n"
            "end end\n";
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 160 40] "
                                  "/Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof cont - 1, cont);
        off[5] = b.n; b_texto(&b, "5 0 obj\n<< /Type /Font /Subtype /Type0 /BaseFont /Helvetica "
                                  "/Encoding 7 0 R /ToUnicode 8 0 R /DescendantFonts [6 0 R] >>\nendobj\n");
        off[6] = b.n; b_texto(&b, "6 0 obj\n<< /Type /Font /Subtype /CIDFontType2 /BaseFont /Helvetica "
                                  "/DW 500 /CIDSystemInfo << /Registry (Adobe) /Ordering (Identity) "
                                  "/Supplement 0 >> >>\nendobj\n");
        off[7] = b.n; b_printf(&b, "7 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof cmap - 1, cmap);
        off[8] = b.n; b_printf(&b, "8 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               sizeof tounicode - 1, tounicode);
        cerrar_pdf_buf(&b, off, 8);
        Lienzo *lz = ejecutar_pdf_mem(&b, 160, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "tw_single_byte_cmap: lienzo");
        if (lz) {
            int paso = lienzo_paso(lz);
            const uint8_t *dat = lienzo_datos_const(lz);
            int l1_izq = 0, l1_der = 0, l2_izq = 0, l2_der = 0;
            for (int y = 0; y < 40; y++) {
                const uint8_t *fila = dat + (size_t)y * (size_t)paso;
                for (int x = 10; x < 40; x++) {
                    if (fila[x * 4 + 3] > 32) {
                        if (y >= 18 && y < 36) l1_izq++;
                        else if (y < 16) l2_izq++;
                    }
                }
                for (int x = 105; x < 145; x++) {
                    if (fila[x * 4 + 3] > 32) {
                        if (y >= 18 && y < 36) l1_der++;
                        else if (y < 16) l2_der++;
                    }
                }
            }
            COMPROBAR(l1_izq == 0 && l1_der > 0,
                      "tw_single_byte_cmap: 1-byte 0x20 debe aplicar Tw (izq=%d der=%d)",
                      l1_izq, l1_der);
            COMPROBAR(l2_izq > 0 && l2_der == 0,
                      "tw_single_byte_cmap: 2-byte 0x0020 no debe aplicar Tw (izq=%d der=%d)",
                      l2_izq, l2_der);
            lienzo_libre(lz);
        }
    }

    // 10. negrita_tm_no_engorda: escala_w del trazo de texto sale solo de CTM, nunca de Tm.
    {
        const char *conts[2] = {
            "0 g 0 G 0.3 w 2 Tr BT /F1 20 Tf 1 0 0 1 10 10 Tm (O) Tj ET",
            "0 g 0 G 0.3 w 2 Tr BT /F1 1 Tf 20 0 0 20 10 10 Tm (O) Tj ET"
        };
        int ink[2] = {0, 0};
        int ok = 1;
        for (int k = 0; k < 2; k++) {
            Buf b = {0};
            size_t off[6] = {0};
            b_texto(&b, "%PDF-1.4\n");
            off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
            off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
            off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 40] "
                                      "/Resources << /Font << /F1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
            off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                                   strlen(conts[k]), conts[k]);
            off[5] = b.n; b_texto(&b, "5 0 obj\n<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>\nendobj\n");
            cerrar_pdf_buf(&b, off, 5);
            Lienzo *lz = ejecutar_pdf_mem(&b, 40, 40);
            free(b.p);
            COMPROBAR(lz != NULL, "negrita_tm_no_engorda: lienzo %d", k);
            if (!lz) {
                ok = 0;
                continue;
            }
            int paso = lienzo_paso(lz);
            const uint8_t *dat = lienzo_datos_const(lz);
            for (int y = 0; y < 40; y++) {
                const uint8_t *fila = dat + (size_t)y * (size_t)paso;
                for (int x = 0; x < 40; x++) {
                    if (fila[x * 4 + 3] > 32) ink[k]++;
                }
            }
            lienzo_libre(lz);
        }
        if (ok) {
            COMPROBAR(ink[0] > 0 && ink[0] == ink[1],
                      "negrita_tm_no_engorda: Tm no debe engordar el trazo (ink0=%d ink1=%d)",
                      ink[0], ink[1]);
        }
    }
}

static void prueba_wave5_wt2(void) {
    // 1. sombreado_caja_girada: /BBox [0 0 20 20] rotada 45° no debe pintar las esquinas de su AABB.
    {
        const char *cont = "q 0.707107 0.707107 -0.707107 0.707107 50 35 cm /Sh1 sh Q";
        Buf b = {0};
        size_t off[7] = {0};
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                                  "/Resources << /Shading << /Sh1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               strlen(cont), cont);
        off[5] = b.n; b_texto(&b, "5 0 obj\n<< /ShadingType 2 /ColorSpace /DeviceRGB "
                                  "/BBox [0 0 20 20] /Coords [0 0 20 0] /Extend [true true] "
                                  "/Function 6 0 R >>\nendobj\n");
        off[6] = b.n; b_texto(&b, "6 0 obj\n<< /FunctionType 2 /Domain [0 1] "
                                  "/C0 [1 0 0] /C1 [0 0 1] /N 1 >>\nendobj\n");
        cerrar_pdf_buf(&b, off, 6);
        Lienzo *lz = ejecutar_pdf_mem(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "sombreado_caja_girada: lienzo");
        if (lz) {
            int paso = lienzo_paso(lz);
            const uint8_t *dat = lienzo_datos_const(lz);
            // Centro rotado en PDF (50, 49.14) -> fila ~51, x ~50.
            uint8_t ca = dat[(size_t)51 * (size_t)paso + (size_t)50 * 4u + 3u];
            // Esquina del AABB fuera del rombo en PDF (38, 37) -> fila ~63, x ~38.
            uint8_t oa = dat[(size_t)63 * (size_t)paso + (size_t)38 * 4u + 3u];
            COMPROBAR(ca > 200, "sombreado_caja_girada: centro sin pintar (a=%u)", ca);
            COMPROBAR(oa == 0, "sombreado_caja_girada: esquina AABB pintada (a=%u)", oa);
            lienzo_libre(lz);
        }
    }

    // 2. grupos_linea_cero: trazo 0 w dentro de Form aislado con textura sin rotar supersampleada.
    {
        const char *fcont = "0 0 0 RG 0 w 0 5 m 10 5 l S";
        const char *cont =
            "q 0.866025 0.5 -0.5 0.866025 20 20 cm /F1 Do Q "
            "q 0.866025 0.5 -0.5 0.866025 45 20 cm /F1 Do Q";
        Buf b = {0};
        size_t off[6] = {0};
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 80 60] "
                                  "/Resources << /XObject << /F1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               strlen(cont), cont);
        off[5] = b.n; b_printf(&b, "5 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 10 10] "
                                   "/Group << /S /Transparency /I true >> /Length %zu >>\n"
                                   "stream\n%s\nendstream\nendobj\n",
                               strlen(fcont), fcont);
        cerrar_pdf_buf(&b, off, 5);
        Lienzo *lz = ejecutar_pdf_mem(&b, 80, 60);
        free(b.p);
        COMPROBAR(lz != NULL, "grupos_linea_cero: lienzo");
        if (lz) {
            int paso = lienzo_paso(lz);
            const uint8_t *dat = lienzo_datos_const(lz);
            unsigned max_a = 0;
            for (int y = 0; y < 60; y++) {
                const uint8_t *fila = dat + (size_t)y * (size_t)paso;
                for (int x = 0; x < 80; x++) {
                    if (fila[x * 4 + 3] > max_a) max_a = fila[x * 4 + 3];
                }
            }
            COMPROBAR(max_a >= 128, "grupos_linea_cero: hairline demasiado tenue (max_a=%u)", max_a);
            lienzo_libre(lz);
        }
    }

    // 3. gigante_repetida: imagen >= 65536 px repetida con offsets decimales distintos.
    {
        const int iw = 300, ih = 300;
        const size_t nbytes = (size_t)iw * (size_t)ih * 3u;
        uint8_t *px = malloc(nbytes);
        COMPROBAR(px != NULL, "gigante_repetida: malloc");
        if (px) {
            for (size_t i = 0; i < (size_t)iw * (size_t)ih; i++) {
                px[i * 3u + 0u] = 200;
                px[i * 3u + 1u] = 80;
                px[i * 3u + 2u] = 40;
            }
            const char *cont =
                "q 20 0 0 20 10.123 10.456 cm /Im1 Do Q "
                "q 20 0 0 20 40.789 40.321 cm /Im1 Do Q";
            Buf b = {0};
            size_t off[6] = {0};
            b_texto(&b, "%PDF-1.4\n");
            off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
            off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
            off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 80 80] "
                                      "/Resources << /XObject << /Im1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
            off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                                   strlen(cont), cont);
            off[5] = b.n; b_printf(&b, "5 0 obj\n<< /Type /XObject /Subtype /Image "
                                       "/Width %d /Height %d /ColorSpace /DeviceRGB "
                                       "/BitsPerComponent 8 /Length %zu >>\nstream\n",
                                   iw, ih, nbytes);
            b_datos(&b, px, nbytes);
            b_texto(&b, "\nendstream\nendobj\n");
            cerrar_pdf_buf(&b, off, 5);
            free(px);
            Lienzo *lz = ejecutar_pdf_mem(&b, 80, 80);
            free(b.p);
            COMPROBAR(lz != NULL, "gigante_repetida: lienzo");
            if (lz) {
                int paso = lienzo_paso(lz);
                const uint8_t *dat = lienzo_datos_const(lz);
                // Primera copia en PDF (20, 20) -> fila ~60, x ~20; segunda en (50, 50) -> fila ~30, x ~50.
                const uint8_t *p1 = dat + (size_t)60 * (size_t)paso + (size_t)20 * 4u;
                const uint8_t *p2 = dat + (size_t)30 * (size_t)paso + (size_t)50 * 4u;
                COMPROBAR(p1[0] > 180 && p1[3] > 200, "gigante_repetida: copia 1 (%u,%u,%u,%u)",
                          p1[0], p1[1], p1[2], p1[3]);
                COMPROBAR(p2[0] == p1[0] && p2[1] == p1[1] && p2[2] == p1[2] && p2[3] == p1[3],
                          "gigante_repetida: copia 2 difiere (%u,%u,%u,%u)",
                          p2[0], p2[1], p2[2], p2[3]);
                lienzo_libre(lz);
            }
        }
    }
}

static void prueba_v090_wt1(void) {
    // 1. Subcaminos disjuntos en un único `f` (rect + círculo + triángulo) + borde `s`.
    {
        const char *pat_s =
            "1 1 1 rg -12 -70 100 100 re f "
            "1 0 0 1 -12 -70 cm "
            "0.2 0.9 0.1 rg "
            "19 56 m 85 56 l 85 44 l 19 44 l h "
            "52 56 22 10 re "
            "45 74 m 45 78.9706 40.9706 83 36 83 c "
            "31.0294 83 27 78.9706 27 74 c "
            "27 69.0294 31.0294 65 36 65 c "
            "40.9706 65 45 69.0294 45 74 c h "
            "59 67 m 77 67 l 72 85 l h f "
            "0 0 0 RG 3 w 1.5 1.5 m 1.5 98.5 l 98.5 98.5 l 98.5 1.5 l s";
        const char *cont = "q /Pattern cs /P1 scn 0 0 100 100 re f Q";
        Buf b = {0};
        size_t off[6] = {0};
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                                  "/Resources << /Pattern << /P1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               strlen(cont), cont);
        off[5] = b.n; b_printf(&b, "5 0 obj\n<< /Type /Pattern /PatternType 1 /PaintType 1 "
                                   "/TilingType 2 /BBox [-12 -70 88 30] /XStep 100 /YStep 100 "
                                   "/Matrix [1 0 0 1 12 70] /Resources << >> /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               strlen(pat_s), pat_s);
        cerrar_pdf_buf(&b, off, 5);
        Lienzo *lz = ejecutar_pdf_mem(&b, 100, 100);
        free(b.p);
        COMPROBAR(lz != NULL, "v090_wt1 babel: lienzo");
        if (lz) {
            int paso = lienzo_paso(lz);
            const uint8_t *dat = lienzo_datos_const(lz);
            // Centro del círculo en PDF (36, 74) -> y = 100 - 74 - 1 = 25, x = 36.
            const uint8_t *pc = dat + (size_t)25 * (size_t)paso + (size_t)36 * 4u;
            COMPROBAR(pc[1] > 180 && pc[0] < 100 && pc[2] < 100,
                      "v090_wt1 babel: circulo verde (%u,%u,%u,%u)", pc[0], pc[1], pc[2], pc[3]);
            // Borde inferior en PDF y=1.5 -> fila ~98, x=50.
            const uint8_t *pb = dat + (size_t)98 * (size_t)paso + (size_t)50 * 4u;
            COMPROBAR(pb[0] < 60 && pb[1] < 60 && pb[2] < 60 && pb[3] > 200,
                      "v090_wt1 babel: borde s (%u,%u,%u,%u)", pb[0], pb[1], pb[2], pb[3]);
            lienzo_libre(lz);
        }
    }

    // 2. Micro-guiones con recorte poligonal arbitrario (d->hay_recorte_forma != 0).
    {
        const char *cont =
            "q 1 1 1 rg 0 0 60 60 re f "
            "10 10 m 50 10 l 30 50 l h W n "
            "0 0 1 RG 10 w [0.05 0.05] 0 d "
            "0 20 m 60 20 l S Q";
        Buf b = {0};
        size_t off[5] = {0};
        b_texto(&b, "%PDF-1.4\n");
        off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
        off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
        off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 60 60] "
                                  "/Contents 4 0 R >>\nendobj\n");
        off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                               strlen(cont), cont);
        cerrar_pdf_buf(&b, off, 4);
        Lienzo *lz = ejecutar_pdf_mem(&b, 60, 60);
        free(b.p);
        COMPROBAR(lz != NULL, "v090_wt1 guiones: lienzo");
        if (lz) {
            int paso = lienzo_paso(lz);
            const uint8_t *dat = lienzo_datos_const(lz);
            // Dentro del triángulo (30, 20) -> fila 39, x=30: mezcla ~50% azul sobre blanco.
            const uint8_t *pin = dat + (size_t)39 * (size_t)paso + (size_t)30 * 4u;
            // Fuera del triángulo (5, 20) -> fila 39, x=5: blanco intacto.
            const uint8_t *pout = dat + (size_t)39 * (size_t)paso + (size_t)5 * 4u;
            COMPROBAR(pin[2] > 200 && pin[0] > 80 && pin[0] < 180,
                      "v090_wt1 guiones: dentro (%u,%u,%u,%u)", pin[0], pin[1], pin[2], pin[3]);
            COMPROBAR(pout[0] > 240 && pout[1] > 240 && pout[2] > 240,
                      "v090_wt1 guiones: fuera (%u,%u,%u,%u)", pout[0], pout[1], pout[2], pout[3]);
            lienzo_libre(lz);
        }
    }

    // 3. Reutilización de caché de imagen con escalas fraccionarias cercanas.
    {
        const int iw = 260, ih = 260;
        const size_t nbytes = (size_t)iw * (size_t)ih * 3u;
        uint8_t *px = malloc(nbytes);
        COMPROBAR(px != NULL, "v090_wt1 img_cache: malloc");
        if (px) {
            for (size_t i = 0; i < (size_t)iw * (size_t)ih; i++) {
                px[i * 3u + 0u] = 40;
                px[i * 3u + 1u] = 160;
                px[i * 3u + 2u] = 220;
            }
            const char *cont =
                "q 20 0 0 20 5 5 cm /Im1 Do Q "
                "q 19.6 0 0 19.6 35 35 cm /Im1 Do Q";
            Buf b = {0};
            size_t off[6] = {0};
            b_texto(&b, "%PDF-1.4\n");
            off[1] = b.n; b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
            off[2] = b.n; b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
            off[3] = b.n; b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 60 60] "
                                      "/Resources << /XObject << /Im1 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
            off[4] = b.n; b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                                   strlen(cont), cont);
            off[5] = b.n; b_printf(&b, "5 0 obj\n<< /Type /XObject /Subtype /Image "
                                       "/Width %d /Height %d /ColorSpace /DeviceRGB "
                                       "/BitsPerComponent 8 /Length %zu >>\nstream\n",
                                   iw, ih, nbytes);
            b_datos(&b, px, nbytes);
            b_texto(&b, "\nendstream\nendobj\n");
            cerrar_pdf_buf(&b, off, 5);
            free(px);
            Lienzo *lz = ejecutar_pdf_mem(&b, 60, 60);
            free(b.p);
            COMPROBAR(lz != NULL, "v090_wt1 img_cache: lienzo");
            if (lz) {
                int paso = lienzo_paso(lz);
                const uint8_t *dat = lienzo_datos_const(lz);
                const uint8_t *p1 = dat + (size_t)45 * (size_t)paso + (size_t)15 * 4u;
                const uint8_t *p2 = dat + (size_t)15 * (size_t)paso + (size_t)45 * 4u;
                COMPROBAR(p1[2] > 200 && p2[2] > 200 && p1[1] == p2[1],
                          "v090_wt1 img_cache: copias (%u,%u,%u) vs (%u,%u,%u)",
                          p1[0], p1[1], p1[2], p2[0], p2[1], p2[2]);
                lienzo_libre(lz);
            }
        }
    }
}

static void prueba_v090_wt2(void) {
    // 1. mosaico_cs_a_negro: /DeviceRGB cs debe reiniciar el color a negro (0,0,0).
    {
        Buf b = {0};
        const char *pat = "1 0 0 rg /DeviceRGB cs 0 0 10 10 re f";
        char o5[256];
        snprintf(o5, sizeof o5,
                 "<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 "
                 "/BBox [0 0 10 10] /XStep 10 /YStep 10 /Length %zu >>\n"
                 "stream\n%s\nendstream",
                 strlen(pat), pat);
        const char *extras[1] = {o5};
        pdf_con_objetos(&b, "0 0 40 40", "/Pattern << /P1 5 0 R >>",
                        "1 1 1 rg 0 0 40 40 re f /Pattern cs /P1 scn 0 0 40 40 re f",
                        extras, 1);
        Lienzo *lz = renderizar_pdf(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 mosaico_cs_a_negro: lienzo");
        if (lz) {
            const uint8_t *p = lienzo_datos_const(lz) + (20 * lienzo_paso(lz)) + 20 * 4;
            COMPROBAR(p[0] < 10 && p[1] < 10 && p[2] < 10,
                      "wt2 mosaico_cs_a_negro rgb=(%u,%u,%u)", p[0], p[1], p[2]);
            lienzo_libre(lz);
        }
    }

    // 2. mosaico_diferencia: /BM /Difference dentro de patrón de mosaico sobre fondo.
    {
        Buf b = {0};
        const char *pat = "/D gs 1 1 1 rg 0 0 20 20 re f";
        char o5[320];
        snprintf(o5, sizeof o5,
                 "<< /Type /Pattern /PatternType 1 /PaintType 1 /TilingType 1 "
                 "/BBox [0 0 20 20] /XStep 20 /YStep 20 "
                 "/Resources << /ExtGState << /D << /BM /Difference >> >> >> "
                 "/Length %zu >>\nstream\n%s\nendstream",
                 strlen(pat), pat);
        const char *extras[1] = {o5};
        pdf_con_objetos(&b, "0 0 40 40", "/Pattern << /P1 5 0 R >>",
                        "1 0 0 rg 0 0 40 40 re f /Pattern cs /P1 scn 0 0 40 40 re f",
                        extras, 1);
        Lienzo *lz = renderizar_pdf(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 mosaico_diferencia: lienzo");
        if (lz) {
            // Difference(rojo=(1,0,0), blanco=(1,1,1)) = cian=(0,1,1).
            const uint8_t *p = lienzo_datos_const(lz) + (20 * lienzo_paso(lz)) + 20 * 4;
            COMPROBAR(p[0] < 20 && p[1] > 235 && p[2] > 235,
                      "wt2 mosaico_diferencia rgb=(%u,%u,%u)", p[0], p[1], p[2]);
            lienzo_libre(lz);
        }
    }

    // 3. patron_sombreado_multiply: PatternType 2 con /ExtGState << /BM /Multiply >>.
    {
        Buf b = {0};
        const char *extras[2] = {
            ("<< /Type /Pattern /PatternType 2 /Shading 6 0 R "
             "/ExtGState << /BM /Multiply >> >>"),
            ("<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 40 0] "
             "/Extend [true true] /Function << /FunctionType 2 /Domain [0 1] "
             "/C0 [0 1 0] /C1 [0 1 0] /N 1 >> >>"),
        };
        pdf_con_objetos(&b, "0 0 40 40", "/Pattern << /P1 5 0 R >>",
                        "1 0 0 rg 0 0 40 40 re f /Pattern cs /P1 scn 0 0 40 40 re f",
                        extras, 2);
        Lienzo *lz = renderizar_pdf(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 patron_sombreado_multiply: lienzo");
        if (lz) {
            // Multiply(rojo=(1,0,0), verde=(0,1,0)) = negro=(0,0,0).
            const uint8_t *p = lienzo_datos_const(lz) + (20 * lienzo_paso(lz)) + 20 * 4;
            COMPROBAR(p[0] < 20 && p[1] < 20 && p[2] < 20,
                      "wt2 patron_sombreado_multiply rgb=(%u,%u,%u)", p[0], p[1], p[2]);
            lienzo_libre(lz);
        }
    }

    // 4. screen_en_cmyk: grupo aislado /DeviceCMYK con Screen(K=1, C=1) -> blanco.
    {
        Buf b = {0};
        const char *fstr =
            "0 0 0 1 k 0 0 40 40 re f "
            "/S gs 1 0 0 0 k 0 0 40 40 re f";
        char o5[384];
        snprintf(o5, sizeof o5,
                 "<< /Type /XObject /Subtype /Form /BBox [0 0 40 40] "
                 "/Group << /S /Transparency /CS /DeviceCMYK /I true >> "
                 "/Resources << /ExtGState << /S << /BM /Screen >> >> >> "
                 "/Length %zu >>\nstream\n%s\nendstream",
                 strlen(fstr), fstr);
        const char *extras[1] = {o5};
        pdf_con_objetos(&b, "0 0 40 40",
                        "/XObject << /F 5 0 R >> /ExtGState << /A << /ca 0.5 >> >>",
                        "0 0 0 rg 0 0 40 40 re f /A gs /F Do",
                        extras, 1);
        Lienzo *lz = renderizar_pdf(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 screen_en_cmyk: lienzo");
        if (lz) {
            // Fondo negro (0,0,0) + blanco (255,255,255) con ca=0.5 -> ~128.
            const uint8_t *p = lienzo_datos_const(lz) + (20 * lienzo_paso(lz)) + 20 * 4;
            COMPROBAR(p[0] > 110 && p[0] < 145 && p[1] > 110 && p[2] > 110,
                      "wt2 screen_en_cmyk rgb=(%u,%u,%u)", p[0], p[1], p[2]);
            lienzo_libre(lz);
        }
    }

    // 5. remate_cuadrado_esquina: remate cuadrado (2 J) en esquina a 45 grados.
    {
        Buf b = {0};
        const char *cont =
            "1 1 1 rg 0 0 40 40 re f "
            "0 0 0 RG 2 J 20 w 0 0 m 20 20 l S";
        pdf_con_objetos(&b, "0 0 40 40", "", cont, NULL, 0);
        Lienzo *lz = renderizar_pdf(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 remate_cuadrado_esquina: lienzo");
        if (lz) {
            const uint8_t *p = lienzo_datos_const(lz) + (39 * lienzo_paso(lz)) + 0 * 4;
            COMPROBAR(p[0] < 20 && p[1] < 20 && p[2] < 20,
                      "wt2 remate_cuadrado_esquina rgb=(%u,%u,%u)", p[0], p[1], p[2]);
            lienzo_libre(lz);
        }
    }

    // 6. trazo_repasado: segmentos idénticos repetidos en un solo S se pintan una vez.
    {
        Buf b = {0};
        Buf cbuf = {0};
        b_texto(&cbuf, "1 1 1 rg 0 0 60 60 re f /H gs 0 0 0 RG 1 w ");
        for (int rep = 0; rep < 6; rep++) {
            for (int k = 0; k < 20; k++) {
                b_printf(&cbuf, "5 %.1f m 55 %.1f l ", 5.5 + k * 2, 5.5 + k * 2);
            }
        }
        b_texto(&cbuf, "S");
        b_datos(&cbuf, "\0", 1);
        const char *extras[1] = {"<< /CA 0.5 >>"};
        pdf_con_objetos(&b, "0 0 60 60", "/ExtGState << /H 5 0 R >>",
                        (const char *)cbuf.p, extras, 1);
        free(cbuf.p);
        Lienzo *lz = renderizar_pdf(&b, 60, 60);
        free(b.p);
        COMPROBAR(lz != NULL, "wt2 trazo_repasado: lienzo");
        if (lz) {
            // y=15 (PDF) -> row = 60 - 1 - 15 = 44 (o ~45), con alfa 0.5 sobre blanco -> gris ~128.
            const uint8_t *p = lienzo_datos_const(lz) + (44 * lienzo_paso(lz)) + 30 * 4;
            COMPROBAR(p[0] > 90 && p[0] < 165,
                      "wt2 trazo_repasado rgb=(%u,%u,%u)", p[0], p[1], p[2]);
            lienzo_libre(lz);
        }
    }
}

static void prueba_v090_wt3(void) {
    // 1. costura_seis_mil: sombreado Type 2 con función Type 3 de 6000 ramas.
    {
        Buf fn = {0};
        b_texto(&fn, "<< /FunctionType 3 /Domain [0 6000] /Functions [");
        for (int i = 0; i < 5000; i++) b_texto(&fn, "6 0 R ");
        for (int i = 5000; i < 6000; i++) b_texto(&fn, i == 5999 ? "7 0 R" : "7 0 R ");
        b_texto(&fn, "] /Bounds [");
        for (int i = 1; i < 6000; i++) {
            b_printf(&fn, "%d%s", i, i == 5999 ? "" : " ");
        }
        b_texto(&fn, "] /Encode [");
        for (int i = 0; i < 6000; i++) {
            b_texto(&fn, i == 5999 ? "0 1" : "0 1 ");
        }
        b_texto(&fn, "] >>");
        b_datos(&fn, "\0", 1);

        Buf b = {0};
        const char *o5 =
            "<< /ShadingType 2 /ColorSpace /DeviceRGB /Coords [0 0 100 0] "
            "/Domain [0 6000] /Function 8 0 R /Extend [true true] >>";
        const char *o6 =
            "<< /FunctionType 2 /Domain [0 1] /C0 [0 0 1] /C1 [0 0 1] /N 1 >>";
        const char *o7 =
            "<< /FunctionType 2 /Domain [0 1] /C0 [1 0 0] /C1 [1 0 0] /N 1 >>";
        const char *extras[4] = {o5, o6, o7, (const char *)fn.p};
        pdf_con_objetos(&b, "0 0 100 20", "/Shading << /S 5 0 R >>",
                        "/S sh", extras, 4);
        free(fn.p);
        Lienzo *lz = renderizar_pdf(&b, 100, 20);
        free(b.p);
        COMPROBAR(lz != NULL, "wt3 costura_seis_mil: lienzo");
        if (lz) {
            const uint8_t *p = lienzo_datos_const(lz) + (10 * lienzo_paso(lz)) + 95 * 4;
            COMPROBAR(p[0] > 200 && p[1] < 30 && p[2] < 30,
                      "wt3 costura_seis_mil rgb=(%u,%u,%u)", p[0], p[1], p[2]);
            lienzo_libre(lz);
        }
    }

    // 2. letras_diminutas: bloque denso de texto subpíxel (0.15 Tf -> s1,s2 < 0.04, n > 32)
    // debe pintar tinta visible sobre el fondo blanco en lugar de descartarse.
    {
        Buf b = {0};
        Buf cbuf = {0};
        b_texto(&cbuf, "1 1 1 rg 0 0 40 40 re f BT /F1 0.15 Tf 0 0 0 rg ");
        for (int rep = 0; rep < 20; rep++) {
            b_texto(&cbuf, "1 0 0 1 10 20 Tm (");
            for (int k = 0; k < 100; k++) b_texto(&cbuf, "M");
            b_texto(&cbuf, ") Tj ");
        }
        b_texto(&cbuf, "ET");
        b_datos(&cbuf, "\0", 1);
        const char *extras[1] = {"<< /Type /Font /Subtype /Type1 /BaseFont /Helvetica >>"};
        pdf_con_objetos(&b, "0 0 40 40", "/Font << /F1 5 0 R >>",
                        (const char *)cbuf.p, extras, 1);
        free(cbuf.p);
        Lienzo *lz = renderizar_pdf(&b, 40, 40);
        free(b.p);
        COMPROBAR(lz != NULL, "wt3 letras_diminutas: lienzo");
        if (lz) {
            int con_tinta = 0;
            int w = lienzo_ancho(lz), h = lienzo_alto(lz), paso = lienzo_paso(lz);
            const uint8_t *datos = lienzo_datos_const(lz);
            for (int y = 0; y < h; y++) {
                const uint8_t *row = datos + (size_t)y * (size_t)paso;
                for (int x = 0; x < w; x++) {
                    const uint8_t *p = row + (size_t)x * 4u;
                    if (p[0] < 245 || p[1] < 245 || p[2] < 245) con_tinta++;
                }
            }
            COMPROBAR(con_tinta > 0, "wt3 letras_diminutas: con_tinta=%d", con_tinta);
            lienzo_libre(lz);
        }
    }

    // 3. type3_se_tapa: glifo Type3 sin color (d1) pintado en b y luego en c con ca=0.5
    // sobre fondo a -> med(a, c), no med(b, c).
    {
        Buf b = {0};
        const char *cont =
            "0.2 0.4 0.8 rg 0 0 200 200 re f "
            "BT /T 200 Tf 0.9 0.1 0.1 rg 1 0 0 1 0 0 Tm (A) Tj "
            "/A gs 0.1 0.9 0.2 rg 1 0 0 1 0 0 Tm (A) Tj ET";
        const char *cp = "1 0 0 0 1 1 d1 0 0 1 1 re f";
        char o6[256];
        snprintf(o6, sizeof o6,
                 "<< /Length %zu >>\nstream\n%s\nendstream",
                 strlen(cp), cp);
        const char *o5 =
            "<< /Type /Font /Subtype /Type3 /FontBBox [0 0 1 1] "
            "/FontMatrix [1 0 0 1 0 0] /FirstChar 65 /LastChar 65 "
            "/Widths [1] /Encoding << /Type /Encoding /Differences [65 /a] >> "
            "/CharProcs << /a 6 0 R >> /Resources << >> >>";
        const char *o7 = "<< /ca 0.5 >>";
        const char *extras[3] = {o5, o6, o7};
        pdf_con_objetos(&b, "0 0 200 200",
                        "/Font << /T 5 0 R >> /ExtGState << /A 7 0 R >>",
                        cont, extras, 3);
        Lienzo *lz = renderizar_pdf(&b, 200, 200);
        free(b.p);
        COMPROBAR(lz != NULL, "wt3 type3_se_tapa: lienzo");
        if (lz) {
            const uint8_t *p = lienzo_datos_const(lz) + (100 * lienzo_paso(lz)) + 100 * 4;
            // a=(51,102,204), c=(26,230,51) -> med(a,c)=(38,166,128); med(b,c)=(128,128,38).
            COMPROBAR(abs((int)p[0] - 38) <= 10 &&
                      abs((int)p[1] - 166) <= 10 &&
                      abs((int)p[2] - 128) <= 10,
                      "wt3 type3_se_tapa rgb=(%u,%u,%u)", p[0], p[1], p[2]);
            lienzo_libre(lz);
        }
    }
}

static void prueba_funciones_cosidas(void) {
    enum { M = 200, N = 4000, ROOT_FN = 10 + M, N_OBJ = ROOT_FN + 1 };
    size_t off[N_OBJ] = {0};
    Buf b = {0};
    const char *cont = "/S sh";
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 40 40] "
                "/Resources << /Shading << /S 5 0 R >> >> /Contents 4 0 R >>\nendobj\n");
    off[4] = b.n;
    b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             strlen(cont), cont);
    off[5] = b.n;
    b_printf(&b, "5 0 obj\n<< /ShadingType 2 /ColorSpace /DeviceGray /Coords [0 0 40 0] "
                 "/Function %d 0 R /Extend [true true] >>\nendobj\n", ROOT_FN);
    off[6] = b.n;
    b_texto(&b, "6 0 obj\n[");
    for (int i = 0; i < N; i++) b_texto(&b, i == N - 1 ? "9 0 R" : "9 0 R ");
    b_texto(&b, "]\nendobj\n");
    off[7] = b.n;
    b_texto(&b, "7 0 obj\n[");
    for (int i = 1; i < N; i++) b_printf(&b, "%.6f%s", (double)i / N, i == N - 1 ? "" : " ");
    b_texto(&b, "]\nendobj\n");
    off[8] = b.n;
    b_texto(&b, "8 0 obj\n[");
    for (int i = 0; i < N; i++) b_texto(&b, i == N - 1 ? "0 1" : "0 1 ");
    b_texto(&b, "]\nendobj\n");
    off[9] = b.n;
    b_texto(&b, "9 0 obj\n<< /FunctionType 2 /Domain [0 1] /C0 [0.4] /C1 [0.6] /N 1 >>\nendobj\n");
    for (int i = 0; i < M; i++) {
        off[10 + i] = b.n;
        b_printf(&b, "%d 0 obj\n<< /FunctionType 3 /Domain [0 1] "
                     "/Functions 6 0 R /Bounds 7 0 R /Encode 8 0 R >>\nendobj\n", 10 + i);
    }
    off[ROOT_FN] = b.n;
    b_printf(&b, "%d 0 obj\n<< /FunctionType 3 /Domain [0 1] /Functions [", ROOT_FN);
    for (int i = 0; i < M; i++) b_printf(&b, "%d 0 R%s", 10 + i, i == M - 1 ? "" : " ");
    b_texto(&b, "] /Bounds [");
    for (int i = 1; i < M; i++) b_printf(&b, "%.6f%s", (double)i / M, i == M - 1 ? "" : " ");
    b_texto(&b, "] /Encode [");
    for (int i = 0; i < M; i++) b_texto(&b, i == M - 1 ? "0 1" : "0 1 ");
    b_texto(&b, "] >>\nendobj\n");
    size_t xref = b.n;
    b_printf(&b, "xref\n0 %d\n0000000000 65535 f \n", N_OBJ);
    for (int i = 1; i < N_OBJ; i++) b_printf(&b, "%010zu 00000 n \n", off[i]);
    b_printf(&b, "trailer\n<< /Size %d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
             N_OBJ, xref);

    Lienzo *lz = renderizar_pdf(&b, 40, 40);
    free(b.p);
    COMPROBAR(lz != NULL, "funciones_cosidas: lienzo");
    if (lz) {
        const uint8_t *p = lienzo_datos_const(lz) + (20 * lienzo_paso(lz)) + 20 * 4;
        COMPROBAR(p[0] >= 100 && p[0] <= 155 && p[0] == p[1] && p[1] == p[2],
                  "funciones_cosidas rgb=(%u,%u,%u)", p[0], p[1], p[2]);
        lienzo_libre(lz);
    }
}

int main(void) {
    prueba_conversion();
    prueba_mascara_de_grupo();
    prueba_patron_hueco_y_rect_y_guion();
    prueba_recorte_arbitrario();
    prueba_punto_guion_y_dominio_ancho();
    prueba_fondo_inglete_smask_knockout();
    prueba_wt25b_regresiones();
    prueba_wt2_060();
    prueba_v070_grupos_y_guion();
    prueba_cache_textura_multipagina();
    prueba_pool_no_aislado_limpio_v070();
    prueba_regresiones_v080();
    prueba_wave5_wt2();
    prueba_v090_wt1();
    prueba_v090_wt2();
    prueba_v090_wt3();
    prueba_funciones_cosidas();
    if (fallos) {
        fprintf(stderr, "%d fallo(s)\n", fallos);
        return 1;
    }
    printf("test_dispositivo: todo correcto\n");
    return 0;
}
