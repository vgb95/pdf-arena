// Pruebas del puente entre pdf.h y el módulo de imágenes (puente_imagen.c).
//
// PDFs minúsculos escritos a mano en memoria y abiertos desde un fichero
// temporal, como en test_pdf: una imagen RGB con /Decode, una Indexed con
// paleta (y otra con paleta más larga que las entradas), una ImageMask, una con
// /SMask, otra con /Mask de flujo y otra con /Mask de array (clave de color),
// filtros ya decodificados (Flate) y pendientes (DCT), longitudes reales de
// /Decode y de la paleta, y rechazos. Devuelve 0 si todo pasa.

#define _POSIX_C_SOURCE 200809L

#include "imagen.h"
#include "pdf.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static int fallos;
static int comprobaciones;

#define COMPROBAR(cond)                                                     \
    do {                                                                    \
        comprobaciones++;                                                   \
        if (!(cond)) {                                                      \
            fallos++;                                                       \
            fprintf(stderr, "FALLO %s:%d: %s\n", __FILE__, __LINE__, #cond); \
        }                                                                   \
    } while (0)

#define COMPROBAR_IGUAL(a, b)                                                      \
    do {                                                                           \
        comprobaciones++;                                                          \
        long long va = (long long)(a), vb = (long long)(b);                         \
        if (va != vb) {                                                            \
            fallos++;                                                              \
            fprintf(stderr, "FALLO %s:%d: %s = %lld, se esperaba %lld\n", __FILE__, \
                    __LINE__, #a, va, vb);                                          \
        }                                                                          \
    } while (0)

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

static void b_liberar(Buf *b) {
    free(b->p);
    b->p = NULL;
    b->n = b->cap = 0;
}

// ------------------------------------------------------------------ temporal

typedef struct {
    char ruta[4096];
    int fd;
} Temporal;

static int temporal_crear(Temporal *t, const Buf *b) {
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = ".";
    snprintf(t->ruta, sizeof t->ruta, "%s/anacleto_puente_XXXXXX", dir);
    t->fd = mkstemp(t->ruta);
    if (t->fd < 0) return 0;
    size_t escrito = 0;
    while (escrito < b->n) {
        ssize_t r = write(t->fd, b->p + escrito, b->n - escrito);
        if (r <= 0) {
            close(t->fd);
            unlink(t->ruta);
            t->fd = -1;
            t->ruta[0] = 0;
            return 0;
        }
        escrito += (size_t)r;
    }
    close(t->fd);
    t->fd = -1;
    return 1;
}

static void temporal_borrar(Temporal *t) {
    if (t->fd >= 0) {
        close(t->fd);
        t->fd = -1;
    }
    if (t->ruta[0]) {
        unlink(t->ruta);
        t->ruta[0] = 0;
    }
}

// Abre el PDF del búfer con pdf_abrir y borra el temporal (el mmap sigue vivo).
static PdfDoc *abrir_buf(const Buf *b, const char *que) {
    Temporal t = {0};
    if (!temporal_crear(&t, b)) {
        COMPROBAR(0 && "no se pudo escribir el temporal");
        return NULL;
    }
    PdfDoc *d = NULL;
    AEstado e = pdf_abrir(t.ruta, &d);
    temporal_borrar(&t);
    if (e != A_OK || !d) {
        fprintf(stderr, "FALLO abriendo %s (%d)\n", que, (int)e);
        return NULL;
    }
    return d;
}

// ------------------------------------------------------------------ PDF de prueba

// Tabla xref clásica con las entradas 0..n-1 (off[i] == 0: objeto libre).
static void xref_clasica(Buf *b, const size_t *off, int n) {
    size_t inicio = b->n;
    b_texto(b, "xref\n0 ");
    b_printf(b, "%d\n", n);
    b_texto(b, "0000000000 65535 f \n");
    for (int i = 1; i < n; i++) {
        if (off[i]) b_printf(b, "%010zu 00000 n \n", off[i]);
        else b_texto(b, "0000000000 00000 f \n");
    }
    b_texto(b, "trailer\n<< /Size ");
    b_printf(b, "%d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", n, inicio);
}

// PDF de una página cuyos recursos son /XObject << /Im1 4 0 R ... >>. Cada
// `cuerpos[i]` es el cuerpo completo del objeto i+4 (ya con su stream).
static PdfDoc *abrir_pdf(Buf *cuerpos, int n) {
    Buf b = {0};
    size_t off[16] = {0};
    int total = n + 4;
    if (n < 1 || total > 16) return NULL;

    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 10 10] "
            "/Resources << /XObject << ");
    for (int i = 0; i < n; i++) b_printf(&b, "/Im%d %d 0 R ", i + 1, i + 4);
    b_texto(&b, ">> >> >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R >>\nendobj\n");
    for (int i = 0; i < n; i++) {
        off[i + 4] = b.n;
        b_printf(&b, "%d 0 obj\n", i + 4);
        b_datos(&b, cuerpos[i].p, cuerpos[i].n);
        b_texto(&b, "\nendobj\n");
    }
    xref_clasica(&b, off, total);

    PdfDoc *d = abrir_buf(&b, "puente");
    b_liberar(&b);
    return d;
}

// Cuerpo de un XObject de imagen con su diccionario extra y sus datos.
static void objeto_imagen(Buf *b, const char *dic, const uint8_t *datos, size_t n) {
    b_printf(b, "<< /Type /XObject /Subtype /Image %s /Length %zu >>\nstream\n", dic, n);
    b_datos(b, datos, n);
    b_texto(b, "\nendstream");
}

