// Pruebas del núcleo del documento PDF de Anacleto.
//
// Se compilan y ejecutan con:
//   cc -std=c11 -Wall -Wextra -O2 -DANACLETO_PRUEBAS -I include -I src \
//      pruebas/test_pdf.c src/pdf.c src/inflar.c -o prueba_pdf
//   ./prueba_pdf
//
// ANACLETO_PRUEBAS baja el tope de descompresión de pdf.c, para poder probar
// que un flujo que se expande sin medida se corta sin gastar gigabytes.
//
// Los PDFs se construyen a mano en memoria (xref clásica, xref stream con
// object stream, cadena /Prev, startxref roto) y se escriben a un fichero
// temporal: pdf_abrir trabaja sobre rutas y con mmap. El contenido Flate se
// genera con bloques DEFLATE almacenados, que entiende cualquier inflador.

#define _POSIX_C_SOURCE 200809L

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "anacleto.h"
#include "inflar.h"
#include "pdf.h"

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

// ------------------------------------------------------------------ respaldo de inflar

// Si el enlace cae solo con pdf.o (sin inflar.o), esta definición débil evita
// el error de símbolo. Entiende flujos zlib de bloques almacenados, que es lo
// único que generan estas pruebas; con inflar.o enlazado manda el de verdad.

#if defined(__GNUC__) || defined(__clang__)
#define DEBIL __attribute__((weak))
#else
#define DEBIL
#endif

DEBIL ptrdiff_t inflar(const uint8_t *src, size_t n, uint8_t *dst, size_t cap, int crudo) {
    size_t i = 0, o = 0;
    if (!crudo) {
        if (n < 2) return -1;
        unsigned cmf = src[0], flg = src[1];
        if ((cmf & 0x0Fu) != 8 || ((cmf << 8) | flg) % 31 != 0) return -1;
        i = 2;
    }
    for (;;) {
        if (i + 5 > n) return -1;
        unsigned final = src[i] & 1u;
        unsigned tipo = (src[i] >> 1) & 3u;
        i++;
        if (tipo != 0) return -1;  // solo bloques almacenados
        unsigned len = src[i] | ((unsigned)src[i + 1] << 8);
        unsigned nlen = src[i + 2] | ((unsigned)src[i + 3] << 8);
        i += 4;
        if ((len ^ 0xFFFFu) != nlen) return -1;
        if (len > n - i || len > cap - o) return -1;
        memcpy(dst + o, src + i, len);
        i += len;
        o += len;
        if (final) break;
    }
    return (ptrdiff_t)o;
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

static void b_texto(Buf *b, const char *s) {
    b_datos(b, s, strlen(s));
}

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
    snprintf(t->ruta, sizeof t->ruta, "%s/anacleto_pdf_XXXXXX", dir);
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
        COMPROBAR(0, "no se pudo escribir el temporal de %s", que);
        return NULL;
    }
    PdfDoc *d = NULL;
    AEstado e = pdf_abrir(t.ruta, &d);
    temporal_borrar(&t);
    COMPROBAR(e == A_OK && d != NULL, "abre %s (%d)", que, (int)e);
    return d;
}

// ------------------------------------------------------------------ escritura de PDFs

// Tabla xref clásica con las entradas 0..n-1 (off[i] == 0: objeto libre) y un
// trailer al que se le puede añadir texto (por ejemplo " /Prev 123").
static void xref_clasica(Buf *b, const size_t *off, int n, const char *extra) {
    size_t inicio = b->n;
    b_texto(b, "xref\n0 ");
    b_printf(b, "%d\n", n);
    b_texto(b, "0000000000 65535 f \n");
    for (int i = 1; i < n; i++) {
        if (off[i]) b_printf(b, "%010zu 00000 n \n", off[i]);
        else b_texto(b, "0000000000 00000 f \n");
    }
    b_texto(b, "trailer\n<< /Size ");
    b_printf(b, "%d /Root 1 0 R%s >>\nstartxref\n%zu\n%%%%EOF\n", n, extra ? extra : "",
             inicio);
}

static uint32_t adler32(const uint8_t *p, size_t n) {
    uint32_t a = 1, b = 0;
    for (size_t i = 0; i < n; i++) {
        a = (a + p[i]) % 65521u;
        b = (b + a) % 65521u;
    }
    return (b << 16) | a;
}

// Flujo zlib con bloques DEFLATE almacenados: válido y trivial de decodificar.
static void zlib_almacenado(Buf *b, const uint8_t *p, size_t n) {
    const uint8_t cabecera[2] = {0x78, 0x01};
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

static void ascii85_codificar(Buf *b, const uint8_t *p, size_t n) {
    size_t i = 0;
    while (i + 4 <= n) {
        uint32_t v = ((uint32_t)p[i] << 24) | ((uint32_t)p[i + 1] << 16) |
                     ((uint32_t)p[i + 2] << 8) | p[i + 3];
        if (v == 0) {
            b_texto(b, "z");
        } else {
            char c[5];
            for (int k = 4; k >= 0; k--) {
                c[k] = (char)('!' + v % 85);
                v /= 85;
            }
            b_datos(b, c, 5);
        }
        i += 4;
    }
    size_t resto = n - i;
    if (resto) {
        uint32_t v = 0;
        for (size_t k = 0; k < 4; k++) v = (v << 8) | (k < resto ? p[i + k] : 0);
        char c[5];
        for (int k = 4; k >= 0; k--) {
            c[k] = (char)('!' + v % 85);
            v /= 85;
        }
        b_datos(b, c, resto + 1);
    }
    b_texto(b, "~>");
}

static void runlength_codificar(Buf *b, const uint8_t *p, size_t n) {
    size_t i = 0;
    while (i < n) {
        size_t j = i + 1;
        while (j < n && p[j] == p[i] && j - i < (size_t)128) j++;
        size_t rep = j - i;
        if (rep >= 2) {
            uint8_t cabecera[2] = {(uint8_t)(257 - rep), p[i]};
            b_datos(b, cabecera, 2);
            i = j;
        } else {
            size_t k = i;
            while (k < n && k - i < (size_t)128) {
                if (k + 1 < n && p[k] == p[k + 1]) break;
                k++;
            }
            if (k == i) k = i + 1;
            uint8_t cabecera = (uint8_t)(k - i - 1);
            b_datos(b, &cabecera, 1);
            b_datos(b, p + i, k - i);
            i = k;
        }
    }
    uint8_t fin = 128;
    b_datos(b, &fin, 1);
}

// ------------------------------------------------------------------ utilidades

static int inflar_disponible(void) {
    // Flujo zlib almacenado de "A": lo entienden el inflador real y el respaldo.
    Buf z = {0};
    zlib_almacenado(&z, (const uint8_t *)"A", 1);
    uint8_t salida[8];
    ptrdiff_t r = inflar(z.p, z.n, salida, sizeof salida, 0);
    b_liberar(&z);
    return r == 1 && salida[0] == 'A';
}

static size_t ultima_posicion(const Buf *b, const char *aguja) {
    size_t m = strlen(aguja);
    if (b->n < m) return SIZE_MAX;
    for (size_t i = b->n - m + 1; i > 0; i--) {
        if (memcmp(b->p + i - 1, aguja, m) == 0) return i - 1;
    }
    return SIZE_MAX;
}

// ------------------------------------------------------------------ xref clásica

static void prueba_xref_clasica(void) {
    Buf b = {0};
    size_t off[16] = {0};
    const char *contenido = "BT /F1 12 Tf (Hola) Tj ET";
    size_t largo = strlen(contenido);

    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 200 100] "
            "/Resources << /Fuente 5 0 R >> >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /Contents [4 0 R 6 0 R] /Rotate 90 >>\nendobj\n");
    off[4] = b.n;
    b_printf(&b, "4 0 obj\n<< /Length 10 0 R >>\nstream\n%s\nendstream\nendobj\n", contenido);
    off[5] = b.n;
    b_texto(&b,
            "5 0 obj\n<< /Cadena (a\\(b\\)\\\\c\\n) /Hex <48656C6C6F> /Impar <41424> "
            "/Nombre /A#20B /Verdadero true /Falso false /Nada null /Numero -12.5 "
            "/Array [1 2 3 4 0 R] >>\nendobj\n");
    off[6] = b.n;
    b_texto(&b, "6 0 obj\n<< /Length 1 >>\nstream\nQ\nendstream\nendobj\n");
    off[10] = b.n;
    b_printf(&b, "10 0 obj\n%zu\nendobj\n", largo);
    xref_clasica(&b, off, 11, "");

    PdfDoc *d = abrir_buf(&b, "xref clásica");
    if (d) {
        const PdfObj *cat = pdf_catalogo(d);
        COMPROBAR(cat && pdf_tipo(cat) == PDF_DIC, "catálogo");
        const PdfObj *tipo = pdf_dict_get(cat, "Type");
        COMPROBAR(tipo && strcmp(pdf_nombre(tipo), "Catalog") == 0, "tipo del catálogo");
        COMPROBAR(pdf_raiz_paginas(d) != NULL, "raíz de páginas");
        COMPROBAR(pdf_paginas(d) == 1, "una página");
        COMPROBAR(pdf_pagina(d, 0) == NULL, "la página 0 no existe (se cuenta desde 1)");

        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "página 1");
        if (p) {
            Rect caja = pdf_pagina_caja(p);
            COMPROBAR(caja.x0 == 0 && caja.y0 == 0 && caja.x1 == 200 && caja.y1 == 100,
                      "MediaBox (%g %g %g %g)", caja.x0, caja.y0, caja.x1, caja.y1);
            COMPROBAR(pdf_pagina_rotacion(p) == 90, "Rotate 90");
            COMPROBAR(pdf_pagina_userunit(p) == 1, "UserUnit por defecto");

            const PdfObj *recursos = pdf_pagina_recursos(p);
            COMPROBAR(recursos && pdf_tipo(recursos) == PDF_DIC, "recursos heredados");
            const PdfObj *fuente = pdf_dict_get(recursos, "Fuente");
            COMPROBAR(fuente && pdf_tipo(fuente) == PDF_DIC, "objeto 5 resuelto");

            size_t n = 0;
            const uint8_t *cad = pdf_cadena(pdf_dict_get(fuente, "Cadena"), &n);
            COMPROBAR(cad && n == 7 && memcmp(cad, "a(b)\\c\n", 7) == 0,
                      "cadena literal con escapes (%zu)", n);
            cad = pdf_cadena(pdf_dict_get(fuente, "Hex"), &n);
            COMPROBAR(cad && n == 5 && memcmp(cad, "Hello", 5) == 0, "cadena hexadecimal");
            cad = pdf_cadena(pdf_dict_get(fuente, "Impar"), &n);
            COMPROBAR(cad && n == 3 && memcmp(cad, "AB@", 3) == 0, "hexadecimal impar");
            const char *nn = pdf_nombre(pdf_dict_get(fuente, "Nombre"));
            COMPROBAR(nn && strcmp(nn, "A B") == 0, "nombre con #xx");
            COMPROBAR(pdf_bool(pdf_dict_get(fuente, "Verdadero"), 0) == 1, "true");
            COMPROBAR(pdf_bool(pdf_dict_get(fuente, "Falso"), 1) == 0, "false");
            COMPROBAR(pdf_tipo(pdf_dict_get(fuente, "Nada")) == PDF_NULL, "null");
            COMPROBAR(pdf_num(pdf_dict_get(fuente, "Numero"), 0) == -12.5, "número real");
            const PdfObj *arr = pdf_dict_get(fuente, "Array");
            COMPROBAR(pdf_array_len(arr) == 4, "array de 4");
            COMPROBAR(pdf_tipo(pdf_array_get(arr, 3)) == PDF_STREAM,
                      "el elemento 3 resuelve la referencia al flujo 4");
            COMPROBAR(pdf_array_get(arr, 4) == NULL, "array fuera de rango");
            COMPROBAR(pdf_array_get(arr, -1) == NULL, "array con índice negativo");
            COMPROBAR(pdf_dict_get(fuente, "NoExiste") == NULL, "clave que no está");
            // El iterador ve todas las entradas y el valor crudo que da
            // resuelve al mismo objeto que pdf_dict_get.
            int pares = 0;
            const char *clave = NULL;
            const PdfObj *valor = NULL;
            while (pdf_dict_en(fuente, pares, &clave, &valor)) {
                COMPROBAR(clave != NULL && valor != NULL, "pdf_dict_en: par %d", pares);
                if (!clave || !valor) break;
                COMPROBAR(pdf_resolver(d, valor) == pdf_dict_get(fuente, clave),
                          "pdf_dict_en: %s coincide con pdf_dict_get", clave);
                pares++;
            }
            COMPROBAR(pares == 9, "pdf_dict_en: recorrió las 9 entradas (%d)", pares);
            COMPROBAR(pdf_dict_en(fuente, pares, &clave, &valor) == 0 && clave == NULL &&
                          valor == NULL,
                      "pdf_dict_en: fuera de rango no toca las salidas");
            COMPROBAR(pdf_dict_en(NULL, 0, &clave, &valor) == 0, "pdf_dict_en(NULL)");

            size_t m = 0;
            uint8_t *datos = pdf_pagina_contenido(p, &m);
            COMPROBAR(datos != NULL, "contenido de la página");
            if (datos) {
                COMPROBAR(m == strlen(contenido) + 2, "longitud del contenido (%zu)", m);
                COMPROBAR(m == strlen(contenido) + 2 &&
                              memcmp(datos, contenido, strlen(contenido)) == 0 &&
                              datos[strlen(contenido)] == '\n' && datos[m - 1] == 'Q',
                          "contenido concatenado con salto de línea");
                free(datos);
            }
            pdf_pagina_libre(p);
        }
        COMPROBAR(pdf_pagina(d, 2) == NULL, "la página 2 no existe");
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// ------------------------------------------------------------------ xref stream + objstm

