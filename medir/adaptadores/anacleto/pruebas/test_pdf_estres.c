// Pruebas de estrés del núcleo del documento PDF de Anacleto: PDFs mínimos
// construidos a mano, con una sola cosa hostil o mentirosa por caso.
//
// Se compilan y ejecutan con (desde medir/adaptadores/anacleto):
//   cc -std=c11 -Wall -Wextra -O2 -DANACLETO_PRUEBAS -I include -I src \
//      pruebas/test_pdf_estres.c src/pdf.c src/inflar.c -o prueba_pdf_estres -lm
//   ./prueba_pdf_estres
//
// ANACLETO_PRUEBAS baja el tope de descompresión de pdf.c a 1 MiB: así la
// bomba LZW se puede provocar sin reservar gigabytes. Cada caso llama a
// pdf_abrir, pdf_pagina o pdf_stream y comprueba que el resultado es un error
// limpio (NULL / vacío) o un valor seguro ya recuperado, nunca una caída ni
// una reserva desmedida. Los PDFs se escriben a un fichero temporal porque
// pdf_abrir trabaja sobre rutas y con mmap.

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
// único que generan estas pruebas salvo el truncado; con inflar.o enlazado
// manda el de verdad.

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
    snprintf(t->ruta, sizeof t->ruta, "%s/anacleto_pdf_estres_XXXXXX", dir);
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
// Todos los casos de esta prueba deben abrir: lo hostil está en un objeto, y
// el analizador tiene que recuperarlo o anular solo ese objeto.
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

// Tabla xref clásica con las entradas 0..n-1 (off[i] == 0: objeto libre),
// trailer con el /Size que se quiera mostrar (puede mentir) y texto extra.
static void xref_clasica_tam(Buf *b, const size_t *off, int n, long long tam, const char *extra) {
    size_t inicio = b->n;
    b_texto(b, "xref\n0 ");
    b_printf(b, "%d\n", n);
    b_texto(b, "0000000000 65535 f \n");
    for (int i = 1; i < n; i++) {
        if (off[i]) b_printf(b, "%010zu 00000 n \n", off[i]);
        else b_texto(b, "0000000000 00000 f \n");
    }
    b_texto(b, "trailer\n<< /Size ");
    b_printf(b, "%lld /Root 1 0 R%s >>\nstartxref\n%zu\n%%%%EOF\n", tam,
             extra ? extra : "", inicio);
}