static const PdfObj *imagen_de(PdfDoc *d, int i) {
    PdfPagina *p = pdf_pagina(d, 1);
    if (!p) return NULL;
    const PdfObj *recursos = pdf_pagina_recursos(p);
    const PdfObj *xobjetos = pdf_dict_get(recursos, "XObject");
    char nombre[32];
    snprintf(nombre, sizeof nombre, "Im%d", i);
    const PdfObj *im = pdf_dict_get(xobjetos, nombre);
    pdf_pagina_libre(p);
    return im;
}

// ------------------------------------------------------------------ utilidades

static uint32_t adler32(const uint8_t *p, size_t n) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; i++) {
        a = (a + p[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

// Flujo zlib con bloques DEFLATE almacenados (válido y trivial de inflar).
static void zlib_almacenado(Buf *b, const uint8_t *p, size_t n) {
    static const uint8_t cabecera[2] = {0x78, 0x01};
    b_datos(b, cabecera, 2);
    size_t i = 0;
    do {
        size_t trozo = n - i > 65535 ? 65535 : n - i;
        int final = i + trozo >= n;
        uint8_t cab[5] = {
            (uint8_t)(final ? 1 : 0),
            (uint8_t)(trozo & 0xFF),
            (uint8_t)((trozo >> 8) & 0xFF),
            (uint8_t)(~trozo & 0xFF),
            (uint8_t)(((~trozo) >> 8) & 0xFF),
        };
        b_datos(b, cab, 5);
        b_datos(b, p + i, trozo);
        i += trozo;
    } while (i < n);
    uint32_t a = adler32(p, n);
    uint8_t fin[4] = {(uint8_t)(a >> 24), (uint8_t)(a >> 16), (uint8_t)(a >> 8), (uint8_t)a};
    b_datos(b, fin, 4);
}

static void liberar_fuente(FuenteImagen *f) {
    free((void *)f->datos);
    if (f->smask) {
        free((void *)f->smask->datos);
        if (f->smask->color_liberar_fn) f->smask->color_liberar_fn(f->smask->color_ctx);
    }
    if (f->mascara_dura) {
        free((void *)f->mascara_dura->datos);
        if (f->mascara_dura->color_liberar_fn)
            f->mascara_dura->color_liberar_fn(f->mascara_dura->color_ctx);
    }
    if (f->color_liberar_fn) f->color_liberar_fn(f->color_ctx);
    f->datos = NULL;
    f->smask = NULL;
    f->mascara_dura = NULL;
    f->color_convertir_fn = NULL;
    f->color_liberar_fn = NULL;
    f->color_ctx = NULL;
}

// ------------------------------------------------------------------ pruebas

static void prueba_rgb_decode(void) {
    static const uint8_t datos[6] = {10, 20, 30, 40, 50, 60};
    Buf c[1] = {{0}};
    objeto_imagen(&c[0],
                  "/Width 2 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceRGB "
                  "/Decode [1 0 0 1 1 0]",
                  datos, sizeof datos);
    PdfDoc *d = abrir_pdf(c, 1);
    b_liberar(&c[0]);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f;
    AEstado e = pdf_imagen_fuente(d, imagen_de(d, 1), &f);
    COMPROBAR(e == A_OK);
    COMPROBAR_IGUAL(f.ancho, 2);
    COMPROBAR_IGUAL(f.alto, 1);
    COMPROBAR_IGUAL(f.bpc, 8);
    COMPROBAR_IGUAL(f.componentes, 3);
    COMPROBAR(f.espacio == IM_ESPACIO_RGB);
    COMPROBAR(!f.indexed && !f.mascara && f.smask == NULL);
    COMPROBAR(f.datos != NULL && f.n_datos == sizeof datos);
    if (f.datos) COMPROBAR(memcmp(f.datos, datos, sizeof datos) == 0);
    COMPROBAR(f.decodifica != NULL);
    COMPROBAR_IGUAL(f.n_decodifica, 6);
    if (f.decodifica) {
        COMPROBAR(f.decodifica[0] == 1.0 && f.decodifica[1] == 0.0);
        COMPROBAR(f.decodifica[4] == 1.0 && f.decodifica[5] == 0.0);
    }
    COMPROBAR_IGUAL(f.n_filtros, 0);
    COMPROBAR_IGUAL(f.predictor, 1);
    liberar_fuente(&f);
    pdf_cerrar(d);
}

static void prueba_indexed(void) {
    static const uint8_t datos[2] = {1, 0};
    Buf c[1] = {{0}};
    objeto_imagen(&c[0],
                  "/Width 2 /Height 1 /BitsPerComponent 8 "
                  "/ColorSpace [/Indexed /DeviceRGB 1 <FF000000FF00>]",
                  datos, sizeof datos);
    PdfDoc *d = abrir_pdf(c, 1);
    b_liberar(&c[0]);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f;
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR(f.indexed == 1);
    COMPROBAR_IGUAL(f.n_entradas, 2);
    COMPROBAR_IGUAL(f.componentes, 1);
    COMPROBAR(f.espacio == IM_ESPACIO_RGB);
    COMPROBAR(f.paleta != NULL);
    COMPROBAR_IGUAL(f.n_paleta, 6);
    if (f.paleta) {
        COMPROBAR(f.paleta[0] == 255 && f.paleta[1] == 0 && f.paleta[2] == 0);
        COMPROBAR(f.paleta[3] == 0 && f.paleta[4] == 255 && f.paleta[5] == 0);
    }
    liberar_fuente(&f);
    pdf_cerrar(d);
}

// n_paleta es la longitud real de /Lookup, aunque sobre para las entradas.
static void prueba_paleta_larga(void) {
    static const uint8_t datos[1] = {0};
    Buf c[1] = {{0}};
    objeto_imagen(&c[0],
                  "/Width 1 /Height 1 /BitsPerComponent 8 "
                  "/ColorSpace [/Indexed /DeviceRGB 1 <FF000000FF000102>]",
                  datos, sizeof datos);
    PdfDoc *d = abrir_pdf(c, 1);
    b_liberar(&c[0]);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f;
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR_IGUAL(f.n_entradas, 2);
    // La cadena tiene 8 bytes: sobran 2 para las 2 entradas RGB, y se declaran
    // todos, no solo los que se usarían (2 x 3 = 6).
    COMPROBAR_IGUAL(f.n_paleta, 8);
    if (f.paleta) COMPROBAR(f.paleta[7] == 2);
    liberar_fuente(&f);
    pdf_cerrar(d);
}

static void prueba_mascara(void) {
    static const uint8_t datos[1] = {0xAA};
    Buf c[1] = {{0}};
    objeto_imagen(&c[0], "/Width 8 /Height 1 /ImageMask true /Decode [0 1]", datos,
                  sizeof datos);
    PdfDoc *d = abrir_pdf(c, 1);
    b_liberar(&c[0]);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f;
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR(f.mascara == 1);
    COMPROBAR_IGUAL(f.bpc, 1);
    COMPROBAR_IGUAL(f.componentes, 1);
    COMPROBAR(f.espacio == IM_ESPACIO_GRAY);
    COMPROBAR_IGUAL(f.n_decodifica, 2);
    COMPROBAR(f.relleno.a == 1.0f);
    COMPROBAR(f.datos != NULL);
    COMPROBAR_IGUAL(f.n_datos, 1);
    liberar_fuente(&f);
    pdf_cerrar(d);
}

// La SMask se rellena en la ranura de al lado: su /Decode no pisa el del padre.
static void prueba_smask(void) {
    static const uint8_t rgb[3] = {255, 0, 0};
    static const uint8_t gris[1] = {128};
    Buf c[2] = {{0}, {0}};
    objeto_imagen(&c[0],
                  "/Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceRGB "
                  "/SMask 5 0 R /Decode [1 0 0 1 1 0]",
                  rgb, sizeof rgb);
    objeto_imagen(&c[1],
                  "/Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceGray "
                  "/Decode [0 1]",
                  gris, sizeof gris);
    PdfDoc *d = abrir_pdf(c, 2);
    b_liberar(&c[0]);
    b_liberar(&c[1]);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f;
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR(f.smask != NULL);
    if (f.smask) {
        COMPROBAR_IGUAL(f.smask->ancho, 1);
        COMPROBAR_IGUAL(f.smask->bpc, 8);
        COMPROBAR(f.smask->datos != NULL);
        COMPROBAR_IGUAL(f.smask->n_datos, 1);
        if (f.smask->datos) COMPROBAR(f.smask->datos[0] == 128);
        COMPROBAR(f.smask->smask == NULL);
        COMPROBAR(f.smask->decodifica != NULL && f.smask->decodifica[0] == 0.0);
    }
    COMPROBAR(f.decodifica != NULL && f.decodifica[0] == 1.0);
    liberar_fuente(&f);
    pdf_cerrar(d);
}

// /Mask de flujo: máscara dura de 1 bit (esténcil sin /ColorSpace, aunque no
// declare /ImageMask) que multiplica el alfa y respeta su /Decode.
static void prueba_mask_flujo(void) {
    static const uint8_t rgb[3] = {0, 255, 0};
    static const uint8_t opaco[1] = {0x80};
    Buf c[2] = {{0}, {0}};
    objeto_imagen(&c[0],
                  "/Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceRGB "
                  "/Mask 5 0 R",
                  rgb, sizeof rgb);
    objeto_imagen(&c[1],
                  "/Width 1 /Height 1 /BitsPerComponent 1 /Decode [1 0]",
                  opaco, sizeof opaco);
    PdfDoc *d = abrir_pdf(c, 2);
    b_liberar(&c[0]);
    b_liberar(&c[1]);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f;
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR(f.smask == NULL);
    COMPROBAR(f.mascara_dura != NULL);
    if (f.mascara_dura) {
        COMPROBAR(f.mascara_dura->mascara == 1);
        COMPROBAR_IGUAL(f.mascara_dura->bpc, 1);
        COMPROBAR_IGUAL(f.mascara_dura->componentes, 1);
        COMPROBAR_IGUAL(f.mascara_dura->ancho, 1);
        COMPROBAR_IGUAL(f.mascara_dura->alto, 1);
        COMPROBAR(f.mascara_dura->datos != NULL);
        COMPROBAR_IGUAL(f.mascara_dura->n_datos, 1);
        if (f.mascara_dura->datos) COMPROBAR(f.mascara_dura->datos[0] == 0x80);
        COMPROBAR(f.mascara_dura->decodifica != NULL);
        if (f.mascara_dura->decodifica) {
            COMPROBAR(f.mascara_dura->decodifica[0] == 1.0);
            COMPROBAR(f.mascara_dura->decodifica[1] == 0.0);
        }
    }
    liberar_fuente(&f);
    pdf_cerrar(d);
}

// /Mask de array: clave de color [min max] por componente. Va en su ranura sin
// pisar el /Decode de la imagen.
static void prueba_mask_clave(void) {
    static const uint8_t rgb[6] = {255, 0, 0, 0, 255, 0};
    Buf c[1] = {{0}};
    objeto_imagen(&c[0],
                  "/Width 2 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceRGB "
                  "/Decode [1 0 0 1 1 0] /Mask [255 255 0 0 0 0]",
                  rgb, sizeof rgb);
    PdfDoc *d = abrir_pdf(c, 1);
    b_liberar(&c[0]);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f;
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR(f.mascara_dura == NULL);
    COMPROBAR(f.clave_color != NULL);
    COMPROBAR_IGUAL(f.n_clave_color, 6);
    if (f.clave_color) {
        COMPROBAR(f.clave_color[0] == 255.0 && f.clave_color[1] == 255.0);
        COMPROBAR(f.clave_color[2] == 0.0 && f.clave_color[3] == 0.0);
        COMPROBAR(f.clave_color[4] == 0.0 && f.clave_color[5] == 0.0);
    }
    COMPROBAR(f.decodifica != NULL);
    COMPROBAR_IGUAL(f.n_decodifica, 6);
    if (f.decodifica) COMPROBAR(f.decodifica[0] == 1.0 && f.decodifica[1] == 0.0);
    liberar_fuente(&f);
    pdf_cerrar(d);
}

static void prueba_filtros(void) {
    static const uint8_t texto[] = "Hola mundo";
    static const uint8_t jpeg[4] = {0xFF, 0xD8, 0xFF, 0xE0};
    Buf z = {0};
    zlib_almacenado(&z, texto, sizeof texto - 1);
    Buf c[2] = {{0}, {0}};
    objeto_imagen(&c[0],
                  "/Width 10 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceGray "
                  "/Filter /FlateDecode",
                  z.p, z.n);
    b_liberar(&z);
    objeto_imagen(&c[1],
                  "/Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceGray "
                  "/Filter /DCTDecode",
                  jpeg, sizeof jpeg);
    PdfDoc *d = abrir_pdf(c, 2);
    b_liberar(&c[0]);
    b_liberar(&c[1]);
    COMPROBAR(d != NULL);
    if (!d) return;

    // Flate ya lo decodificó pdf_stream: no queda filtro pendiente.
    FuenteImagen f;
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR_IGUAL(f.n_filtros, 0);
    COMPROBAR(f.datos != NULL && f.n_datos == sizeof texto - 1);
    if (f.datos) COMPROBAR(memcmp(f.datos, texto, sizeof texto - 1) == 0);
    liberar_fuente(&f);

    // DCT queda pendiente y sus bytes llegan en bruto.
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 2), &f) == A_OK);
    COMPROBAR_IGUAL(f.n_filtros, 1);
    COMPROBAR(f.filtros[0] == IM_FILTRO_DCT);
    COMPROBAR(f.datos != NULL && f.n_datos == sizeof jpeg);
    if (f.datos) COMPROBAR(memcmp(f.datos, jpeg, sizeof jpeg) == 0);
    liberar_fuente(&f);
    pdf_cerrar(d);
}