static void prueba_xref_stream_y_objstm(void) {
    Buf b = {0};
    size_t off[16] = {0};
    const char *contenido = "0 0 200 100 re f";

    b_texto(&b, "%PDF-1.5\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 300 200] "
            "/Resources 6 0 R >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /Contents 4 0 R >>\nendobj\n");

    Buf z = {0};
    zlib_almacenado(&z, (const uint8_t *)contenido, strlen(contenido));
    off[4] = b.n;
    b_printf(&b, "4 0 obj\n<< /Length %zu /Filter /FlateDecode >>\nstream\n", z.n);
    b_datos(&b, z.p, z.n);
    b_texto(&b, "\nendstream\nendobj\n");
    b_liberar(&z);

    // Object stream 5 con los objetos 6 (diccionario) y 7 (array).
    const char *o6 = "<< /Nombre /desde-stm /Siete 7 0 R /Cadena <414243> >>";
    const char *o7 = "[10 20 30]";
    char cabecera[64];
    snprintf(cabecera, sizeof cabecera, "6 0 7 %zu ", strlen(o6) + 1);
    size_t primero = strlen(cabecera);
    size_t largo_stm = primero + strlen(o6) + 1 + strlen(o7);
    off[5] = b.n;
    b_printf(&b, "5 0 obj\n<< /Type /ObjStm /N 2 /First %zu /Length %zu >>\nstream\n", primero,
             largo_stm);
    b_texto(&b, cabecera);
    b_texto(&b, o6);
    b_texto(&b, " ");
    b_texto(&b, o7);
    b_texto(&b, "\nendstream\nendobj\n");

    // Xref stream 8: W [1 2 1] e Index [0 9].
    size_t off8 = b.n;
    uint8_t entradas[9 * 4];
    memset(entradas, 0, sizeof entradas);
    for (int i = 1; i <= 5; i++) {
        entradas[i * 4] = 1;
        entradas[i * 4 + 1] = (uint8_t)(off[i] >> 8);
        entradas[i * 4 + 2] = (uint8_t)off[i];
    }
    entradas[6 * 4] = 2;  // objeto 6: object stream 5, índice 0
    entradas[6 * 4 + 2] = 5;
    entradas[7 * 4] = 2;  // objeto 7: object stream 5, índice 1
    entradas[7 * 4 + 2] = 5;
    entradas[7 * 4 + 3] = 1;
    entradas[8 * 4] = 1;  // el propio xref stream
    entradas[8 * 4 + 1] = (uint8_t)(off8 >> 8);
    entradas[8 * 4 + 2] = (uint8_t)off8;

    Buf zx = {0};
    zlib_almacenado(&zx, entradas, sizeof entradas);
    b_printf(&b,
             "8 0 obj\n<< /Type /XRef /Size 9 /W [1 2 1] /Index [0 9] /Root 1 0 R "
             "/Filter /FlateDecode /Length %zu >>\nstream\n",
             zx.n);
    b_datos(&b, zx.p, zx.n);
    b_texto(&b, "\nendstream\nendobj\nstartxref\n");
    b_printf(&b, "%zu\n%%%%EOF\n", off8);
    b_liberar(&zx);

    PdfDoc *d = abrir_buf(&b, "xref stream + object stream");
    if (d) {
        COMPROBAR(pdf_catalogo(d) != NULL, "catálogo desde xref stream");
        COMPROBAR(pdf_paginas(d) == 1, "una página con object streams");
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "página del object stream");
        if (p) {
            const PdfObj *recursos = pdf_pagina_recursos(p);
            COMPROBAR(recursos && pdf_tipo(recursos) == PDF_DIC, "recursos en object stream");
            const char *nstr = pdf_nombre(pdf_dict_get(recursos, "Nombre"));
            COMPROBAR(nstr && strcmp(nstr, "desde-stm") == 0,
                      "nombre leído del object stream");
            size_t n = 0;
            const uint8_t *cad = pdf_cadena(pdf_dict_get(recursos, "Cadena"), &n);
            COMPROBAR(cad && n == 3 && memcmp(cad, "ABC", 3) == 0, "cadena del object stream");
            const PdfObj *siete = pdf_dict_get(recursos, "Siete");
            COMPROBAR(pdf_array_len(siete) == 3 && pdf_num(pdf_array_get(siete, 2), 0) == 30,
                      "array leído del object stream");

            size_t m = 0;
            uint8_t *datos = pdf_pagina_contenido(p, &m);
            COMPROBAR(datos && m >= strlen(contenido) &&
                          memcmp(datos, contenido, strlen(contenido)) == 0,
                      "contenido Flate de la página");
            free(datos);
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// ------------------------------------------------------------------ herencia

static void prueba_herencia(void) {
    Buf b = {0};
    size_t off[16] = {0};
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R 5 0 R] /Count 3 /MediaBox [0 0 600 800] "
            "/Rotate 90 /UserUnit 2 /Resources << /X 1 >> >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b,
            "3 0 obj\n<< /Type /Pages /Kids [4 0 R 6 0 R] /CropBox [50 50 400 400] "
            "/Rotate 180 /Parent 2 0 R >>\nendobj\n");
    off[4] = b.n;
    b_texto(&b, "4 0 obj\n<< /Type /Page /Parent 3 0 R >>\nendobj\n");
    off[5] = b.n;
    b_texto(&b,
            "5 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [10 20 110 220] "
            "/Rotate -90 >>\nendobj\n");
    off[6] = b.n;
    b_texto(&b, "6 0 obj\n<< /Type /Page /Parent 3 0 R /CropBox [0 0 9999 9999] >>\nendobj\n");
    xref_clasica(&b, off, 7, "");

    PdfDoc *d = abrir_buf(&b, "herencia");
    if (d) {
        COMPROBAR(pdf_paginas(d) == 3, "tres páginas anidadas");
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "página 1 (4)");
        if (p) {
            Rect caja = pdf_pagina_caja(p);
            COMPROBAR(caja.x0 == 100 && caja.y0 == 100 && caja.x1 == 800 && caja.y1 == 800,
                      "página 1: CropBox ∩ MediaBox por UserUnit (%g %g %g %g)", caja.x0,
                      caja.y0, caja.x1, caja.y1);
            COMPROBAR(pdf_pagina_rotacion(p) == 180, "página 1: Rotate heredado del nodo");
            COMPROBAR(pdf_pagina_userunit(p) == 2, "página 1: UserUnit heredado");
            COMPROBAR(pdf_pagina_recursos(p) != NULL, "página 1: recursos heredados");
            pdf_pagina_libre(p);
        }
        p = pdf_pagina(d, 2);
        COMPROBAR(p != NULL, "página 2 (6)");
        if (p) {
            Rect caja = pdf_pagina_caja(p);
            COMPROBAR(caja.x0 == 0 && caja.y0 == 0 && caja.x1 == 1200 && caja.y1 == 1600,
                      "página 2: CropBox propia enorme se recorta a MediaBox");
            COMPROBAR(pdf_pagina_rotacion(p) == 180, "página 2: rotación heredada");
            pdf_pagina_libre(p);
        }
        p = pdf_pagina(d, 3);
        COMPROBAR(p != NULL, "página 3 (5)");
        if (p) {
            Rect caja = pdf_pagina_caja(p);
            // Su /Parent es la raíz, no el nodo 3: no hereda la CropBox del
            // subárbol hermano, así que la caja es su MediaBox por /UserUnit.
            COMPROBAR(caja.x0 == 20 && caja.y0 == 40 && caja.x1 == 220 && caja.y1 == 440,
                      "página 3: sin CropBox en su cadena, MediaBox por UserUnit (%g %g %g %g)",
                      caja.x0, caja.y0, caja.x1, caja.y1);
            COMPROBAR(pdf_pagina_rotacion(p) == 270, "página 3: -90 se normaliza a 270");
            pdf_pagina_libre(p);
        }
        COMPROBAR(pdf_pagina(d, 4) == NULL, "no hay página 4");
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// ------------------------------------------------------------------ filtros

// PDF de una página cuyo contenido es `datos` con los filtros indicados.
static int contenido_con_filtro(const uint8_t *datos, size_t n, const char *filtros,
                                uint8_t **salida, size_t *n_salida) {
    Buf b = {0};
    size_t off[8] = {0};
    *salida = NULL;
    *n_salida = 0;
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 100 100] "
            ">>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /Contents 4 0 R >>\nendobj\n");
    off[4] = b.n;
    b_texto(&b, "4 0 obj\n<< ");
    b_texto(&b, filtros);
    b_printf(&b, " /Length %zu >>\nstream\n", n);
    b_datos(&b, datos, n);
    b_texto(&b, "\nendstream\nendobj\n");
    xref_clasica(&b, off, 5, "");

    PdfDoc *d = abrir_buf(&b, "filtro");
    int bien = 0;
    if (d) {
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "página del PDF de filtro");
        if (p) {
            *salida = pdf_pagina_contenido(p, n_salida);
            bien = *salida != NULL;
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
    return bien;
}