// Esqueleto común: 1 catálogo, 2 /Pages con los /Kids y /Count dados, 3 página
// con el /Parent y el extra dados. Los objetos 4 en adelante los escribe cada
// caso antes de llamar a xref_clasica_tam con su n.
static void escribir_base(Buf *b, size_t *off, const char *kids, const char *count,
                          const char *parent, const char *page_extra) {
    b_texto(b, "%PDF-1.4\n");
    off[1] = b->n;
    b_texto(b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b->n;
    b_printf(b,
             "2 0 obj\n<< /Type /Pages /Kids %s /Count %s /MediaBox [0 0 100 100] >>\nendobj\n",
             kids, count);
    off[3] = b->n;
    b_printf(b, "3 0 obj\n<< /Type /Page /Parent %s%s >>\nendobj\n", parent,
             page_extra ? page_extra : "");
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

// ------------------------------------------------------------------ utilidades de consulta

static PdfPagina *pagina1_comprobar(PdfDoc *d, const char *que) {
    PdfPagina *p = pdf_pagina(d, 1);
    COMPROBAR(p != NULL, "%s: la página 1 existe", que);
    return p;
}

// Contenido decodificado de la página 1 (lo libera quien llama con free()).
static uint8_t *contenido_pag1(PdfDoc *d, size_t *n, const char *que) {
    PdfPagina *p = pagina1_comprobar(d, que);
    if (!p) {
        *n = 0;
        return NULL;
    }
    uint8_t *datos = pdf_pagina_contenido(p, n);
    pdf_pagina_libre(p);
    return datos;
}

// Objeto flujo de /Contents de la página 1, para llamar a pdf_stream en
// directo: se llega por el árbol (/Kids) como haría cualquier consumidor.
static const PdfObj *flujo_pag1(PdfDoc *d, const char *que) {
    const PdfObj *raiz = pdf_raiz_paginas(d);
    COMPROBAR(raiz != NULL, "%s: hay raíz de páginas", que);
    if (!raiz) return NULL;
    const PdfObj *kids = pdf_dict_get(raiz, "Kids");
    const PdfObj *pag = kids ? pdf_array_get(kids, 0) : NULL;
    COMPROBAR(pag != NULL && pdf_tipo(pag) == PDF_DIC, "%s: la primera /Kids es un diccionario",
              que);
    if (!pag) return NULL;
    const PdfObj *cont = pdf_dict_get(pag, "Contents");
    COMPROBAR(cont != NULL, "%s: la página tiene /Contents", que);
    return cont;
}

// ------------------------------------------------------------------ xref stream y object streams crudos

// Una entrada de la tabla xref stream de las pruebas: fila de /W [1 4 2].
typedef struct {
    uint8_t tipo;
    uint32_t a, b;
} EntradaX;

// Cierra el PDF con el objeto xref stream `num_xref` (ya apuntado en ent con
// tipo 1; aquí se fija su desplazamiento) y las entradas 0..total-1 en ent.
static void cerrar_con_xref_stream(Buf *b, EntradaX *ent, int total, int num_xref) {
    Buf filas = {0};
    ent[num_xref].tipo = 1;
    ent[num_xref].a = (uint32_t)b->n;
    ent[num_xref].b = 0;
    size_t inicio = b->n;
    for (int i = 0; i < total; i++) {
        EntradaX e = ent[i];
        uint8_t fila[7] = {
            e.tipo,
            (uint8_t)(e.a >> 24),
            (uint8_t)(e.a >> 16),
            (uint8_t)(e.a >> 8),
            (uint8_t)e.a,
            (uint8_t)(e.b >> 8),
            (uint8_t)e.b,
        };
        b_datos(&filas, fila, sizeof fila);
    }
    b_printf(b,
             "%d 0 obj\n<< /Type /XRef /Size %d /W [1 4 2] /Root 1 0 R /Length %zu >>\nstream\n",
             num_xref, total, filas.n);
    b_datos(b, filas.p, filas.n);
    b_texto(b, "\nendstream\nendobj\nstartxref\n");
    b_printf(b, "%zu\n%%%%EOF\n", inicio);
    b_liberar(&filas);
}

// Escribe el object stream 5 en crudo (sin filtro): `datos` son los bytes ya
// decodificados, con su cabecera "num desplazamiento" delante del objeto 6.
// /N, /First y el texto de /Length los da quien llama (pueden mentir).
static void escribir_objstm_crudo(Buf *b, size_t *off5, long long n_objs, long long first,
                                  const char *length_texto, const uint8_t *datos, size_t nd) {
    *off5 = b->n;
    b_printf(b, "5 0 obj\n<< /Type /ObjStm /N %lld /First %lld /Length %s >>\nstream\n", n_objs,
             first, length_texto);
    b_datos(b, datos, nd);
    b_texto(b, "\nendstream\nendobj\n");
}

// PDF donde la página 1 tiene /Resources 6 0 R y el objeto 6 vive en el object
// stream 5 con los /N y /First dados. Si `valor` es -1, /Resources debe ser
// NULL; si no, debe resolver la entrada /Valor con ese valor.
static void comprobar_objstm(const char *datos, long long n_objs, long long first, int valor) {
    Buf b = {0};
    size_t off[8] = {0};
    size_t off5 = 0;
    EntradaX ent[8] = {{0}};
    char length_texto[32];
    (void)snprintf(length_texto, sizeof length_texto, "%zu", strlen(datos));

    escribir_base(&b, off, "[3 0 R]", "1", "2 0 R", " /Resources 6 0 R");
    escribir_objstm_crudo(&b, &off5, n_objs, first, length_texto, (const uint8_t *)datos,
                          strlen(datos));
    ent[5] = (EntradaX){1, (uint32_t)off5, 0};
    ent[6] = (EntradaX){2, 5, 0};
    cerrar_con_xref_stream(&b, ent, 8, 7);

    PdfDoc *d = abrir_buf(&b, "object stream");
    if (d) {
        PdfPagina *p = pagina1_comprobar(d, "object stream");
        if (p) {
            const PdfObj *rec = pdf_pagina_recursos(p);
            if (valor < 0) {
                COMPROBAR(rec == NULL, "/N=%lld /First=%lld: /Resources es NULL, sin caída",
                          n_objs, first);
            } else {
                COMPROBAR(rec && pdf_num(pdf_dict_get(rec, "Valor"), 0) == valor,
                          "object stream correcto: /Valor %d", valor);
            }
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// ------------------------------------------------------------------ objeto 5 construido a mano

// PDF mínimo cuya página 1 tiene /Resources 5 0 R, y el objeto 5 es `cuerpo`
// (el texto tras "5 0 obj\n", ya con su "endobj" si lo tiene).
static PdfDoc *abrir_con_cuerpo5(const uint8_t *cuerpo, size_t nc) {
    Buf b = {0};
    size_t off[8] = {0};
    escribir_base(&b, off, "[3 0 R]", "1", "2 0 R", " /Resources 5 0 R");
    off[5] = b.n;
    b_texto(&b, "5 0 obj\n");
    b_datos(&b, cuerpo, nc);
    xref_clasica_tam(&b, off, 6, 6, "");
    PdfDoc *d = abrir_buf(&b, "objeto 5 a mano");
    b_liberar(&b);
    return d;
}

// El objeto 5 está roto de forma que su análisis debe dar NULL: la página y el
// documento sobreviven, /Resources es NULL y el conteo de páginas no cambia.
static void comprobar_recursos_nulos(const uint8_t *cuerpo, size_t nc, const char *que) {
    PdfDoc *d = abrir_con_cuerpo5(cuerpo, nc);
    if (d) {
        PdfPagina *p = pagina1_comprobar(d, que);
        COMPROBAR(pdf_paginas(d) == 1, "%s: sigue habiendo una página", que);
        if (p) {
            COMPROBAR(pdf_pagina_recursos(p) == NULL, "%s: /Resources es NULL, sin caída",
                      que);
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
}

// ------------------------------------------------------------------ flujos con diccionario a medida

// PDF de una página cuyo /Contents 4 0 R tiene por diccionario exactamente
// `dic` (con su /Length ya puesto por quien llama) y por datos `datos`.
static PdfDoc *abrir_con_flujo_dic(const uint8_t *datos, size_t n, const char *dic) {
    Buf b = {0};
    size_t off[8] = {0};
    escribir_base(&b, off, "[3 0 R]", "1", "2 0 R", " /Contents 4 0 R");
    off[4] = b.n;
    b_texto(&b, "4 0 obj\n<< ");
    b_texto(&b, dic);
    b_texto(&b, " >>\nstream\n");
    b_datos(&b, datos, n);
    b_texto(&b, "\nendstream\nendobj\n");
    xref_clasica_tam(&b, off, 5, 5, "");
    PdfDoc *d = abrir_buf(&b, "flujo a medida");
    b_liberar(&b);
    return d;
}

// ------------------------------------------------------------------ LZW: escritura de códigos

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

// Bomba LZW acotada: tras limpiar, los códigos 258, 259, ... alargan la
// entrada del diccionario un byte por código, así que la salida crece de
// forma cuadrática hasta unos 2 MiB. Con el tope de pruebas (1 MiB) el
// decodificador debe cortar mucho antes de agotar memoria.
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

// ------------------------------------------------------------------ casos

// Ataque: "0 0 R" (referencia al objeto imposible 0) dentro de /Kids y de
// /Contents. Debe valer null sin descartar ni el array ni el resto del
// documento: la página válida se encuentra y su contenido llega entero.
static void prueba_ref_cero(void) {
    Buf b = {0};
    size_t off[8] = {0};
    const char *contenido = "0 0 10 10 re f";

    escribir_base(&b, off, "[0 0 R 3 0 R]", "1", "2 0 R", " /Contents [0 0 R 4 0 R]");
    off[4] = b.n;
    b_printf(&b, "4 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             strlen(contenido), contenido);
    xref_clasica_tam(&b, off, 5, 5, "");

    PdfDoc *d = abrir_buf(&b, "0 0 R en /Kids y /Contents");
    if (d) {
        COMPROBAR(pdf_paginas(d) == 1, "0 0 R en /Kids no impide contar la página");
        size_t n = 0;
        uint8_t *datos = contenido_pag1(d, &n, "0 0 R");
        COMPROBAR(datos && n == strlen(contenido) && memcmp(datos, contenido, n) == 0,
                  "0 0 R en /Contents no descarta el resto (%zu bytes)", n);
        free(datos);
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// Ataque: cadena de /Prev circular (la sección nueva apunta a la vieja y la
// vieja de vuelta a la nueva). El lector guarda las secciones visitadas y
// para al repetir una: abre y encuentra la página, sin bucle infinito.
static void prueba_prev_circular(void) {
    Buf b = {0};
    size_t off[8] = {0};
    escribir_base(&b, off, "[3 0 R]", "1", "2 0 R", "");

    // Sección vieja: su /Prev apuntará adelante a la nueva (ciclo A->B->A);
    // se reserva sitio fijo y se parchea al final con el desplazamiento de B.
    size_t xref1 = b.n;
    b_texto(&b, "xref\n0 4\n0000000000 65535 f \n");
    for (int i = 1; i < 4; i++) b_printf(&b, "%010zu 00000 n \n", off[i]);
    b_texto(&b, "trailer\n<< /Size 4 /Root 1 0 R /Prev ");
    size_t pos_prev = b.n;
    b_texto(&b, "0000000000 >>\nstartxref\n");
    b_printf(&b, "%zu\n%%%%EOF\n", xref1);

    // Sección nueva (la que manda startxref): /Prev a la vieja.
    size_t xref2 = b.n;
    b_texto(&b, "xref\n0 4\n0000000000 65535 f \n");
    for (int i = 1; i < 4; i++) b_printf(&b, "%010zu 00000 n \n", off[i]);
    b_texto(&b, "trailer\n<< /Size 4 /Root 1 0 R /Prev ");
    b_printf(&b, "%zu >>\nstartxref\n%zu\n%%%%EOF\n", xref1, xref2);

    char tmp[16];
    (void)snprintf(tmp, sizeof tmp, "%010zu", xref2);
    memcpy(b.p + pos_prev, tmp, 10);

    PdfDoc *d = abrir_buf(&b, "/Prev circular");
    if (d) {
        COMPROBAR(pdf_paginas(d) == 1, "con /Prev circular se cuenta la página");
        PdfPagina *p = pagina1_comprobar(d, "/Prev circular");
        if (p) pdf_pagina_libre(p);
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// Ataque: /Size del trailer mentiroso. En la xref clásica manda el número de
// entradas de cada subsección, no /Size: ni un /Size enorme provoca una
// reserva gigante ni uno diminuto esconde las entradas que sí están escritas.
static void caso_size(long long tam) {
    Buf b = {0};
    size_t off[8] = {0};
    escribir_base(&b, off, "[3 0 R]", "1", "2 0 R", "");
    xref_clasica_tam(&b, off, 4, tam, "");

    PdfDoc *d = abrir_buf(&b, "/Size mentiroso");
    if (d) {
        PdfPagina *p = pagina1_comprobar(d, "/Size mentiroso");
        if (p) {
            Rect caja = pdf_pagina_caja(p);
            COMPROBAR(caja.x1 == 100 && caja.y1 == 100, "/Size %lld: la página llega (%g %g)",
                      tam, caja.x1, caja.y1);
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

static void prueba_size_mentiroso(void) {
    caso_size(999999999LL);  // enorme: no debe reservar en función de él
    caso_size(1);            // diminuto: no deben perderse las entradas 1..3
}

// Ataque: desplazamiento de la xref fuera del fichero (muy por encima del
// mmap). Al resolver debe dar NULL sin leer fuera del mapa:
// a) en /Resources: la página se abre pero sin recursos;
// b) en la propia página: no hay página 1, pero el documento abre.
static void prueba_desplazamiento_fuera(void) {
    {
        Buf b = {0};
        size_t off[8] = {0};
        escribir_base(&b, off, "[3 0 R]", "1", "2 0 R", " /Resources 5 0 R");
        off[5] = 999999999;  // el objeto 5 no existe y su entrada apunta fuera
        xref_clasica_tam(&b, off, 6, 6, "");
        PdfDoc *d = abrir_buf(&b, "desplazamiento fuera en /Resources");
        if (d) {
            PdfPagina *p = pagina1_comprobar(d, "desplazamiento fuera");
            if (p) {
                COMPROBAR(pdf_pagina_recursos(p) == NULL,
                          "desplazamiento fuera: /Resources es NULL");
                pdf_pagina_libre(p);
            }
            pdf_cerrar(d);
        }
        b_liberar(&b);
    }
    {
        Buf b = {0};
        size_t off[8] = {0};
        escribir_base(&b, off, "[3 0 R]", "1", "2 0 R", "");
        off[3] = 999999999;  // la página existe en el fichero, pero la xref miente
        xref_clasica_tam(&b, off, 4, 4, "");
        PdfDoc *d = abrir_buf(&b, "desplazamiento fuera en la página");
        if (d) {
            COMPROBAR(pdf_paginas(d) == 0, "desplazamiento fuera: cero páginas contadas");
            COMPROBAR(pdf_pagina(d, 1) == NULL, "desplazamiento fuera: no hay página 1");
            pdf_cerrar(d);
        }
        b_liberar(&b);
    }
}

// Ataque: /Length negativo, enorme o más pequeño que el flujo. Ninguno es
// creíble tal cual, así que el lector busca endstream y acota el flujo a lo
// que queda en el fichero: el contenido llega completo y nada se reserva.
static void comprobar_length(const char *texto_length, const char *que) {
    const char *esperado = "Hola";
    char dic[128];
    (void)snprintf(dic, sizeof dic, "/Length %s", texto_length);
    PdfDoc *d = abrir_con_flujo_dic((const uint8_t *)esperado, strlen(esperado), dic);
    if (d) {
        size_t n = 0;
        uint8_t *datos = contenido_pag1(d, &n, que);
        COMPROBAR(datos && n == strlen(esperado) && memcmp(datos, esperado, n) == 0,
                  "/Length %s (%s): se recupera el flujo entero (%zu bytes)", texto_length,
                  que, n);
        free(datos);
        pdf_cerrar(d);
    }
}

static void prueba_length_mentirosas(void) {
    comprobar_length("-5", "negativa");
    comprobar_length("9999999999", "enorme");
    comprobar_length("2", "más pequeña que el flujo");
}

// Ataque: un object stream que se referencia a sí mismo.
// a) La entrada xref del objeto 6 dice "estoy en el object stream 6" (él
//    mismo): resolverlo debe dar NULL, no recursión infinita.
// b) El /Length del object stream 5 es "6 0 R" y el 6 vive dentro del 5: la
//    guarda de decodificación corta el ciclo, la búsqueda de endstream
//    recupera el flujo y el objeto 6 se lee bien.
static void prueba_objstm_autoreferencia(void) {
    const char *datos = "6 0 << /Valor 42 >>";
    {
        Buf b = {0};
        size_t off[8] = {0};
        size_t off5 = 0;
        EntradaX ent[8] = {{0}};
        char length_texto[32];
        (void)snprintf(length_texto, sizeof length_texto, "%zu", strlen(datos));
        escribir_base(&b, off, "[3 0 R]", "1", "2 0 R", " /Resources 6 0 R");
        escribir_objstm_crudo(&b, &off5, 1, 4, length_texto, (const uint8_t *)datos,
                              strlen(datos));
        ent[5] = (EntradaX){1, (uint32_t)off5, 0};
        ent[6] = (EntradaX){2, 6, 0};  // el 6, dentro del 6: él mismo
        cerrar_con_xref_stream(&b, ent, 8, 7);
        PdfDoc *d = abrir_buf(&b, "object stream que se contiene a sí mismo");
        if (d) {
            PdfPagina *p = pagina1_comprobar(d, "object stream autorreferente");
            if (p) {
                COMPROBAR(pdf_pagina_recursos(p) == NULL,
                          "la entrada autorreferente resuelve a NULL");
                pdf_pagina_libre(p);
            }
            pdf_cerrar(d);
        }
        b_liberar(&b);
    }
    {
        Buf b = {0};
        size_t off[8] = {0};
        size_t off5 = 0;
        EntradaX ent[8] = {{0}};
        escribir_base(&b, off, "[3 0 R]", "1", "2 0 R", " /Resources 6 0 R");
        escribir_objstm_crudo(&b, &off5, 1, 4, "6 0 R", (const uint8_t *)datos, strlen(datos));
        ent[5] = (EntradaX){1, (uint32_t)off5, 0};
        ent[6] = (EntradaX){2, 5, 0};
        cerrar_con_xref_stream(&b, ent, 8, 7);
        PdfDoc *d = abrir_buf(&b, "/Length dentro del propio object stream");
        if (d) {
            PdfPagina *p = pagina1_comprobar(d, "/Length autorreferente");
            if (p) {
                const PdfObj *rec = pdf_pagina_recursos(p);
                COMPROBAR(rec && pdf_num(pdf_dict_get(rec, "Valor"), 0) == 42,
                          "con /Length 6 0 R dentro del stream se lee el objeto 6");
                pdf_pagina_libre(p);
            }
            pdf_cerrar(d);
        }
        b_liberar(&b);
    }
}

// Ataque: /First y /N del object stream mentirosos (y, de propina, un
// desplazamiento de cabecera que se sale de los datos). Control correcto
// primero; cada mentira debe dar /Resources NULL sin leer fuera del búfer
// decodificado ni recorrer cabeceras imaginarias.
static void prueba_objstm_first_n(void) {
    char datos[64];
    (void)snprintf(datos, sizeof datos, "6 0 << /Valor 42 >>");
    comprobar_objstm(datos, 1, 4, 42);  // control: todo cuadra
    comprobar_objstm(datos, 1, 999999, -1);  // /First más allá de los datos
    comprobar_objstm(datos, 1000000, 4, -1);  // /N enorme: más pares que bytes de cabecera
    comprobar_objstm(datos, 0, 4, -1);        // /N cero: el objeto no está anunciado
    comprobar_objstm(datos, 1, 0, -1);        // /First cero: la cabecera no cabe en 0 bytes
    (void)snprintf(datos, sizeof datos, "6 9999 << /Valor 42 >>");
    comprobar_objstm(datos, 1, 7, -1);  // desplazamiento de la cabecera fuera de los datos
}

// Ataque: cadena literal con el paréntesis de cierre ausente. El tokenizador
// consume hasta el fin del fichero buscando el cierre y el diccionario queda
// sin cerrar: el objeto da NULL y el resto del documento no se entera.
static void prueba_cadena_sin_cerrar(void) {
    const char *cuerpo = "<< /Valor (esto no se cierra\nendobj\n";
    comprobar_recursos_nulos((const uint8_t *)cuerpo, strlen(cuerpo), "cadena sin cerrar");
}

// Ataque: nombre con escapes #xx inválidos. "#zz" no son dos hexadecimales y
// "#4" no llega a dos dígitos: ambas se conservan literales (así se busca la
// entrada), mientras que "#41" sí decodifica a 'A'. Nadie se sale del nombre.
static void prueba_nombre_zz(void) {
    const char *cuerpo = "<< /Recurso#zz 7 /A#41B 8 /C#4 9 /X#2G 10 >>\nendobj\n";
    PdfDoc *d = abrir_con_cuerpo5((const uint8_t *)cuerpo, strlen(cuerpo));
    if (d) {
        PdfPagina *p = pagina1_comprobar(d, "nombre con #zz");
        if (p) {
            const PdfObj *rec = pdf_pagina_recursos(p);
            COMPROBAR(rec != NULL, "nombre con #zz: los recursos existen");
            if (rec) {
                COMPROBAR(pdf_num(pdf_dict_get(rec, "Recurso#zz"), 0) == 7,
                          "#zz se conserva literal");
                COMPROBAR(pdf_dict_get(rec, "Recurso") == NULL,
                          "sin la parte #zz no hay entrada");
                COMPROBAR(pdf_num(pdf_dict_get(rec, "AAB"), 0) == 8, "#41 decodifica a A");
                COMPROBAR(pdf_num(pdf_dict_get(rec, "C#4"), 0) == 9,
                          "#4 incompleto se conserva literal");
                COMPROBAR(pdf_num(pdf_dict_get(rec, "X#2G"), 0) == 10,
                          "#2G no hexadecimal se conserva literal");
            }
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
}

// Ataque: array sin cerrar, en dos sabores: cerrado con >> en vez de ] (el
// cierre no casa con el contenedor abierto) y sin cerrar nunca (el siguiente
// objeto llega como palabra inesperada). En ambos el objeto da NULL.
static void prueba_array_sin_cerrar(void) {
    const char *a = "<< /Vector [1 2 3 >>\nendobj\n";
    comprobar_recursos_nulos((const uint8_t *)a, strlen(a), "array cerrado con >>");
    const char *b = "[1 2 3\nendobj\n";
    comprobar_recursos_nulos((const uint8_t *)b, strlen(b), "array sin cerrar");
}

// Ataque: diccionario anidado mucho más profundo que el límite del lector
// (256 niveles). Los contenedores son una pila explícita con tope: al llegar
// al límite el objeto da NULL, sin desbordar la pila del proceso.
static void prueba_diccionario_profundo(void) {
    Buf cuerpo = {0};
    for (int i = 0; i < 300; i++) b_texto(&cuerpo, "<< /A ");
    b_texto(&cuerpo, "1 ");
    for (int i = 0; i < 300; i++) b_texto(&cuerpo, ">> ");
    b_texto(&cuerpo, "\nendobj\n");
    comprobar_recursos_nulos(cuerpo.p, cuerpo.n, "diccionario de 300 niveles");
    b_liberar(&cuerpo);
}

// Ataque: flujo LZW cuya expansión crece sin medida (salida cuadrática con
// la entrada). pdf_stream debe devolver error limpio con el tope de pruebas
// (1 MiB) en vez de reservar hasta agotar la memoria; sin ANACLETO_PRUEBAS
// el tope es otro, así que aquí solo se acota lo que el generador produce.
static void prueba_lzw_bomba(void) {
    Buf bomba = {0};
    char dic[128];
    lzw_bomba(&bomba);
    (void)snprintf(dic, sizeof dic, "/Filter /LZWDecode /Length %zu", bomba.n);
    PdfDoc *d = abrir_con_flujo_dic(bomba.p, bomba.n, dic);
    if (d) {
        const PdfObj *f = flujo_pag1(d, "bomba LZW");
        size_t n = 999;
        uint8_t *sal = f ? pdf_stream(f, &n) : NULL;
#ifdef ANACLETO_PRUEBAS
        COMPROBAR(sal == NULL && n == 0, "la bomba LZW se corta en el tope (%zu bytes)", n);
#else
        COMPROBAR(sal != NULL && n <= ((size_t)3 << 20),
                  "la bomba LZW queda acotada por el generador (%zu bytes)", n);
#endif
        free(sal);
        PdfPagina *p = pagina1_comprobar(d, "bomba LZW");
        if (p) pdf_pagina_libre(p);
        pdf_cerrar(d);
    }
    b_liberar(&bomba);
}

// Ataque: Flate truncado. Primero un bloque almacenado que promete 20 bytes
// y entrega 4; después, solo el primer byte de la cabecera zlib. pdf_stream
// devuelve NULL en ambos y el contenido de la página queda vacío.
static void prueba_flate_truncado(void) {
    Buf z = {0};
    char dic[128];
    zlib_almacenado(&z, (const uint8_t *)"Hola mundo, truncado", 20);
    COMPROBAR(z.n > 11, "el flujo zlib de prueba tiene más de 11 bytes");
    (void)snprintf(dic, sizeof dic, "/Filter /FlateDecode /Length 11");
    PdfDoc *d = abrir_con_flujo_dic(z.p, 11, dic);
    if (d) {
        const PdfObj *f = flujo_pag1(d, "Flate truncado");
        size_t n = 999;
        uint8_t *sal = f ? pdf_stream(f, &n) : NULL;
        COMPROBAR(sal == NULL && n == 0, "Flate truncado a mitad de bloque: pdf_stream es NULL");
        free(sal);
        PdfPagina *p = pagina1_comprobar(d, "Flate truncado");
        if (p) {
            size_t m = 999;
            uint8_t *cont = pdf_pagina_contenido(p, &m);
            COMPROBAR(cont != NULL && m == 0, "el contenido queda vacío, sin caída");
            free(cont);
            pdf_pagina_libre(p);
        }
        pdf_cerrar(d);
    }
    b_liberar(&z);

    {
        const uint8_t solo[1] = {0x78};
        (void)snprintf(dic, sizeof dic, "/Filter /FlateDecode /Length 1");
        PdfDoc *d2 = abrir_con_flujo_dic(solo, 1, dic);
        if (d2) {
            const PdfObj *f = flujo_pag1(d2, "Flate de un byte");
            size_t n = 999;
            uint8_t *sal = f ? pdf_stream(f, &n) : NULL;
            COMPROBAR(sal == NULL && n == 0, "Flate de un solo byte: pdf_stream es NULL");
            free(sal);
            pdf_cerrar(d2);
        }
    }
}

// Un PDF de una página con el /Count dado: el lector cuenta las hojas del
// árbol recorriéndolo, así que /Count no manda.
static void caso_count(const char *count) {
    Buf b = {0};
    size_t off[8] = {0};
    escribir_base(&b, off, "[3 0 R]", count, "2 0 R", "");
    xref_clasica_tam(&b, off, 4, 4, "");
    PdfDoc *d = abrir_buf(&b, "/Count mentiroso");
    if (d) {
        COMPROBAR(pdf_paginas(d) == 1, "/Count %s: se cuenta la hoja real", count);
        PdfPagina *p = pagina1_comprobar(d, "/Count mentiroso");
        if (p) pdf_pagina_libre(p);
        COMPROBAR(pdf_pagina(d, 2) == NULL, "/Count %s: no hay página 2 inventada", count);
        pdf_cerrar(d);
    }
    b_liberar(&b);
}

// Ataque: /Count mentiroso, en exceso (999) y en defecto (0) con una sola
// página real. El total sale del recorrido de /Kids, no del número escrito.
static void prueba_count_mentiroso(void) {
    caso_count("999");
    caso_count("0");
}

// Ataque: ciclo en el árbol de páginas.
// a) La raíz se lista a sí misma entre sus /Kids junto a una página real: el
//    conjunto de nodos vistos corta el ciclo y la página se encuentra.
// b) Dos nodos /Pages que se incluyen el uno al otro sin hojas: cero páginas
//    y NULL, sin bucle.
static void prueba_arbol_ciclo(void) {
    {
        Buf b = {0};
        size_t off[8] = {0};
        escribir_base(&b, off, "[3 0 R 2 0 R]", "999", "2 0 R", "");
        xref_clasica_tam(&b, off, 4, 4, "");
        PdfDoc *d = abrir_buf(&b, "árbol de páginas con ciclo y hoja");
        if (d) {
            PdfPagina *p = pagina1_comprobar(d, "ciclo con hoja");
            if (p) pdf_pagina_libre(p);
            COMPROBAR(pdf_pagina(d, 2) == NULL, "el ciclo no inventa más páginas");
            COMPROBAR(pdf_paginas(d) == 1, "el ciclo no cuenta dos veces");
            pdf_cerrar(d);
        }
        b_liberar(&b);
    }
    {
        Buf b = {0};
        size_t off[8] = {0};
        escribir_base(&b, off, "[4 0 R]", "1", "2 0 R", "");
        off[4] = b.n;
        b_texto(&b, "4 0 obj\n<< /Type /Pages /Kids [2 0 R] /Count 1 >>\nendobj\n");
        xref_clasica_tam(&b, off, 5, 5, "");
        PdfDoc *d = abrir_buf(&b, "árbol de páginas cíclico sin hojas");
        if (d) {
            COMPROBAR(pdf_paginas(d) == 0, "ciclo sin hojas: cero páginas");
            COMPROBAR(pdf_pagina(d, 1) == NULL, "ciclo sin hojas: no hay página 1");
            pdf_cerrar(d);
        }
        b_liberar(&b);
    }
}

// Ataque: /Parent torcido al heredar atributos de página.
// a) /Parent apunta a un objeto inexistente: la cadena se corta y manda lo
//    que la propia página trae;
// b) /Parent es la página misma: la herencia toma sus propios atributos y
//    no sube una cadena circular sin fin;
// c) /Parent apunta a un diccionario ajeno: la página existe, su /MediaBox
//    propio manda y la rotación viene de ese padre torcido, sin caída.
static void prueba_parent_torcido(void) {
    {
        Buf b = {0};
        size_t off[8] = {0};
        escribir_base(&b, off, "[3 0 R]", "1", "99 0 R", " /MediaBox [0 0 50 40]");
        xref_clasica_tam(&b, off, 4, 4, "");
        PdfDoc *d = abrir_buf(&b, "/Parent inexistente");
        if (d) {
            PdfPagina *p = pagina1_comprobar(d, "/Parent inexistente");
            if (p) {
                Rect caja = pdf_pagina_caja(p);
                COMPROBAR(caja.x1 == 50 && caja.y1 == 40, "manda el /MediaBox propio (%g %g)",
                          caja.x1, caja.y1);
                pdf_pagina_libre(p);
            }
            pdf_cerrar(d);
        }
        b_liberar(&b);
    }
    {
        Buf b = {0};
        size_t off[8] = {0};
        escribir_base(&b, off, "[3 0 R]", "1", "3 0 R",
                      " /MediaBox [0 0 50 40] /CropBox [0 0 50 40]"
                      " /Resources << /X 1 >> /Rotate 90 /UserUnit 2");
        xref_clasica_tam(&b, off, 4, 4, "");
        PdfDoc *d = abrir_buf(&b, "/Parent es la propia página");
        if (d) {
            PdfPagina *p = pagina1_comprobar(d, "autopadre");
            if (p) {
                Rect caja = pdf_pagina_caja(p);
                COMPROBAR(caja.x1 == 100 && caja.y1 == 80,
                          "autopadre: caja propia por /UserUnit 2 (%g %g)", caja.x1, caja.y1);
                COMPROBAR(pdf_pagina_rotacion(p) == 90, "autopadre: rotación propia");
                COMPROBAR(pdf_pagina_userunit(p) == 2, "autopadre: /UserUnit propio");
                COMPROBAR(pdf_pagina_recursos(p) != NULL, "autopadre: recursos propios");
                pdf_pagina_libre(p);
            }
            pdf_cerrar(d);
        }
        b_liberar(&b);
    }
    {
        Buf b = {0};
        size_t off[8] = {0};
        escribir_base(&b, off, "[3 0 R]", "1", "5 0 R", " /MediaBox [0 0 50 40]");
        off[5] = b.n;
        b_texto(&b, "5 0 obj\n<< /MediaBox [0 0 999 999] /Rotate 180 >>\nendobj\n");
        xref_clasica_tam(&b, off, 6, 6, "");
        PdfDoc *d = abrir_buf(&b, "/Parent a un diccionario ajeno");
        if (d) {
            PdfPagina *p = pagina1_comprobar(d, "/Parent torcido");
            if (p) {
                Rect caja = pdf_pagina_caja(p);
                COMPROBAR(caja.x1 == 50 && caja.y1 == 40,
                          "/Parent torcido: manda el /MediaBox propio (%g %g)", caja.x1,
                          caja.y1);
                COMPROBAR(pdf_pagina_rotacion(p) == 180,
                          "/Parent torcido: la rotación sigue la cadena /Parent");
                pdf_pagina_libre(p);
            }
            pdf_cerrar(d);
        }
        b_liberar(&b);
    }
}

int main(void) {
    prueba_ref_cero();
    prueba_prev_circular();
    prueba_size_mentiroso();
    prueba_desplazamiento_fuera();
    prueba_length_mentirosas();
    prueba_objstm_autoreferencia();
    prueba_objstm_first_n();
    prueba_cadena_sin_cerrar();
    prueba_nombre_zz();
    prueba_array_sin_cerrar();
    prueba_diccionario_profundo();
    prueba_lzw_bomba();
    prueba_flate_truncado();
    prueba_count_mentiroso();
    prueba_arbol_ciclo();
    prueba_parent_torcido();
    if (fallos) {
        fprintf(stderr, "%d fallo(s)\n", fallos);
        return 1;
    }
    printf("test_pdf_estres: todo correcto\n");
    return 0;
}