static void prueba_longitudes(void) {
    static const uint8_t cuatro[4] = {0, 0, 0, 0};
    static const uint8_t tres[3] = {0, 0, 0};
    Buf c[3] = {{0}, {0}, {0}};
    // /Decode corto: se declara lo que hay (2), no lo que haría falta (6).
    objeto_imagen(&c[0],
                  "/Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceRGB "
                  "/Decode [0 1]",
                  tres, sizeof tres);
    // CMYK con los 8 valores.
    objeto_imagen(&c[1],
                  "/Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceCMYK "
                  "/Decode [1 0 1 0 1 0 1 0]",
                  cuatro, sizeof cuatro);
    // CalRGB se clasifica con color.h como RGB de 3 componentes.
    objeto_imagen(&c[2],
                  "/Width 1 /Height 1 /BitsPerComponent 8 "
                  "/ColorSpace [/CalRGB << /WhitePoint [0.9505 1 1.089] >>]",
                  tres, sizeof tres);
    PdfDoc *d = abrir_pdf(c, 3);
    b_liberar(&c[0]);
    b_liberar(&c[1]);
    b_liberar(&c[2]);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f;
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR_IGUAL(f.n_decodifica, 2);
    liberar_fuente(&f);

    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 2), &f) == A_OK);
    COMPROBAR_IGUAL(f.n_decodifica, 8);
    COMPROBAR(f.espacio == IM_ESPACIO_CMYK);
    COMPROBAR_IGUAL(f.componentes, 4);
    liberar_fuente(&f);

    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 3), &f) == A_OK);
    COMPROBAR(f.espacio == IM_ESPACIO_RGB);
    COMPROBAR_IGUAL(f.componentes, 3);
    COMPROBAR_IGUAL(f.n_decodifica, 0);
    liberar_fuente(&f);
    pdf_cerrar(d);
}