#ifdef ANACLETO_PRUEBAS
// Escribe un código LZW con el ancho de bits indicado, MSB primero.
static void lzw_escribir(Buf *b, uint32_t *acumulado, int *n_bits, int codigo, int bits) {
    *acumulado = (*acumulado << bits) | (uint32_t)codigo;
    *n_bits += bits;
    while (*n_bits >= 8) {
        uint8_t byte = (uint8_t)(*acumulado >> (*n_bits - 8));
        b_datos(b, &byte, 1);
        *n_bits -= 8;
    }
    *acumulado &= (1u << *n_bits) - 1;
}

// Bomba LZW: tras limpiar, los códigos 258, 259, ... alargan la entrada del
// diccionario un byte por código, así que la salida crece de forma cuadrática.
// Se corta a 2 MiB: con el tope de pdf.c debe dar error mucho antes, y sin él
// la prueba falla pero no llega a agotar la memoria.
static void lzw_bomba(Buf *b) {
    uint32_t acumulado = 0;
    int n_bits = 0;
    int bits = 9, limite = 511;
    size_t salida = 0;
    lzw_escribir(b, &acumulado, &n_bits, 256, bits);  // limpiar tabla
    lzw_escribir(b, &acumulado, &n_bits, 'A', bits);
    for (int codigo = 258; codigo < 4096 && salida < ((size_t)2 << 20); codigo++) {
        lzw_escribir(b, &acumulado, &n_bits, codigo, bits);
        salida += (size_t)(codigo - 256);  // longitud de la entrada emitida
        int siguiente = codigo + 1;
        if (bits < 12 && siguiente == limite) {  // /EarlyChange 1, como el lector
            bits++;
            limite = (1 << bits) - 1;
        }
    }
    if (n_bits > 0) {
        uint8_t byte = (uint8_t)(acumulado << (8 - n_bits));
        b_datos(b, &byte, 1);
    }
}
#endif  // ANACLETO_PRUEBAS

static void prueba_filtros(void) {
    size_t n = 0;
    uint8_t *s = NULL;

    // ASCIIHexDecode
    if (contenido_con_filtro((const uint8_t *)"48656C6C6F>", 11, "/Filter /ASCIIHexDecode",
                             &s, &n)) {
        COMPROBAR(n == 5 && memcmp(s, "Hello", 5) == 0, "ASCIIHex (%zu)", n);
        free(s);
    }

    // ASCII85Decode
    {
        Buf a85 = {0};
        const char *mensaje = "Hola mundo";
        ascii85_codificar(&a85, (const uint8_t *)mensaje, strlen(mensaje));
        if (contenido_con_filtro(a85.p, a85.n, "/Filter /ASCII85Decode", &s, &n)) {
            COMPROBAR(n == strlen(mensaje) && memcmp(s, mensaje, n) == 0, "ASCII85 (%zu)", n);
            free(s);
        }
        b_liberar(&a85);
    }

    // RunLengthDecode
    {
        Buf rl = {0};
        const uint8_t repeticiones[] = {'A', 'A', 'A', 'A', 'A', 'B'};
        runlength_codificar(&rl, repeticiones, sizeof repeticiones);
        if (contenido_con_filtro(rl.p, rl.n, "/Filter /RunLengthDecode", &s, &n)) {
            COMPROBAR(n == sizeof repeticiones && memcmp(s, repeticiones, n) == 0,
                      "RunLength (%zu)", n);
            free(s);
        }
        b_liberar(&rl);
    }

    // LZWDecode: limpiar (256), 'A' (65), fin (257), en códigos de 9 bits.
    {
        static const uint8_t lzw[] = {0x80, 0x10, 0x60, 0x20};
        if (contenido_con_filtro(lzw, sizeof lzw, "/Filter /LZWDecode", &s, &n)) {
            COMPROBAR(n == 1 && s[0] == 'A', "LZW (%zu)", n);
            free(s);
        }
    }

#ifdef ANACLETO_PRUEBAS
    // LZW con expansión desmedida: el tope lo corta (contenido vacío) en vez de
    // reservar memoria sin fin.
    {
        Buf bomba = {0};
        lzw_bomba(&bomba);
        int abre = contenido_con_filtro(bomba.p, bomba.n, "/Filter /LZWDecode", &s, &n);
        COMPROBAR(abre, "la bomba LZW no tumba el proceso");
        COMPROBAR(n == 0, "la bomba LZW se corta en el tope (%zu bytes)", n);
        free(s);
        b_liberar(&bomba);
    }
#endif  // ANACLETO_PRUEBAS

    // FlateDecode simple
    {
        Buf z = {0};
        const char *mensaje = "Hola";
        zlib_almacenado(&z, (const uint8_t *)mensaje, strlen(mensaje));
        if (contenido_con_filtro(z.p, z.n, "/Filter /FlateDecode", &s, &n)) {
            COMPROBAR(n == strlen(mensaje) && memcmp(s, mensaje, n) == 0, "Flate (%zu)", n);
            free(s);
        }
        b_liberar(&z);
    }

    // Predictor PNG (Up): fila 1 tal cual y fila 2 con la anterior sumada.
    {
        Buf z = {0};
        const uint8_t filas[] = {0, 'a', 'b', 'c', 'd', 2, 1, 1, 1, 1};
        zlib_almacenado(&z, filas, sizeof filas);
        if (contenido_con_filtro(
                z.p, z.n,
                "/Filter /FlateDecode /DecodeParms << /Predictor 12 /Columns 4 >>", &s, &n)) {
            COMPROBAR(n == 8 && memcmp(s, "abcdbcde", 8) == 0, "predictor PNG (%zu)", n);
            free(s);
        }
        b_liberar(&z);
    }

    // Predictor TIFF: cada muestra suma la anterior de su fila.
    {
        Buf z = {0};
        const uint8_t filas[] = {10, 5, 5};
        zlib_almacenado(&z, filas, sizeof filas);
        if (contenido_con_filtro(
                z.p, z.n,
                "/Filter /FlateDecode /DecodeParms << /Predictor 2 /Columns 3 >>", &s, &n)) {
            COMPROBAR(n == 3 && s[0] == 10 && s[1] == 15 && s[2] == 20, "predictor TIFF (%zu)",
                      n);
            free(s);
        }
        b_liberar(&z);
    }

    // Cadena de filtros: primero ASCIIHex y luego Flate.
    {
        Buf z = {0};
        const char *mensaje = "encadenado";
        zlib_almacenado(&z, (const uint8_t *)mensaje, strlen(mensaje));
        static const char digitos[] = "0123456789ABCDEF";
        Buf hex = {0};
        for (size_t i = 0; i < z.n; i++) {
            char par[2] = {digitos[z.p[i] >> 4], digitos[z.p[i] & 15]};
            b_datos(&hex, par, 2);
        }
        b_texto(&hex, ">");
        if (contenido_con_filtro(hex.p, hex.n, "/Filter [/ASCIIHexDecode /FlateDecode]", &s,
                                 &n)) {
            COMPROBAR(n == strlen(mensaje) && memcmp(s, mensaje, n) == 0,
                      "cadena de filtros (%zu)", n);
            free(s);
        }
        b_liberar(&z);
        b_liberar(&hex);
    }

    // Filtro de imagen ya codificada: se devuelve en bruto.
    {
        const uint8_t jpeg[] = {0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10};
        if (contenido_con_filtro(jpeg, sizeof jpeg, "/Filter /DCTDecode", &s, &n)) {
            COMPROBAR(n == sizeof jpeg && memcmp(s, jpeg, n) == 0, "DCT en bruto (%zu)", n);
            free(s);
        }
    }

    // CCITTFaxDecode G4 (T.6): 8x4 con modos H, V(+2/+1/0/-1), Pass y EOFB.
    {
        static const uint8_t g4[] = {0x26, 0xB4, 0x37, 0x4A, 0x30, 0x01, 0x00, 0x10};
        static const uint8_t esperado[] = {0x1F, 0xCF, 0x9F, 0xFF};
        if (contenido_con_filtro(
                g4, sizeof g4,
                "/Filter /CCITTFaxDecode /DecodeParms << /K -1 /Columns 8 /Rows 4 >>",
                &s, &n)) {
            COMPROBAR(n == sizeof esperado && memcmp(s, esperado, sizeof esperado) == 0,
                      "CCITT G4 (%zu)", n);
            free(s);
        }
    }
}

// ------------------------------------------------------------------ /Prev