static void prueba_rechazos(void) {
    static const uint8_t datos[1] = {0};
    Buf c[2] = {{0}, {0}};
    // Sin /Width.
    objeto_imagen(&c[0], "/Height 1 /BitsPerComponent 8 /ColorSpace /DeviceGray", datos,
                  sizeof datos);
    // Un lado que no cabe en 31 bits.
    objeto_imagen(&c[1],
                  "/Width 3000000000 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceGray",
                  datos, sizeof datos);
    PdfDoc *d = abrir_pdf(c, 2);
    b_liberar(&c[0]);
    b_liberar(&c[1]);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f;
    const PdfObj *im = imagen_de(d, 1);
    COMPROBAR(pdf_imagen_fuente(d, im, &f) == A_ERR_FORMATO);
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 2), &f) == A_ERR_LIMITE);
    COMPROBAR(pdf_imagen_fuente(d, pdf_catalogo(d), &f) == A_ERR_FORMATO);
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 99), &f) == A_ERR_FORMATO);
    COMPROBAR(pdf_imagen_fuente(d, im, NULL) == A_ERR_FORMATO);
    COMPROBAR(pdf_imagen_fuente(NULL, im, &f) == A_ERR_FORMATO);
    pdf_cerrar(d);
}

static void prueba_colores_y_mask_anidada(void) {
    static const uint8_t dos[2] = {255, 0};
    static const uint8_t labpx[3] = {255, 128, 128};
    static const uint8_t uno[1] = {0x80};
    Buf b = {0};
    size_t offs[10] = {0};
    b_texto(&b, "%PDF-1.4\n");
    offs[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    offs[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    offs[3] = b.n;
    b_texto(&b,
            "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] "
            "/Resources << /XObject << /Im1 4 0 R /Im2 6 0 R /Im3 7 0 R >> >> >>\nendobj\n");
    // /DeviceN 2 componentes con FunctionType 4: (a,b) -> (a, b, 1-a).
    const char *fn = "{ exch dup 1 exch sub 3 1 roll exch }";
    offs[5] = b.n;
    b_printf(&b,
             "5 0 obj\n<< /FunctionType 4 /Domain [0 1 0 1] /Range [0 1 0 1 0 1] "
             "/Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             strlen(fn), fn);
    offs[4] = b.n;
    b_printf(&b,
             "4 0 obj\n<< /Type /XObject /Subtype /Image /Width 1 /Height 1 "
             "/BitsPerComponent 8 /ColorSpace [/DeviceN [/A /B] /DeviceRGB 5 0 R] "
             "/Length %zu >>\nstream\n",
             sizeof dos);
    b_datos(&b, dos, sizeof dos);
    b_texto(&b, "\nendstream\nendobj\n");
    // /Lab sin /Decode debe sintetizar [0 100 amin amax bmin bmax].
    offs[6] = b.n;
    b_printf(&b,
             "6 0 obj\n<< /Type /XObject /Subtype /Image /Width 1 /Height 1 "
             "/BitsPerComponent 8 /ColorSpace [/Lab << /WhitePoint [0.9505 1 1.089] "
             "/Range [-50 50 -80 80] >>] /Length %zu >>\nstream\n",
             sizeof labpx);
    b_datos(&b, labpx, sizeof labpx);
    b_texto(&b, "\nendstream\nendobj\n");
    // /Mask con /SMask anidado hostil -> el /SMask interno se descarta.
    offs[8] = b.n;
    b_printf(&b,
             "8 0 obj\n<< /Type /XObject /Subtype /Image /Width 1 /Height 1 "
             "/BitsPerComponent 1 /ImageMask true /SMask 8 0 R /Length %zu >>\nstream\n",
             sizeof uno);
    b_datos(&b, uno, sizeof uno);
    b_texto(&b, "\nendstream\nendobj\n");
    offs[7] = b.n;
    b_printf(&b,
             "7 0 obj\n<< /Type /XObject /Subtype /Image /Width 1 /Height 1 "
             "/BitsPerComponent 8 /ColorSpace /DeviceGray /Mask 8 0 R /Length %zu >>\nstream\n",
             sizeof uno);
    b_datos(&b, uno, sizeof uno);
    b_texto(&b, "\nendstream\nendobj\n");
    size_t xr = b.n;
    b_texto(&b, "xref\n0 9\n0000000000 65535 f \n");
    for (int i = 1; i <= 8; i++) b_printf(&b, "%010zu 00000 n \n", offs[i]);
    b_printf(&b, "trailer\n<< /Size 9 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", xr);

    Temporal t;
    COMPROBAR(temporal_crear(&t, &b));
    b_liberar(&b);
    PdfDoc *d = NULL;
    COMPROBAR(pdf_abrir(t.ruta, &d) == A_OK && d != NULL);
    temporal_borrar(&t);
    if (!d) return;

    FuenteImagen f = {0};
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR_IGUAL(f.componentes, 2);
    COMPROBAR(f.color_convertir_fn != NULL);
    if (f.color_convertir_fn) {
        ImagenReducida im = {0};
        COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
        if (im.rgb) {
            COMPROBAR_IGUAL(im.rgb[0], 0);
            COMPROBAR_IGUAL(im.rgb[1], 255);
            COMPROBAR_IGUAL(im.rgb[2], 0);
        }
        imagen_reducida_liberar(&im);
    }
    liberar_fuente(&f);

    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 2), &f) == A_OK);
    COMPROBAR(f.color_convertir_fn != NULL);
    COMPROBAR_IGUAL(f.n_decodifica, 6);
    if (f.decodifica && f.n_decodifica == 6) {
        COMPROBAR(f.decodifica[0] == 0.0 && f.decodifica[1] == 100.0);
        COMPROBAR(f.decodifica[2] == -50.0 && f.decodifica[3] == 50.0);
        COMPROBAR(f.decodifica[4] == -80.0 && f.decodifica[5] == 80.0);
    }
    liberar_fuente(&f);

    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 3), &f) == A_OK);
    COMPROBAR(f.mascara_dura != NULL);
    if (f.mascara_dura) COMPROBAR(f.mascara_dura->smask == NULL);
    liberar_fuente(&f);

    pdf_cerrar(d);
}

// /Mask con /ColorSpace /DeviceGray 1-bit sin /ImageMask true (issue6621) y
// /SMask 1-bit (incluso con /ImageMask true espurio): polaridad suave 1=opaco, 0=transparente.
static void prueba_smask_1bit_y_mask_gray(void) {
    static const uint8_t rgb[6] = {200, 100, 50, 10, 20, 30};
    static const uint8_t bits[1] = {0x80};  // píxel 0 = bit 1 (opaco), píxel 1 = bit 0 (transparente)
    Buf c[4] = {{0}, {0}, {0}, {0}};
    // Im1: /Mask 5 0 R donde 5 0 obj tiene /ColorSpace /DeviceGray /BitsPerComponent 1 sin /ImageMask.
    objeto_imagen(&c[0],
                  "/Width 2 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceRGB "
                  "/Mask 5 0 R",
                  rgb, sizeof rgb);
    objeto_imagen(&c[1],
                  "/Width 2 /Height 1 /BitsPerComponent 1 /ColorSpace /DeviceGray",
                  bits, sizeof bits);
    // Im3: /SMask 7 0 R donde 7 0 obj es 1-bit y lleva /ImageMask true espurio.
    objeto_imagen(&c[2],
                  "/Width 2 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceRGB "
                  "/SMask 7 0 R",
                  rgb, sizeof rgb);
    objeto_imagen(&c[3],
                  "/Width 2 /Height 1 /BitsPerComponent 1 /ColorSpace /DeviceGray "
                  "/ImageMask true",
                  bits, sizeof bits);

    PdfDoc *d = abrir_pdf(c, 4);
    for (int i = 0; i < 4; i++) b_liberar(&c[i]);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f = {0};
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR(f.mascara_dura == NULL);
    COMPROBAR(f.smask != NULL);
    if (f.smask) {
        COMPROBAR_IGUAL(f.smask->mascara, 0);
        COMPROBAR_IGUAL(f.smask->bpc, 1);
        COMPROBAR_IGUAL(f.smask->componentes, 1);
        ImagenReducida im = {0};
        COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
        COMPROBAR(im.alfa != NULL);
        if (im.alfa) {
            COMPROBAR_IGUAL(im.alfa[0], 255);
            COMPROBAR_IGUAL(im.alfa[1], 0);
        }
        imagen_reducida_liberar(&im);
    }
    liberar_fuente(&f);

    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 3), &f) == A_OK);
    COMPROBAR(f.smask != NULL);
    if (f.smask) {
        COMPROBAR_IGUAL(f.smask->mascara, 0);
        COMPROBAR_IGUAL(f.smask->bpc, 1);
        ImagenReducida im = {0};
        COMPROBAR(imagen_decodificar(&f, 2, 1, &im) == A_OK);
        COMPROBAR(im.alfa != NULL);
        if (im.alfa) {
            COMPROBAR_IGUAL(im.alfa[0], 255);
            COMPROBAR_IGUAL(im.alfa[1], 0);
        }
        imagen_reducida_liberar(&im);
    }
    liberar_fuente(&f);

    pdf_cerrar(d);
}