static void prueba_prev(void) {
    Buf b = {0};
    size_t off[8] = {0};
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 100 100] "
            ">>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /Resources 4 0 R >>\nendobj\n");
    off[4] = b.n;
    b_texto(&b, "4 0 obj\n<< /Valor 1 >>\nendobj\n");

    // Primera sección xref.
    size_t xref1 = b.n;
    b_texto(&b, "xref\n0 5\n");
    b_texto(&b, "0000000000 65535 f \n");
    for (int i = 1; i < 5; i++) b_printf(&b, "%010zu 00000 n \n", off[i]);
    b_texto(&b, "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n");
    b_printf(&b, "%zu\n%%%%EOF\n", xref1);

    // Actualización incremental: el objeto 4 cambia y la nueva xref encadena /Prev.
    size_t off4b = b.n;
    b_texto(&b, "4 0 obj\n<< /Valor 2 >>\nendobj\n");
    size_t xref2 = b.n;
    b_texto(&b, "xref\n4 1\n");
    b_printf(&b, "%010zu 00000 n \n", off4b);
    b_texto(&b, "trailer\n<< /Size 5 /Root 1 0 R /Prev ");
    b_printf(&b, "%zu >>\nstartxref\n%zu\n%%%%EOF\n", xref1, xref2);

    PdfDoc *d = abrir_buf(&b, "cadena /Prev");
    if (d) {
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "página con /Prev");
        if (p) {
            const PdfObj *recursos = pdf_pagina_recursos(p);
            COMPROBAR(pdf_num(pdf_dict_get(recursos, "Valor"), 0) == 2,
                      "la sección nueva manda sobre la vieja");
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// ------------------------------------------------------------------ reparación

static void prueba_reparacion(void) {
    Buf b = {0};
    size_t off[8] = {0};
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 100 100] "
            ">>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R >>\nendobj\n");
    xref_clasica(&b, off, 4, "");

    // startxref apunta fuera del fichero: la tabla no sirve, pero los objetos y
    // el trailer están ahí y la reparación los encuentra.
    size_t pos = ultima_posicion(&b, "startxref");
    COMPROBAR(pos != SIZE_MAX, "marca startxref en el PDF de prueba");
    if (pos != SIZE_MAX) {
        b.n = pos + strlen("startxref");
        b_texto(&b, "\n999999999\n%%EOF\n");
    }

    PdfDoc *d = abrir_buf(&b, "startxref roto");
    if (d) {
        COMPROBAR(pdf_catalogo(d) != NULL, "catálogo tras reparar");
        COMPROBAR(pdf_paginas(d) == 1, "página tras reparar");
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// Sin /Root en el trailer, la reparación encuentra el catálogo por /Catalog.
static void prueba_reparacion_catalogo(void) {
    Buf b = {0};
    size_t off[8] = {0};
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [] /Count 0 >>\nendobj\n");
    size_t xref = b.n;
    b_texto(&b, "xref\n0 3\n0000000000 65535 f \n");
    b_printf(&b, "%010zu 00000 n \n%010zu 00000 n \n", off[1], off[2]);
    b_texto(&b, "trailer\n<< /Size 3 >>\nstartxref\n");
    b_printf(&b, "%zu\n%%%%EOF\n", xref);

    PdfDoc *d = abrir_buf(&b, "sin /Root");
    if (d) {
        COMPROBAR(pdf_catalogo(d) != NULL, "la reparación encuentra /Catalog");
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// ------------------------------------------------------------------ cabecera desplazada y longitud mala

static void prueba_cabecera_desplazada(void) {
    Buf original = {0};
    size_t off[8] = {0};
    b_texto(&original, "%PDF-1.4\n");
    off[1] = original.n;
    b_texto(&original, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = original.n;
    b_texto(&original,
             "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 100 100] "
             ">>\nendobj\n");
    off[3] = original.n;
    b_texto(&original, "3 0 obj\n<< /Type /Page /Parent 2 0 R >>\nendobj\n");
    xref_clasica(&original, off, 4, "");

    // Basura delante del %PDF-: los desplazamientos del fichero siguen siendo
    // los antiguos, así que el lector tiene que probar también offset+cabecera.
    Buf b = {0};
    b_texto(&b, "basura\n");
    b_datos(&b, original.p, original.n);

    PdfDoc *d = abrir_buf(&b, "cabecera desplazada");
    if (d) {
        COMPROBAR(pdf_catalogo(d) != NULL, "catálogo con cabecera desplazada");
        COMPROBAR(pdf_paginas(d) == 1, "página con cabecera desplazada");
        pdf_cerrar(d);
    }
    b_liberar(&original);
    b_liberar(&b);
}

static void prueba_longitud_mala(void) {
    Buf b = {0};
    size_t off[8] = {0};
    const char *texto = "Hola";
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 10 10] "
            ">>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /Contents 4 0 R >>\nendobj\n");
    off[4] = b.n;
    // /Length miente (3): el lector debe buscar endstream y recortar el salto.
    b_texto(&b, "4 0 obj\n<< /Length 3 >>\nstream\n");
    b_texto(&b, texto);
    b_texto(&b, "\nendstream\nendobj\n");
    xref_clasica(&b, off, 5, "");

    PdfDoc *d = abrir_buf(&b, "longitud mala");
    if (d) {
        PdfPagina *p = pdf_pagina(d, 1);
        if (p) {
            size_t n = 0;
            uint8_t *datos = pdf_pagina_contenido(p, &n);
            COMPROBAR(datos && n == strlen(texto) && memcmp(datos, texto, n) == 0,
                      "con /Length malo se busca endstream (%zu)", n);
            free(datos);
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// ------------------------------------------------------------------ referencias imposibles

// Un 0 0 R dentro de un array vale null: no debe descartar el array ni el
// objeto que lo contiene.
static void prueba_referencia_invalida(void) {
    Buf b = {0};
    size_t off[8] = {0};
    const char *contenido = "0 0 10 10 re f";
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [0 0 R 3 0 R] /Count 1 "
            "/MediaBox [0 0 10 10] >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /Contents [0 0 R 4 0 R] >>\nendobj\n");
    off[4] = b.n;
    b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             strlen(contenido), contenido);
    xref_clasica(&b, off, 5, "");

    PdfDoc *d = abrir_buf(&b, "referencia inválida");
    if (d) {
        COMPROBAR(pdf_paginas(d) == 1, "0 0 R en /Kids no impide contar la página");
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "página con 0 0 R en /Kids");
        if (p) {
            size_t n = 0;
            uint8_t *datos = pdf_pagina_contenido(p, &n);
            COMPROBAR(datos && n == strlen(contenido) && memcmp(datos, contenido, n) == 0,
                      "0 0 R en /Contents no descarta el resto (%zu)", n);
            free(datos);
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// ------------------------------------------------------------------ índice y descenso

// Introspección de pdf.c en modo prueba: no forma parte de pdf.h.
size_t pdf_pruebas_objetos(const PdfDoc *d);
int pdf_pruebas_indice(const PdfDoc *d);
int pdf_pruebas_herencia(const PdfDoc *d);
int pdf_pruebas_descenso(const PdfDoc *d);
void pdf_pruebas_sin_indice(PdfDoc *d);

// Cadena de páginas como el infinito: el nodo k tiene /Kids [página k,
// nodo k+1] y nodos y páginas viven repartidos en object streams, así que
// localizar una página decodifica muchos streams.
#define PRUEBA_PAGINAS 2000
#define PRUEBA_STM_NODOS 20
#define PRUEBA_STM_PAGS 10

typedef struct {
    int num;
    char valor[160];
} ObjetoPrueba;

static void escribir_objstm(Buf *b, size_t *off, int num, const ObjetoPrueba *objs, int n) {
    Buf cab = {0}, datos = {0}, todo = {0}, z = {0};
    for (int i = 0; i < n; i++) {
        b_printf(&cab, "%d %zu ", objs[i].num, datos.n);
        b_texto(&datos, objs[i].valor);
        b_texto(&datos, " ");
    }
    b_datos(&todo, cab.p, cab.n);
    b_datos(&todo, datos.p, datos.n);
    zlib_almacenado(&z, todo.p, todo.n);
    *off = b->n;
    b_printf(b,
             "%d 0 obj\n<< /Type /ObjStm /N %d /First %zu /Length %zu /Filter /FlateDecode "
             ">>\nstream\n",
             num, n, cab.n, z.n);
    b_datos(b, z.p, z.n);
    b_texto(b, "\nendstream\nendobj\n");
    b_liberar(&cab);
    b_liberar(&datos);
    b_liberar(&todo);
    b_liberar(&z);
}

// Escribe el PDF de la cadena: catálogo 1, nodo k = 2+k, página k = 2+N+k y
// los object streams al final, con xref stream. La cadena lleva atributos
// heredables: la raíz fija /Rotate 90 y /Resources, cada 250 nodos hay un
// /MediaBox y el nodo 1900 un /UserUnit; cada 10 páginas la página no tiene
// /MediaBox propio y lo hereda. Si `xref_mentirosa` es un número de objeto, su
// entrada de la xref apunta a un stream que no lo contiene; si `parent_falso`
// es una página, su /Parent apunta a la raíz.
static void cadena_pdf(Buf *b, int xref_mentirosa, int parent_falso) {
    enum {
        N = PRUEBA_PAGINAS,
        STM0 = 2 * N + 3,
        N_STM = PRUEBA_STM_NODOS + PRUEBA_STM_PAGS,
        XREF = STM0 + N_STM,
        TOTAL = XREF + 1,
    };
    typedef struct {
        uint8_t tipo;
        uint32_t a, b;
    } Entrada;
    size_t off[TOTAL];
    Entrada ent[TOTAL];
    memset(off, 0, sizeof off);
    memset(ent, 0, sizeof ent);

    b_texto(b, "%PDF-1.5\n");
    off[1] = b->n;
    ent[1] = (Entrada){1, (uint32_t)b->n, 0};
    b_texto(b, "1 0 obj\n<< /Type /Catalog /Pages 3 0 R >>\nendobj\n");

    for (int s = 0; s < PRUEBA_STM_NODOS; s++) {
        ObjetoPrueba objs[N / PRUEBA_STM_NODOS];
        int n = 0;
        for (int k = 1; k <= N; k++) {
            if ((k - 1) % PRUEBA_STM_NODOS != s) continue;
            objs[n].num = 2 + k;
            char extra[96] = "";
            if (k == 1) snprintf(extra, sizeof extra, " /Rotate 90 /Resources << /X 1 >>");
            if (k % 250 == 0)
                snprintf(extra + strlen(extra), sizeof extra - strlen(extra),
                         " /MediaBox [0 0 %d %d]", 1000 + k, 1000 + k);
            if (k == 1900)
                snprintf(extra + strlen(extra), sizeof extra - strlen(extra), " /UserUnit 2");
            // El nodo raíz (k = 1, objeto 3) no tiene /Parent; el resto cuelga
            // del nodo anterior (objeto k + 1), como exige ISO 32000.
            if (k > 1)
                snprintf(extra + strlen(extra), sizeof extra - strlen(extra),
                         " /Parent %d 0 R", k + 1);
            if (k < N)
                snprintf(objs[n].valor, sizeof objs[n].valor,
                         "<< /Type /Pages /Kids [%d 0 R %d 0 R] /Count %d%s >>", 2 + N + k,
                         2 + k + 1, N - k + 1, extra);
            else
                snprintf(objs[n].valor, sizeof objs[n].valor,
                         "<< /Type /Pages /Kids [%d 0 R] /Count 1%s >>", 2 + N + k, extra);
            n++;
        }
        int numstm = STM0 + s;
        escribir_objstm(b, &off[numstm], numstm, objs, n);
        ent[numstm] = (Entrada){1, (uint32_t)off[numstm], 0};
        for (int i = 0; i < n; i++)
            ent[objs[i].num] = (Entrada){2, (uint32_t)numstm, (uint32_t)i};
    }
    for (int s = 0; s < PRUEBA_STM_PAGS; s++) {
        ObjetoPrueba objs[N / PRUEBA_STM_PAGS];
        int n = 0;
        for (int k = 1; k <= N; k++) {
            if ((k - 1) % PRUEBA_STM_PAGS != s) continue;
            objs[n].num = 2 + N + k;
            int parent = parent_falso == k ? 3 : 2 + k;  // 3 es el nodo raíz
            if (k % 10 == 0 && k >= 250)
                snprintf(objs[n].valor, sizeof objs[n].valor,
                         "<< /Type /Page /Parent %d 0 R >>", parent);
            else
                snprintf(objs[n].valor, sizeof objs[n].valor,
                         "<< /Type /Page /Parent %d 0 R /MediaBox [0 0 %d %d] >>", parent, k, k);
            n++;
        }
        int numstm = STM0 + PRUEBA_STM_NODOS + s;
        escribir_objstm(b, &off[numstm], numstm, objs, n);
        ent[numstm] = (Entrada){1, (uint32_t)off[numstm], 0};
        for (int i = 0; i < n; i++)
            ent[objs[i].num] = (Entrada){2, (uint32_t)numstm, (uint32_t)i};
    }

    off[XREF] = b->n;
    ent[XREF] = (Entrada){1, (uint32_t)b->n, 0};
    if (xref_mentirosa > 0 && xref_mentirosa < TOTAL)
        ent[xref_mentirosa] = (Entrada){2, STM0, 0};
    Buf datos = {0};
    for (int i = 0; i < TOTAL; i++) {
        uint8_t fila[7] = {
            ent[i].tipo,
            (uint8_t)(ent[i].a >> 24),
            (uint8_t)(ent[i].a >> 16),
            (uint8_t)(ent[i].a >> 8),
            (uint8_t)ent[i].a,
            (uint8_t)(ent[i].b >> 8),
            (uint8_t)ent[i].b,
        };
        b_datos(&datos, fila, sizeof fila);
    }
    Buf z = {0};
    zlib_almacenado(&z, datos.p, datos.n);
    b_printf(b,
             "%d 0 obj\n<< /Type /XRef /Size %d /W [1 4 2] /Root 1 0 R /Filter /FlateDecode "
             "/Length %zu >>\nstream\n",
             XREF, TOTAL, z.n);
    b_datos(b, z.p, z.n);
    b_texto(b, "\nendstream\nendobj\nstartxref\n");
    b_printf(b, "%zu\n%%%%EOF\n", off[XREF]);
    b_liberar(&datos);
    b_liberar(&z);
}

static int caja_es(const PdfPagina *p, int valor) {
    Rect caja = pdf_pagina_caja(p);
    return caja.x0 == 0 && caja.y0 == 0 && caja.x1 == valor && caja.y1 == valor;
}

// Caja esperada de la página k de la cadena: su /MediaBox propio salvo cada 10
// páginas (desde la 250), que hereda el del nodo múltiplo de 250 más cercano;
// desde la 1900 se duplica por el /UserUnit del nodo 1900.
static int caja_esperada(int k) {
    int v = (k % 10 || k < 250) ? k : 1000 + (k - k % 250);
    if (k >= 1900) v *= 2;
    return v;
}

static void prueba_indice_paginas(void) {
    Buf b = {0};
    cadena_pdf(&b, 0, 0);

    // 1. Pedir la última: el índice plano responde sin materializar el árbol
    //    ni subir la cadena /Parent.
    PdfDoc *d = abrir_buf(&b, "cadena de páginas");
    if (d) {
        PdfPagina *p = pdf_pagina(d, PRUEBA_PAGINAS);
        COMPROBAR(p != NULL, "la última página de la cadena");
        if (p) {
            COMPROBAR(caja_es(p, caja_esperada(PRUEBA_PAGINAS)), "caja de la última página (%g)",
                      pdf_pagina_caja(p).x1);
            COMPROBAR(pdf_pagina_rotacion(p) == 90, "rotación heredada de la raíz");
            COMPROBAR(pdf_pagina_userunit(p) == 2, "UserUnit heredado del nodo 1900");
            COMPROBAR(pdf_pagina_recursos(p) != NULL, "recursos heredados de la raíz");
            pdf_pagina_libre(p);
        }
        COMPROBAR(pdf_pruebas_indice(d) == 1, "el índice plano se construyó");
        COMPROBAR(pdf_pruebas_herencia(d) == 1, "el índice guarda la herencia");
        size_t objetos = pdf_pruebas_objetos(d);
        COMPROBAR(objetos < 400, "no se materializa el árbol entero (%zu objetos)", objetos);
        COMPROBAR(pdf_paginas(d) == PRUEBA_PAGINAS, "total con el índice");
        p = pdf_pagina(d, 777);
        COMPROBAR(p != NULL, "página 777 por el índice");
        if (p) {
            COMPROBAR(caja_es(p, caja_esperada(777)), "caja de la página 777");
            COMPROBAR(pdf_pagina_userunit(p) == 1, "sin UserUnit antes del nodo 1900");
            pdf_pagina_libre(p);
        }
        COMPROBAR(pdf_pagina(d, PRUEBA_PAGINAS + 1) == NULL,
                  "no hay página más allá del total");
        pdf_cerrar(d);
    }

    // 2. Sin índice: el recorrido normal, reanudado por la caché de descenso,
    //    da las mismas páginas y la misma herencia.
    d = abrir_buf(&b, "cadena sin índice");
    if (d) {
        pdf_pruebas_sin_indice(d);
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "página 1 sin índice");
        if (p) {
            COMPROBAR(caja_es(p, caja_esperada(1)), "caja de la página 1");
            COMPROBAR(pdf_pagina_rotacion(p) == 90, "rotación de la página 1");
            pdf_pagina_libre(p);
        }
        COMPROBAR(pdf_pruebas_descenso(d) == 1, "el descenso queda en la página 1");
        p = pdf_pagina(d, 300);
        COMPROBAR(p != NULL, "página 300 sin índice");
        if (p) {
            COMPROBAR(caja_es(p, caja_esperada(300)), "caja de la página 300");
            pdf_pagina_libre(p);
        }
        COMPROBAR(pdf_pruebas_descenso(d) == 300, "el descenso continúa hasta la 300");
        p = pdf_pagina(d, 1500);
        COMPROBAR(p != NULL, "página 1500 con el descenso reanudado");
        if (p) {
            COMPROBAR(caja_es(p, caja_esperada(1500)), "caja de la página 1500");
            COMPROBAR(pdf_pagina_userunit(p) == 1, "sin UserUnit en la página 1500");
            pdf_pagina_libre(p);
        }
        COMPROBAR(pdf_paginas(d) == PRUEBA_PAGINAS, "total con el recorrido normal");
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// Si el /Parent de una página no es el que se usó al indexarla, se recorre la
// cadena normal: la página 1999 solo hereda el /UserUnit del nodo 1900 por la
// cadena real, así que con el /Parent torcido no lo recibe.
static void prueba_herencia_parent_falso(void) {
    Buf b = {0};
    cadena_pdf(&b, 0, 1999);
    PdfDoc *d = abrir_buf(&b, "parent torcido");
    if (d) {
        PdfPagina *p = pdf_pagina(d, 1999);
        COMPROBAR(p != NULL, "página 1999 con /Parent torcido");
        if (p) {
            COMPROBAR(caja_es(p, 1999), "sin /UserUnit heredado por la cadena rota (%g)",
                      pdf_pagina_caja(p).x1);
            COMPROBAR(pdf_pagina_userunit(p) == 1, "UserUnit no viene del índice");
            COMPROBAR(pdf_pagina_rotacion(p) == 90, "rotación desde la raíz");
            pdf_pagina_libre(p);
        }
        COMPROBAR(pdf_pruebas_herencia(d) == 1, "el índice sí tiene herencia");
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// Con la xref mintiendo (un nodo apunta a un object stream que no lo contiene),
// el índice se descarta y manda el recorrido normal, que pierde ese nodo.
static void prueba_indice_descartado(void) {
    Buf b = {0};
    cadena_pdf(&b, 100, 0);  // objeto 100 = nodo 98
    PdfDoc *d = abrir_buf(&b, "xref mentirosa");
    if (d) {
        int n = pdf_paginas(d);
        COMPROBAR(n == 97, "la cadena se corta en el nodo con la xref mentirosa (%d)", n);
        COMPROBAR(pdf_pruebas_indice(d) == 0, "el índice no se usa si la xref no cuadra");
        PdfPagina *p = pdf_pagina(d, 97);
        COMPROBAR(p != NULL, "la última página alcanzable");
        if (p) pdf_pagina_libre(p);
        COMPROBAR(pdf_pagina(d, 98) == NULL, "detrás del corte no hay páginas");
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// Un subárbol compartido no se cuenta dos veces al reanudar el descenso: el
// conjunto de nodos vistos viaja con la caché.
static void prueba_descenso_repetido(void) {
    Buf b = {0};
    size_t off[9] = {0};
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R 5 0 R 3 0 R] /Count 3 >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Pages /Kids [6 0 R 7 0 R] /Count 2 >>\nendobj\n");
    off[5] = b.n;
    b_texto(&b, "5 0 obj\n<< /Type /Pages /Kids [8 0 R] /Count 1 >>\nendobj\n");
    off[6] = b.n;
    b_texto(&b, "6 0 obj\n<< /Type /Page /MediaBox [0 0 10 10] >>\nendobj\n");
    off[7] = b.n;
    b_texto(&b, "7 0 obj\n<< /Type /Page /MediaBox [0 0 20 20] >>\nendobj\n");
    off[8] = b.n;
    b_texto(&b, "8 0 obj\n<< /Type /Page /MediaBox [0 0 30 30] >>\nendobj\n");
    xref_clasica(&b, off, 9, "");

    PdfDoc *d = abrir_buf(&b, "subárbol compartido");
    if (d) {
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "página 1 del subárbol compartido");
        if (p) pdf_pagina_libre(p);
        p = pdf_pagina(d, 2);
        COMPROBAR(p != NULL, "página 2 del subárbol compartido");
        if (p) pdf_pagina_libre(p);
        p = pdf_pagina(d, 3);
        COMPROBAR(p != NULL, "página 3 del subárbol compartido");
        if (p) {
            COMPROBAR(caja_es(p, 30), "la página 3 es la del nodo 5");
            pdf_pagina_libre(p);
        }
        COMPROBAR(pdf_pagina(d, 4) == NULL, "el subárbol repetido no cuenta dos veces");
        COMPROBAR(pdf_paginas(d) == 3, "tres páginas contadas");
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// ------------------------------------------------------------------ errores

static void prueba_errores(void) {
    PdfDoc *d = (PdfDoc *)1;
    COMPROBAR(pdf_abrir("no-existe-este-fichero.pdf", &d) == A_ERR_IO && d == NULL,
              "un fichero que no existe da A_ERR_IO");
    COMPROBAR(pdf_abrir(NULL, &d) == A_ERR_FORMATO, "ruta NULL");
    COMPROBAR(pdf_abrir("no-existe-este-fichero.pdf", NULL) == A_ERR_FORMATO, "doc NULL");

    Buf b = {0};
    b_texto(&b, "esto no es un PDF\n");
    Temporal t = {0};
    if (temporal_crear(&t, &b)) {
        d = NULL;
        COMPROBAR(pdf_abrir(t.ruta, &d) == A_ERR_FORMATO && d == NULL,
                  "la basura no abre como PDF");
        temporal_borrar(&t);
    }
    b_liberar(&b);

    pdf_cerrar(NULL);
    pdf_pagina_libre(NULL);
    COMPROBAR(pdf_tipo(NULL) == PDF_NULL, "pdf_tipo(NULL)");
    COMPROBAR(pdf_num(NULL, 7) == 7, "pdf_num(NULL)");
    COMPROBAR(pdf_bool(NULL, 1) == 1, "pdf_bool(NULL)");
    COMPROBAR(pdf_nombre(NULL) == NULL, "pdf_nombre(NULL)");
    COMPROBAR(pdf_cadena(NULL, NULL) == NULL, "pdf_cadena(NULL)");
    COMPROBAR(pdf_array_len(NULL) == 0, "pdf_array_len(NULL)");
    COMPROBAR(pdf_array_get(NULL, 0) == NULL, "pdf_array_get(NULL)");
    COMPROBAR(pdf_dict_get(NULL, "X") == NULL, "pdf_dict_get(NULL)");
    COMPROBAR(pdf_stream(NULL, NULL) == NULL, "pdf_stream(NULL)");
    COMPROBAR(pdf_resolver(NULL, NULL) == NULL, "pdf_resolver(NULL)");
    COMPROBAR(pdf_paginas(NULL) == 0, "pdf_paginas(NULL)");
    COMPROBAR(pdf_pagina(NULL, 1) == NULL, "pdf_pagina(NULL)");
    COMPROBAR(pdf_catalogo(NULL) == NULL, "pdf_catalogo(NULL)");
    COMPROBAR(pdf_raiz_paginas(NULL) == NULL, "pdf_raiz_paginas(NULL)");
}

static void construir_pdf_objstm_paralelo(Buf *b, int n_stms, int omitir_ultimo) {
    // 1: Catalog, 2: Pages raiz, 3..2+n_stms: ObjStm, 3+n_stms..2+2*n_stms: Page,
    // 3+2*n_stms..2+3*n_stms: Outlines ruido, 3+3*n_stms: XRef stream.
    int base_pag = 3 + n_stms;
    int base_out = base_pag + n_stms;
    int obj_xref = base_out + n_stms;
    int n_objs = obj_xref + 1;
    size_t *off = calloc((size_t)n_objs, sizeof *off);
    if (!off) return;

    b_texto(b, "%PDF-1.5\n");
    off[1] = b->n;
    b_texto(b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b->n;
    b_texto(b, "2 0 obj\n<< /Type /Pages /MediaBox [0 0 200 100] /Kids [");
    // Orden barajado (reverso) para probar que indice_recorrer respeta /Kids.
    for (int i = n_stms - 1; i >= 0; i--)
        b_printf(b, "%d 0 R ", base_pag + i);
    b_printf(b, "] /Count %d >>\nendobj\n", n_stms);

    for (int i = 0; i < n_stms; i++) {
        char o_pag[96], o_out[96], cab[64], cuerpo[256];
        int pnum = base_pag + i;
        int onum = base_out + i;
        snprintf(o_pag, sizeof o_pag, "<< /Type /Page /Parent 2 0 R >>");
        snprintf(o_out, sizeof o_out, "<< /Title (M%d) >>", i);
        int cnt = (omitir_ultimo && i == n_stms - 1) ? 1 : 2;
        if (cnt == 2) {
            snprintf(cab, sizeof cab, "%d 0 %d %zu ", pnum, onum, strlen(o_pag) + 1);
            snprintf(cuerpo, sizeof cuerpo, "%s%s %s", cab, o_pag, o_out);
        } else {
            snprintf(cab, sizeof cab, "%d 0 ", pnum);
            snprintf(cuerpo, sizeof cuerpo, "%s%s", cab, o_pag);
        }
        size_t first = strlen(cab);
        Buf z = {0};
        zlib_almacenado(&z, (const uint8_t *)cuerpo, strlen(cuerpo));
        off[3 + i] = b->n;
        b_printf(b, "%d 0 obj\n<< /Type /ObjStm /N %d /First %zu /Filter /FlateDecode "
                    "/Length %zu >>\nstream\n",
                 3 + i, cnt, first, z.n);
        b_datos(b, z.p, z.n);
        b_texto(b, "\nendstream\nendobj\n");
        b_liberar(&z);
    }

    size_t off_xref = b->n;
    off[obj_xref] = off_xref;
    uint8_t *entradas = calloc((size_t)n_objs * 5u, 1);
    if (!entradas) {
        free(off);
        return;
    }
    for (int i = 1; i <= 2 + n_stms; i++) {
        entradas[i * 5] = 1;
        entradas[i * 5 + 1] = (uint8_t)(off[i] >> 16);
        entradas[i * 5 + 2] = (uint8_t)(off[i] >> 8);
        entradas[i * 5 + 3] = (uint8_t)off[i];
    }
    for (int i = 0; i < n_stms; i++) {
        int pnum = base_pag + i;
        int onum = base_out + i;
        entradas[pnum * 5] = 2;
        entradas[pnum * 5 + 3] = (uint8_t)(3 + i);
        entradas[pnum * 5 + 4] = 0;
        entradas[onum * 5] = 2;
        entradas[onum * 5 + 3] = (uint8_t)(3 + i);
        entradas[onum * 5 + 4] = 1;
    }
    entradas[obj_xref * 5] = 1;
    entradas[obj_xref * 5 + 1] = (uint8_t)(off_xref >> 16);
    entradas[obj_xref * 5 + 2] = (uint8_t)(off_xref >> 8);
    entradas[obj_xref * 5 + 3] = (uint8_t)off_xref;

    b_printf(b, "%d 0 obj\n<< /Type /XRef /Size %d /Root 1 0 R /W [1 3 1] "
                "/Index [0 %d] /Length %zu >>\nstream\n",
             obj_xref, n_objs, n_objs, (size_t)n_objs * 5u);
    b_datos(b, entradas, (size_t)n_objs * 5u);
    b_printf(b, "\nendstream\nendobj\nstartxref\n%zu\n%%%%EOF\n", off_xref);
    free(entradas);
    free(off);
}

static void prueba_indice_objstm_paralelo(void) {
    if (!inflar_disponible()) return;
    Buf b = {0};
    construir_pdf_objstm_paralelo(&b, 70, 0);
    PdfDoc *d = abrir_buf(&b, "70 ObjStm paralelo");
    if (d) {
        // Abrir una página que obliga a recorrer los 70 ObjStm cruza el umbral y
        // construye el índice paralelo (PdfDoc con /Kids en orden inverso).
        PdfPagina *p = pdf_pagina(d, 70);
        COMPROBAR(pdf_paginas(d) == 70, "indice paralelo: 70 páginas (%d)", pdf_paginas(d));
        COMPROBAR(p != NULL, "indice paralelo: abre página 70");
        if (p) {
            Rect c = pdf_pagina_caja(p);
            COMPROBAR(c.x1 == 200 && c.y1 == 100,
                      "indice paralelo: MediaBox heredada (%g %g)", c.x1, c.y1);
            pdf_pagina_libre(p);
        }
        COMPROBAR(pdf_pruebas_indice(d) == 1, "indice paralelo: usa el índice");
        pdf_cerrar(d);
    }
    b_liberar(&b);

    Buf bm = {0};
    construir_pdf_objstm_paralelo(&bm, 70, 1);
    PdfDoc *dm = abrir_buf(&bm, "70 ObjStm con entrada faltante");
    if (dm) {
        // Al faltar un objeto tipo 2 en el último ObjStm, total_tipo2 descarta el índice.
        PdfPagina *pm = pdf_pagina(dm, 70);
        if (pm) pdf_pagina_libre(pm);
        COMPROBAR(pdf_paginas(dm) == 70, "indice paralelo faltante: cuenta 70 páginas");
        COMPROBAR(pdf_pruebas_indice(dm) == 0,
                  "indice paralelo: rechaza ObjStm con objeto comprimido faltante");
        pdf_cerrar(dm);
    }
    b_liberar(&bm);
}

// Regresion de objstm_doce: una entrada de un object stream es un array con
// cientos de miles de diccionarios vacios. No debe instanciarse entera (y menos
// retenerla en la arena): el presupuesto de nodos la rechaza y deshace lo
// parseado, sin romper el resto de objetos del mismo stream.
static void prueba_objstm_entrada_gigante(void) {
    if (!inflar_disponible()) return;
    enum { TAM_XREF = 12 };  // objetos 0..11
    Buf b = {0};
    size_t off[TAM_XREF] = {0};

    b_texto(&b, "%PDF-1.5\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 200] "
                "/Resources << /G 10 0 R /P 11 0 R >> >>\nendobj\n");

    // Objeto 10: un array gigante de diccionarios vacios. El 11 es un dict
    // pequeno en el mismo object stream.
    const size_t VACIOS = 60000;  // > PDF_OBJSTM_OBJ_NODOS_MAX (50000 en pruebas)
    Buf cuerpo = {0};
    b_texto(&cuerpo, "[");
    for (size_t i = 0; i < VACIOS; i++)
        b_datos(&cuerpo, (const uint8_t *)"<<>>", 4);
    b_texto(&cuerpo, "]");

    char cab[160];
    int cab_n = snprintf(cab, sizeof cab, "10 0 11 %zu ", cuerpo.n);
    COMPROBAR(cab_n > 0 && (size_t)cab_n < sizeof cab, "cabecera ObjStm gigante");
    size_t primero = (size_t)cab_n;

    Buf stm = {0};
    b_datos(&stm, cab, (size_t)cab_n);
    b_datos(&stm, cuerpo.p, cuerpo.n);
    b_texto(&stm, "<< /Clave (bien) >>");
    b_liberar(&cuerpo);

    Buf z = {0};
    zlib_almacenado(&z, stm.p, stm.n);
    off[5] = b.n;
    b_printf(&b,
              "5 0 obj\n<< /Type /ObjStm /N 2 /First %zu /Length %zu /Filter /FlateDecode >>\nstream\n",
              primero, z.n);
    b_datos(&b, z.p, z.n);
    b_texto(&b, "\nendstream\nendobj\n");
    b_liberar(&z);
    b_liberar(&stm);

    // Xref stream 6 con W [1 4 2]: 7 bytes por entrada.
    size_t off6 = b.n;
    off[6] = off6;
    uint8_t filas[TAM_XREF * 7];
    memset(filas, 0, sizeof filas);
    for (int k = 1; k <= 6; k++) {
        if (k == 4) continue;  // el 4 queda libre
        filas[k * 7] = 1;
        size_t o = off[k];
        filas[k * 7 + 1] = (uint8_t)(o >> 24);
        filas[k * 7 + 2] = (uint8_t)(o >> 16);
        filas[k * 7 + 3] = (uint8_t)(o >> 8);
        filas[k * 7 + 4] = (uint8_t)o;
    }
    // Objetos 10 (indice 0) y 11 (indice 1), comprimidos en el ObjStm 5.
    filas[10 * 7] = 2;
    filas[10 * 7 + 4] = 5;
    filas[11 * 7] = 2;
    filas[11 * 7 + 4] = 5;
    filas[11 * 7 + 6] = 1;

    Buf zx = {0};
    zlib_almacenado(&zx, filas, sizeof filas);
    b_printf(&b,
              "6 0 obj\n<< /Type /XRef /Size %d /Index [0 %d] /W [1 4 2] "
              "/Root 1 0 R /Length %zu /Filter /FlateDecode >>\nstream\n",
              TAM_XREF, TAM_XREF, zx.n);
    b_datos(&b, zx.p, zx.n);
    b_texto(&b, "\nendstream\nendobj\nstartxref\n");
    b_printf(&b, "%zu\n%%%%EOF\n", off6);
    b_liberar(&zx);

    PdfDoc *d = abrir_buf(&b, "objstm entrada gigante");
    if (d) {
        COMPROBAR(pdf_paginas(d) == 1, "objstm gigante: una pagina");
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "objstm gigante: abre la pagina");
        if (p) {
            const PdfObj *rec = pdf_pagina_recursos(p);
            COMPROBAR(rec != NULL, "objstm gigante: recursos de pagina");
            if (rec) {
                const PdfObj *g = pdf_dict_get(rec, "G");
                COMPROBAR(g == NULL, "objstm gigante: el objeto bomba se rechaza");
                const PdfObj *peq = pdf_dict_get(rec, "P");
                COMPROBAR(peq != NULL, "objstm gigante: el objeto vecino sigue disponible");
                if (peq) {
                    size_t cn = 0;
                    const uint8_t *cv = pdf_cadena(pdf_dict_get(peq, "Clave"), &cn);
                    COMPROBAR(cv && cn == 4 && memcmp(cv, "bien", 4) == 0,
                              "objstm gigante: clave del objeto vecino (%zu)", cn);
                }
                COMPROBAR(pdf_dict_get(rec, "G") == NULL,
                          "objstm gigante: reintentar no deja estado sucio");
            }
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

static void prueba_reparacion_pages(void) {
    // El catálogo (1 0 obj) sí está en la xref, pero /Pages (2 0 obj) tiene
    // un desplazamiento corrupto (4294967295): pdf_abrir debe reparar igual.
    Buf b = {0};
    size_t offs[5] = {0};
    b_texto(&b, "%PDF-1.7\n");
    offs[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    offs[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    offs[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 100] /Contents 4 0 R >>\nendobj\n");
    offs[4] = b.n;
    b_texto(&b, "4 0 obj\n<< /Length 0 >>\nstream\nendstream\nendobj\n");
    size_t xr = b.n;
    b_printf(&b,
             "xref\n0 5\n"
             "0000000000 65535 f \n"
             "%010zu 00000 n \n"
             "4294967295 00000 n \n"
             "%010zu 00000 n \n"
             "%010zu 00000 n \n"
             "trailer\n<< /Size 5 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
             offs[1], offs[3], offs[4], xr);
    PdfDoc *d = abrir_buf(&b, "reparacion pages");
    if (d) {
        COMPROBAR(pdf_paginas(d) == 1, "reparacion pages: 1 página (%d)", pdf_paginas(d));
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "reparacion pages: abre página 1");
        if (p) pdf_pagina_libre(p);
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

static void prueba_ccitt_api_y_xref_desplazado(void) {
    // API pública pdf_decodificar_ccitt: G4 con eob=0/1 y negro1=0/1.
    static const uint8_t g4[] = {0x26, 0xB4, 0x37, 0x4A, 0x30, 0x01, 0x00, 0x10};
    static const uint8_t esperado[] = {0x1F, 0xCF, 0x9F, 0xFF};
    uint8_t *out = NULL;
    size_t out_n = 0;
    COMPROBAR(pdf_decodificar_ccitt(g4, sizeof g4, -1, 8, 4, 0, 0, 0, 1, &out, &out_n) == 1,
              "ccitt_api G4 eob=1");
    COMPROBAR(out_n == sizeof esperado && memcmp(out, esperado, sizeof esperado) == 0,
              "ccitt_api G4 bytes");
    free(out);
    out = NULL;
    COMPROBAR(pdf_decodificar_ccitt(g4, sizeof g4, -1, 8, 4, 1, 0, 0, 0, &out, &out_n) == 1,
              "ccitt_api G4 negro1=1 eob=0");
    COMPROBAR(out_n == 4 && out[0] == (uint8_t)~esperado[0] && out[3] == (uint8_t)~esperado[3],
              "ccitt_api G4 invertido");
    free(out);
    // G3 2D (K=1): fila 0 con EOL + tag=1 (1D, 8 blancos), fila 1 con EOL + tag=0 (2D, V0 x1 -> 8 blancos).
    // EOL = 000000000001, tag=1, blanco(8)=10011, EOL, tag=0, V(0)=1 -> 00000000 00011100 11000000 00000101
    static const uint8_t g3_2d[] = {0x00, 0x1C, 0xC0, 0x05};
    out = NULL;
    COMPROBAR(pdf_decodificar_ccitt(g3_2d, sizeof g3_2d, 1, 8, 2, 0, 0, 0, 0, &out, &out_n) == 1,
              "ccitt_api G3 2D K=1");
    COMPROBAR(out_n == 2 && out[0] == 0xFF && out[1] == 0xFF, "ccitt_api G3 2D 2 filas blancas (%zu)",
              out_n);
    free(out);

    // Fax hostil 80000x80000 G4 con 10000 bytes 0xFF: se rechaza por tope anti-bomba.
    {
        uint8_t *bomba = a_malloc(10000);
        COMPROBAR(bomba != NULL, "ccitt_bomba alloc");
        if (bomba) {
            memset(bomba, 0xFF, 10000);
            out = NULL;
            out_n = 0;
            int r = pdf_decodificar_ccitt(bomba, 10000, -1, 80000, 80000, 0, 0, 0, 1,
                                          &out, &out_n);
            COMPROBAR(r == 0 && out == NULL && out_n == 0,
                      "ccitt_bomba 80000x80000 rechazado (r=%d out_n=%zu)", r, out_n);
            free(out);
            free(bomba);
        }
    }

    // Xref clásica desplazada en 1 ("xref 1 4" con "0000000000 65535 f" y luego obj 1).
    Buf b = {0};
    size_t offs[4] = {0};
    b_texto(&b, "%%PDF-1.4\n");
    offs[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    offs[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    offs[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] >>\nendobj\n");
    size_t xr = b.n;
    b_printf(&b,
             "xref\n1 4\n"
             "0000000000 65535 f \n"
             "%010zu 00000 n \n"
             "%010zu 00000 n \n"
             "%010zu 00000 n \n"
             "trailer\n<< /Size 4 /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
             offs[1], offs[2], offs[3], xr);
    PdfDoc *d = abrir_buf(&b, "xref desplazada");
    if (d) {
        COMPROBAR(pdf_paginas(d) == 1, "xref desplazada: 1 página (%d)", pdf_paginas(d));
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "xref desplazada: página 1");
        if (p) pdf_pagina_libre(p);
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// El helper con consumo: además de decodificar, dice cuántos bytes del búfer
// pertenecen al CCITT, para que la imagen inline no trague un « EI » que va
// dentro de los datos ni se coma el EI verdadero.
static void prueba_ccitt_con_fin(void) {
    // Dos filas blancas de 8 px en G3 1D: cada fila es el código blanco 8
    // ("10011"). 10 bits en 2 bytes: 10011100 11000000.
    static const uint8_t g3_filas[] = {0x9C, 0xC0};
    uint8_t buf[sizeof g3_filas + 4];
    memcpy(buf, g3_filas, sizeof g3_filas);
    memcpy(buf + sizeof g3_filas, " EI ", 4);

    uint8_t *out = NULL;
    size_t out_n = 99, cons = 99;
    int rc = pdf_decodificar_ccitt_con_fin(buf, sizeof buf, 0, 8, 2, 0, 0, 0, 0,
                                          &out, &out_n, &cons);
    COMPROBAR(rc == 1, "ccitt_fin G3 dos filas (rc=%d)", rc);
    COMPROBAR(out_n == 2, "ccitt_fin out_n=2 (%zu)", out_n);
    COMPROBAR(out && out[0] == 0xFF && out[1] == 0xFF,
              "ccitt_fin filas blancas invertidas");
    COMPROBAR(cons == sizeof g3_filas, "ccitt_fin consumido exacto (%zu)", cons);
    COMPROBAR(cons == 2 && buf[cons] == ' ' && buf[cons + 1] == 'E' &&
                  buf[cons + 2] == 'I' && buf[cons + 3] == ' ',
              "ccitt_fin a partir del consumo esta el EI");
    free(out);

    // RTC de G3: las dos filas seguidas de seis EOL (72 bits): 82 bits -> 11 bytes.
    {
        char bits[160];
        strcpy(bits, "10011" "10011");
        for (int i = 0; i < 6; i++) strcat(bits, "000000000001");
        uint8_t crudo[16] = {0};
        for (size_t i = 0; bits[i]; i++)
            if (bits[i] == '1') crudo[i >> 3] |= (uint8_t)(0x80u >> (i & 7));
        uint8_t todo[20];
        memcpy(todo, crudo, 11);
        memcpy(todo + 11, " EI ", 4);
        out = NULL;
        out_n = 0;
        cons = 99;
        rc = pdf_decodificar_ccitt_con_fin(todo, 15, 0, 8, 0, 0, 0, 0, 1,
                                           &out, &out_n, &cons);
        COMPROBAR(rc == 1 && out_n == 2, "ccitt_fin RTC: dos filas (rc=%d n=%zu)", rc, out_n);
        COMPROBAR(cons == 11, "ccitt_fin RTC consumido=11 (%zu)", cons);
        free(out);
    }

    // EOFB de G4: dos filas blancas (dos bits "1") y los dos EOL: 26 bits -> 4 bytes.
    {
        const char *bits = "11" "000000000001" "000000000001";
        uint8_t crudo[8] = {0};
        for (size_t i = 0; bits[i]; i++)
            if (bits[i] == '1') crudo[i >> 3] |= (uint8_t)(0x80u >> (i & 7));
        uint8_t todo[12];
        memcpy(todo, crudo, 4);
        memcpy(todo + 4, " EI ", 4);
        out = NULL;
        out_n = 0;
        cons = 99;
        rc = pdf_decodificar_ccitt_con_fin(todo, 8, -1, 8, 0, 0, 0, 0, 1,
                                           &out, &out_n, &cons);
        COMPROBAR(rc == 1 && out_n == 2, "ccitt_fin EOFB G4: dos filas (rc=%d n=%zu)", rc, out_n);
        COMPROBAR(cons == 4, "ccitt_fin EOFB consumido=4 (%zu)", cons);
        free(out);
    }

    // consumido puede ser NULL: el wrapper clasico delega exactamente asi.
    out = NULL;
    out_n = 0;
    COMPROBAR(pdf_decodificar_ccitt_con_fin(g3_filas, sizeof g3_filas, 0, 8, 2, 0, 0, 0, 0,
                                            &out, &out_n, NULL) == 1,
              "ccitt_fin tolera consumido NULL");
    free(out);

    // Guardas de argumentos y fuente vacia.
    cons = 99;
    COMPROBAR(pdf_decodificar_ccitt_con_fin(NULL, 4, 0, 8, 1, 0, 0, 0, 0,
                                            &out, &out_n, &cons) == 0 && cons == 0,
              "ccitt_fin rechaza src NULL con n>0");
    COMPROBAR(pdf_decodificar_ccitt_con_fin(g3_filas, 2, 0, 8, 1, 0, 0, 0, 0,
                                            NULL, &out_n, &cons) == 0,
              "ccitt_fin rechaza out NULL");
    out = NULL;
    out_n = 77;
    cons = 77;
    rc = pdf_decodificar_ccitt_con_fin(NULL, 0, 0, 8, 1, 0, 0, 0, 0,
                                       &out, &out_n, &cons);
    COMPROBAR(rc == 1 && out == NULL && out_n == 0 && cons == 0,
              "ccitt_fin fuente vacia: exito sin bytes");

    // Datos truncados: no lee fuera del bufer y el consumo cabe en n.
    {
        static const uint8_t trozo[] = {0x9C};
        out = NULL;
        out_n = 0;
        cons = 99;
        rc = pdf_decodificar_ccitt_con_fin(trozo, sizeof trozo, 0, 8, 2, 0, 0, 0, 0,
                                           &out, &out_n, &cons);
        COMPROBAR(cons <= sizeof trozo, "ccitt_fin truncado: consumido dentro (%zu)", cons);
        if (rc == 1) free(out);
    }
}

static void prueba_encrypt_corrupto(void) {
    // Como PDFBOX-4352-0: el trailer apunta a /Encrypt 5 0 R, pero el objeto 5
    // está corrupto ("E<" en lugar de "<<") y no forma un diccionario. Debe
    // ignorar el cifrado y abrir el documento sin error.
    Buf b = {0};
    size_t offs[6] = {0};
    b_texto(&b, "%PDF-1.7\n");
    offs[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    offs[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    offs[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 200 50] /Contents 4 0 R >>\nendobj\n");
    offs[4] = b.n;
    b_texto(&b, "4 0 obj\n<< /Length 0 >>\nstream\nendstream\nendobj\n");
    offs[5] = b.n;
    b_texto(&b, "5 0 obj\nE< /Filter /Standard /V 5 /R 6 >>\nendobj\n");
    size_t xr = b.n;
    b_printf(&b,
             "xref\n0 6\n"
             "0000000000 65535 f \n"
             "%010zu 00000 n \n"
             "%010zu 00000 n \n"
             "%010zu 00000 n \n"
             "%010zu 00000 n \n"
             "%010zu 00000 n \n"
             "trailer\n<< /Size 6 /Root 1 0 R /Encrypt 5 0 R >>\nstartxref\n%zu\n%%%%EOF\n",
             offs[1], offs[2], offs[3], offs[4], offs[5], xr);
    PdfDoc *d = abrir_buf(&b, "encrypt corrupto no diccionario");
    if (d) {
        COMPROBAR(pdf_paginas(d) == 1, "encrypt corrupto: 1 página (%d)", pdf_paginas(d));
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "encrypt corrupto: abre página 1");
        if (p) {
            Rect c = pdf_pagina_caja(p);
            COMPROBAR(c.x1 == 200 && c.y1 == 50,
                      "encrypt corrupto: MediaBox (%g %g)", c.x1, c.y1);
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

static void prueba_stream_sin_endstream(void) {
    Buf b = {0};
    size_t off[8] = {0};
    const char *texto = "BT /F1 12 Tf 10 20 Td (OK) Tj ET";
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 100 100] "
            ">>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /Contents 4 0 R >>\nendobj\n");
    off[4] = b.n;
    b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendobj\n",
             strlen(texto), texto);
    xref_clasica(&b, off, 5, "");

    PdfDoc *d = abrir_buf(&b, "stream sin endstream");
    if (d) {
        PdfPagina *p = pdf_pagina(d, 1);
        if (p) {
            size_t n = 0;
            uint8_t *datos = pdf_pagina_contenido(p, &n);
            COMPROBAR(datos && n == strlen(texto) && memcmp(datos, texto, n) == 0,
                      "sin endstream respeta /Length (%zu)", n);
            free(datos);
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

static void prueba_inflar_prefijo(void) {
    if (!inflar_disponible()) return;
    // Stream zlib vacío (0 bytes).
    static const uint8_t vacio_z[8] = {0x78, 0x9c, 0x03, 0x00, 0x00, 0x00, 0x00, 0x01};
    uint8_t out[64];
    int trunc = 99;
    ptrdiff_t r = inflar_prefijo(vacio_z, sizeof vacio_z, out, sizeof out, 0, &trunc);
    COMPROBAR(r == 0 && trunc == 0, "inflar_prefijo vacio: r=%td trunc=%d", r, trunc);
    // truncado == NULL debe funcionar.
    r = inflar_prefijo(vacio_z, sizeof vacio_z, out, sizeof out, 0, NULL);
    COMPROBAR(r == 0, "inflar_prefijo vacio NULL: r=%td", r);

    // Stream zlib de 100 bytes: completo, truncado y cap == 0.
    uint8_t src[100];
    for (size_t i = 0; i < sizeof src; i++) src[i] = (uint8_t)('A' + (i % 26));
    Buf z = {0};
    zlib_almacenado(&z, src, sizeof src);

    uint8_t grande[128];
    trunc = 99;
    r = inflar_prefijo(z.p, z.n, grande, sizeof grande, 0, &trunc);
    COMPROBAR(r == (ptrdiff_t)sizeof src && trunc == 0 &&
                  memcmp(grande, src, sizeof src) == 0,
              "inflar_prefijo completo: r=%td trunc=%d", r, trunc);

    uint8_t pref[32];
    trunc = 0;
    r = inflar_prefijo(z.p, z.n, pref, sizeof pref, 0, &trunc);
    COMPROBAR(r == (ptrdiff_t)sizeof pref && trunc == 1 &&
                  memcmp(pref, src, sizeof pref) == 0,
              "inflar_prefijo truncado: r=%td trunc=%d", r, trunc);

    trunc = 0;
    r = inflar_prefijo(z.p, z.n, NULL, 0, 0, &trunc);
    COMPROBAR(r == 0 && trunc == 1, "inflar_prefijo cap 0: r=%td trunc=%d", r, trunc);

    // Modo crudo (sin cabecera zlib ni Adler-32).
    if (z.n > 6) {
        trunc = 0;
        r = inflar_prefijo(z.p + 2, z.n - 6, pref, sizeof pref, 1, &trunc);
        COMPROBAR(r == (ptrdiff_t)sizeof pref && trunc == 1 &&
                      memcmp(pref, src, sizeof pref) == 0,
                  "inflar_prefijo crudo truncado: r=%td trunc=%d", r, trunc);
    }
    b_liberar(&z);
}

static void prueba_objstm_prefijo_espacios(void) {
    if (!inflar_disponible()) return;
    enum { TAM_XREF = 11 };  // objetos 0..10
    Buf b = {0};
    size_t off[TAM_XREF] = {0};

    b_texto(&b, "%PDF-1.5\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b, "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 >>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                "/Resources << /D 10 0 R >> >>\nendobj\n");

    const char *cab = "10 0 ";
    const char *obj = "<< /Ok (si) >>";
    size_t primero = strlen(cab);
    Buf stm = {0};
    b_texto(&stm, cab);
    b_texto(&stm, obj);
    // Más de 256 KiB de espacios finales (cabe en el tope de 1 MiB de pruebas).
    size_t relleno = 300u * 1024u;
    uint8_t *esp = malloc(relleno);
    COMPROBAR(esp != NULL, "sin memoria para relleno");
    if (esp) {
        memset(esp, ' ', relleno);
        b_datos(&stm, esp, relleno);
        free(esp);
    }

    Buf z = {0};
    zlib_almacenado(&z, stm.p, stm.n);
    off[5] = b.n;
    b_printf(&b,
              "5 0 obj\n<< /Type /ObjStm /N 1 /First %zu /Length %zu /Filter /FlateDecode >>\nstream\n",
              primero, z.n);
    b_datos(&b, z.p, z.n);
    b_texto(&b, "\nendstream\nendobj\n");
    b_liberar(&z);
    b_liberar(&stm);

    size_t off6 = b.n;
    off[6] = off6;
    uint8_t filas[TAM_XREF * 7];
    memset(filas, 0, sizeof filas);
    for (int k = 1; k <= 6; k++) {
        if (k == 4) continue;
        filas[k * 7] = 1;
        size_t o = off[k];
        filas[k * 7 + 1] = (uint8_t)(o >> 24);
        filas[k * 7 + 2] = (uint8_t)(o >> 16);
        filas[k * 7 + 3] = (uint8_t)(o >> 8);
        filas[k * 7 + 4] = (uint8_t)o;
    }
    filas[10 * 7] = 2;
    filas[10 * 7 + 4] = 5;

    Buf zx = {0};
    zlib_almacenado(&zx, filas, sizeof filas);
    b_printf(&b,
              "6 0 obj\n<< /Type /XRef /Size %d /Index [0 %d] /W [1 4 2] "
              "/Root 1 0 R /Length %zu /Filter /FlateDecode >>\nstream\n",
              TAM_XREF, TAM_XREF, zx.n);
    b_datos(&b, zx.p, zx.n);
    b_texto(&b, "\nendstream\nendobj\nstartxref\n");
    b_printf(&b, "%zu\n%%%%EOF\n", off6);
    b_liberar(&zx);

    PdfDoc *d = abrir_buf(&b, "objstm prefijo espacios");
    if (d) {
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "objstm prefijo: abre pagina");
        if (p) {
            const PdfObj *rec = pdf_pagina_recursos(p);
            const PdfObj *obj10 = rec ? pdf_dict_get(rec, "D") : NULL;
            size_t cn = 0;
            const uint8_t *cad = obj10 ? pdf_cadena(pdf_dict_get(obj10, "Ok"), &cn) : NULL;
            COMPROBAR(cad && cn == 2 && memcmp(cad, "si", 2) == 0,
                      "objstm prefijo: /Ok == (si)");
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

static void prueba_doble_flate(void) {
    if (!inflar_disponible()) return;
    const char *texto = "q 1 0 0 1 10 20 cm Q";
    Buf z1 = {0}, z2 = {0};
    zlib_almacenado(&z1, (const uint8_t *)texto, strlen(texto));
    zlib_almacenado(&z2, z1.p, z1.n);
    b_liberar(&z1);

    Buf b = {0};
    size_t off[5] = {0};
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 100 100] "
            ">>\nendobj\n");
    off[3] = b.n;
    b_texto(&b, "3 0 obj\n<< /Type /Page /Parent 2 0 R /Contents 4 0 R >>\nendobj\n");
    off[4] = b.n;
    b_printf(&b,
             "4 0 obj\n<< /Length %zu /Filter [/FlateDecode /FlateDecode] >>\nstream\n",
             z2.n);
    b_datos(&b, z2.p, z2.n);
    b_texto(&b, "\nendstream\nendobj\n");
    b_liberar(&z2);
    xref_clasica(&b, off, 5, "");

    PdfDoc *d = abrir_buf(&b, "doble flate");
    if (d) {
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "doble flate: abre pagina");
        if (p) {
            size_t n = 0;
            uint8_t *datos = pdf_pagina_contenido(p, &n);
            COMPROBAR(datos && n == strlen(texto) && memcmp(datos, texto, n) == 0,
                      "doble flate: contenido exacto (%zu)", n);
            free(datos);
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

static void prueba_contenidos_fallo_repetido(void) {
    const char *mal = "esto no es flate valido";
    const char *bien = "q Q";
    Buf b = {0};
    size_t off[6] = {0};
    b_texto(&b, "%PDF-1.4\n");
    off[1] = b.n;
    b_texto(&b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b.n;
    b_texto(&b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R] /Count 1 /MediaBox [0 0 100 100] "
            ">>\nendobj\n");
    off[3] = b.n;
    b_texto(&b,
            "3 0 obj\n<< /Type /Page /Parent 2 0 R /Contents "
            "[4 0 R 4 0 R 4 0 R 4 0 R 5 0 R] >>\nendobj\n");
    off[4] = b.n;
    b_printf(&b, "4 0 obj\n<< /Length %zu /Filter /FlateDecode >>\nstream\n%s\nendstream\nendobj\n",
             strlen(mal), mal);
    off[5] = b.n;
    b_printf(&b, "5 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             strlen(bien), bien);
    xref_clasica(&b, off, 6, "");

    PdfDoc *d = abrir_buf(&b, "contenidos fallo repetido");
    if (d) {
        PdfPagina *p = pdf_pagina(d, 1);
        COMPROBAR(p != NULL, "contenidos fallo repetido: abre pagina");
        if (p) {
            size_t n = 0;
            uint8_t *datos = pdf_pagina_contenido(p, &n);
            COMPROBAR(datos && n == strlen(bien) && memcmp(datos, bien, n) == 0,
                      "contenidos fallo repetido: decodifica flujo valido tras fallos");
            free(datos);
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

int main(void) {
    if (!inflar_disponible())
        printf("test_pdf: aviso: inflar no disponible, algunos flujos no decodificarán\n");
    prueba_xref_clasica();
    prueba_xref_stream_y_objstm();
    prueba_herencia();
    prueba_filtros();
    prueba_ccitt_api_y_xref_desplazado();
    prueba_ccitt_con_fin();
    prueba_prev();
    prueba_reparacion();
    prueba_reparacion_catalogo();
    prueba_reparacion_pages();
    prueba_encrypt_corrupto();
    prueba_cabecera_desplazada();
    prueba_longitud_mala();
    prueba_stream_sin_endstream();
    prueba_referencia_invalida();
    prueba_indice_paginas();
    prueba_herencia_parent_falso();
    prueba_indice_descartado();
    prueba_indice_objstm_paralelo();
    prueba_objstm_entrada_gigante();
    prueba_inflar_prefijo();
    prueba_objstm_prefijo_espacios();
    prueba_doble_flate();
    prueba_contenidos_fallo_repetido();
    prueba_descenso_repetido();
    prueba_errores();
    if (fallos) {
        fprintf(stderr, "%d fallo(s)\n", fallos);
        return 1;
    }
    printf("test_pdf: todo correcto\n");
    return 0;
}