static void prueba_smask_manda_y_matte(void) {
    static const uint8_t tinta[1] = {128};
    static const uint8_t sm[1] = {128};
    static const uint8_t mask_dura[1] = {0x00};
    Buf c[3] = {{0}, {0}, {0}};
    objeto_imagen(&c[0],
                  "/Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceGray "
                  "/SMask 5 0 R /Mask 6 0 R",
                  tinta, sizeof tinta);
    objeto_imagen(&c[1],
                  "/Width 1 /Height 1 /BitsPerComponent 8 /ColorSpace /DeviceGray "
                  "/Matte [0]",
                  sm, sizeof sm);
    objeto_imagen(&c[2],
                  "/Width 1 /Height 1 /BitsPerComponent 1 /ImageMask true",
                  mask_dura, sizeof mask_dura);

    PdfDoc *d = abrir_pdf(c, 3);
    for (int i = 0; i < 3; i++) b_liberar(&c[i]);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f = {0};
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    // /SMask presente: debe ignorarse /Mask (ISO 32000-1 Tabla 89 / §11.6.5.3).
    COMPROBAR(f.mascara_dura == NULL);
    COMPROBAR(f.smask != NULL);
    if (f.smask) {
        COMPROBAR(f.smask->matte != NULL && f.smask->n_matte == 1);
        if (f.smask->matte) COMPROBAR(f.smask->matte[0] == 0.0f);
    }
    liberar_fuente(&f);
    pdf_cerrar(d);
}

static void prueba_imagen_2x2_conserva_alto(void) {
    static const uint8_t datos[12] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12};
    Buf c[1] = {{0}};
    objeto_imagen(&c[0],
                  "/Width 2 /Height 2 /BitsPerComponent 8 /ColorSpace /DeviceRGB",
                  datos, sizeof datos);
    PdfDoc *d = abrir_pdf(c, 1);
    FuenteImagen f = {0};
    b_liberar(&c[0]);
    COMPROBAR(d != NULL);
    if (!d) return;
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR_IGUAL(f.ancho, 2);
    COMPROBAR_IGUAL(f.alto, 2);
    COMPROBAR(f.datos != NULL && f.n_datos == sizeof datos);
    COMPROBAR_IGUAL(f.bpc, 8);
    COMPROBAR_IGUAL(f.componentes, 3);
    liberar_fuente(&f);
    pdf_cerrar(d);
}

static void prueba_devicen_veinte_y_predictor(void) {
    // 1 fila de 8 píxeles, 20 componentes de 8 bits, predictor PNG 15 (fila tipo 1 = Sub).
    uint8_t crudo[1 + 8 * 20];
    memset(crudo, 0, sizeof crudo);
    crudo[0] = 1;  // Sub
    crudo[1] = 200;
    for (int k = 1; k < 20; k++) crudo[1 + k] = (uint8_t)k;
    Buf z = {0};
    zlib_almacenado(&z, crudo, sizeof crudo);

    const char *fn = "{ pop pop pop pop pop pop pop pop pop pop pop pop pop pop pop pop pop pop pop 0 0 }";
    Buf b = {0};
    size_t off[6] = {0};
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b,
            "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] "
            "/Resources << /XObject << /Im1 4 0 R >> >> >>\nendobj\n");
    off[4] = b.n;
    b_printf(&b,
             "4 0 obj\n<< /Type /XObject /Subtype /Image /Width 8 /Height 1 "
             "/BitsPerComponent 8 /ColorSpace [/DeviceN ["
             "/C0 /C1 /C2 /C3 /C4 /C5 /C6 /C7 /C8 /C9 "
             "/C10 /C11 /C12 /C13 /C14 /C15 /C16 /C17 /C18 /C19"
             "] /DeviceRGB 5 0 R] /Filter /FlateDecode "
             "/DecodeParms << /Predictor 15 /Colors 20 /BitsPerComponent 8 /Columns 8 >> "
             "/Length %zu >>\nstream\n",
             z.n);
    b_datos(&b, z.p, z.n);
    b_texto(&b, "\nendstream\nendobj\n");
    b_liberar(&z);
    off[5] = b.n;
    b_printf(&b,
             "5 0 obj\n<< /FunctionType 4 "
             "/Domain [0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 "
             "0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1 0 1] "
             "/Range [0 1 0 1 0 1] /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             strlen(fn), fn);
    xref_clasica(&b, off, 6);

    PdfDoc *d = abrir_buf(&b, "devicen_veinte");
    b_liberar(&b);
    COMPROBAR(d != NULL);
    if (!d) return;

    FuenteImagen f = {0};
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR_IGUAL(f.componentes, 20);
    COMPROBAR(f.color_convertir_fn != NULL);
    if (f.color_convertir_fn) {
        ImagenReducida im = {0};
        COMPROBAR(imagen_decodificar(&f, 8, 1, &im) == A_OK);
        if (im.rgb) {
            // Sub debe haber reconstruido los 8 píxeles a partir del primero (200, 0, 0).
            COMPROBAR_IGUAL(im.rgb[0], 200);
            COMPROBAR_IGUAL(im.rgb[1], 0);
            COMPROBAR_IGUAL(im.rgb[2], 0);
            COMPROBAR_IGUAL(im.rgb[7 * 3 + 0], 200);
            COMPROBAR_IGUAL(im.rgb[7 * 3 + 1], 0);
            COMPROBAR_IGUAL(im.rgb[7 * 3 + 2], 0);
        }
        imagen_reducida_liberar(&im);
    }
    liberar_fuente(&f);
    pdf_cerrar(d);
}

static void prueba_imagen_fuente_def(void) {
    static const uint8_t rgb128[3] = {128, 128, 128};
    static const uint8_t gris128[1] = {128};
    Buf b = {0};
    size_t off[8] = {0};
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b,
            "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 10 10] "
            "/Resources << /XObject << /Im1 4 0 R /Im2 5 0 R >> "
            "/ColorSpace << /DefaultGray 6 0 R /DefaultRGB 7 0 R >> >> >>\nendobj\n");
    off[4] = b.n;
    b_printf(&b,
             "4 0 obj\n<< /Type /XObject /Subtype /Image /Width 1 /Height 1 "
             "/BitsPerComponent 8 /ColorSpace /DeviceRGB /Length %zu >>\nstream\n",
             sizeof rgb128);
    b_datos(&b, rgb128, sizeof rgb128);
    b_texto(&b, "\nendstream\nendobj\n");
    off[5] = b.n;
    b_printf(&b,
             "5 0 obj\n<< /Type /XObject /Subtype /Image /Width 1 /Height 1 "
             "/BitsPerComponent 8 /Length %zu >>\nstream\n",
             sizeof gris128);
    b_datos(&b, gris128, sizeof gris128);
    b_texto(&b, "\nendstream\nendobj\n");
    off[6] = b.n;
    b_texto(&b,
            "6 0 obj\n[/CalGray << /WhitePoint [0.9505 1 1.089] /Gamma 2.2 >>]\nendobj\n");
    off[7] = b.n;
    b_texto(&b,
            "7 0 obj\n[/CalRGB << /WhitePoint [0.9505 1 1.089] /Gamma [2.2 2.2 2.2] >>]\nendobj\n");
    xref_clasica(&b, off, 8);

    PdfDoc *d = abrir_buf(&b, "imagen_fuente_def");
    b_liberar(&b);
    COMPROBAR(d != NULL);
    if (!d) return;

    PdfPagina *p = pdf_pagina(d, 1);
    const PdfObj *recursos = p ? pdf_pagina_recursos(p) : NULL;
    const PdfObj *cs_dic = recursos ? pdf_dict_get(recursos, "ColorSpace") : NULL;
    const PdfObj *const def_cs[3] = {
        cs_dic ? pdf_dict_get(cs_dic, "DefaultGray") : NULL,
        cs_dic ? pdf_dict_get(cs_dic, "DefaultRGB") : NULL,
        NULL,
    };
    if (p) pdf_pagina_libre(p);

    FuenteImagen f = {0};
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR(f.color_convertir_fn == NULL);
    liberar_fuente(&f);

    COMPROBAR(pdf_imagen_fuente_def(d, imagen_de(d, 1), &f, def_cs) == A_OK);
    COMPROBAR(f.color_convertir_fn != NULL);
    if (f.color_convertir_fn) {
        ImagenReducida im = {0};
        COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
        if (im.rgb) COMPROBAR(im.rgb[0] != 128);
        imagen_reducida_liberar(&im);
    }
    liberar_fuente(&f);

    COMPROBAR(pdf_imagen_fuente_def(d, imagen_de(d, 2), &f, def_cs) == A_OK);
    COMPROBAR(f.color_convertir_fn != NULL);
    if (f.color_convertir_fn) {
        ImagenReducida im = {0};
        COMPROBAR(imagen_decodificar(&f, 1, 1, &im) == A_OK);
        if (im.rgb) COMPROBAR(im.rgb[0] != 128);
        imagen_reducida_liberar(&im);
    }
    liberar_fuente(&f);

    pdf_cerrar(d);
}

static void prueba_jpx_decode_ignora(void) {
    // Codestream J2K mínimo de 1x1 gris de 8 bits (muestra = 128 -> coef 0).
    static const uint8_t j2k_1x1[82] = {
        0xFF, 0x4F,                                      // SOC
        0xFF, 0x51, 0x00, 0x29,                          // SIZ, Lsiz = 41
        0x00, 0x00,                                      // Rsiz
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,  // Xsiz, Ysiz
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // XOsiz, YOsiz
        0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,  // XTsiz, YTsiz
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,  // XTOsiz, YTOsiz
        0x00, 0x01,                                      // Csiz = 1
        0x07, 0x01, 0x01,                                // 8b unsigned, 1x1
        0xFF, 0x52, 0x00, 0x0C,                          // COD, Lcod = 12
        0x00, 0x00, 0x00, 0x01, 0x00,                    // Scod, prog, layers, mct
        0x00, 0x04, 0x04, 0x00, 0x01,                    // nl=0, 64x64, cbsty, 5-3
        0xFF, 0x5C, 0x00, 0x04, 0x40, 0x40,              // QCD: guard=2, expn=8
        0xFF, 0x90, 0x00, 0x0A, 0x00, 0x00,              // SOT, Lsot=10, Isot=0
        0x00, 0x00, 0x00, 0x0F, 0x00, 0x01,              // Psot=15, TPsot=0, TNsot=1
        0xFF, 0x93, 0x00,                                // SOD + paquete vacío
        0xFF, 0xD9,                                      // EOC
    };

    Buf cs[2] = {{0}, {0}};
    b_printf(&cs[0],
             "<< /Type /XObject /Subtype /Image /Width 1 /Height 1 "
             "/ColorSpace /DeviceGray /BitsPerComponent 8 /Filter /JPXDecode "
             "/Decode [1 0] /Length %zu >>\nstream\n",
             sizeof j2k_1x1);
    b_datos(&cs[0], j2k_1x1, sizeof j2k_1x1);
    b_texto(&cs[0], "\nendstream");

    b_printf(&cs[1],
             "<< /Type /XObject /Subtype /Image /Width 1 /Height 1 "
             "/ImageMask true /BitsPerComponent 1 /Filter /JPXDecode "
             "/Decode [1 0] /Length %zu >>\nstream\n",
             sizeof j2k_1x1);
    b_datos(&cs[1], j2k_1x1, sizeof j2k_1x1);
    b_texto(&cs[1], "\nendstream");

    PdfDoc *d = abrir_pdf(cs, 2);
    b_liberar(&cs[0]);
    b_liberar(&cs[1]);
    if (!d) return;

    FuenteImagen f = {0};
    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 1), &f) == A_OK);
    COMPROBAR(f.mascara == 0);
    COMPROBAR_IGUAL(f.n_decodifica, 0);
    COMPROBAR(f.decodifica == NULL);
    COMPROBAR(f.datos != NULL && f.n_datos == 1 && f.datos[0] == 128);
    liberar_fuente(&f);

    COMPROBAR(pdf_imagen_fuente(d, imagen_de(d, 2), &f) == A_OK);
    COMPROBAR(f.mascara == 1);
    COMPROBAR_IGUAL(f.n_decodifica, 2);
    liberar_fuente(&f);

    pdf_cerrar(d);
}

int main(void) {
    prueba_rgb_decode();
    prueba_indexed();
    prueba_paleta_larga();
    prueba_mascara();
    prueba_smask();
    prueba_mask_flujo();
    prueba_mask_clave();
    prueba_filtros();
    prueba_longitudes();
    prueba_rechazos();
    prueba_colores_y_mask_anidada();
    prueba_smask_1bit_y_mask_gray();
    prueba_smask_manda_y_matte();
    prueba_imagen_2x2_conserva_alto();
    prueba_devicen_veinte_y_predictor();
    prueba_imagen_fuente_def();
    prueba_jpx_decode_ignora();
    printf("%d comprobaciones, %d fallos\n", comprobaciones, fallos);
    return fallos ? 1 : 0;
}
