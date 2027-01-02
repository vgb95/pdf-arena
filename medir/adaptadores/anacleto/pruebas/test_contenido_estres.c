// test_contenido_estres.c: estrés y robustez del intérprete de contenido.
//
// Se compila y ejecuta con:
//   cc -std=c11 -Wall -Wextra -O2 -I include -I src \
//      pruebas/test_contenido_estres.c src/*.c -lm -o prueba_contenido_estres
//   ./prueba_contenido_estres
//
// Cubre:
// - anidamiento de 10.000 q/Q (el estado vuelve) y un q de más que debe dar
//   error de límite, no caída;
// - Form XObjects encadenados justo en el tope de profundidad y uno más, y un
//   Form que se pinta a sí mismo (corta por profundidad, no recursa);
// - una pila de operandos de más de 65.536 valores y operadores con menos
//   argumentos de los que piden;
// - cadenas mal formadas (paréntesis sin cerrar, escape final, hexadecimal
//   impar, comentario al final), diccionarios anidados y marcas huérfanas;
// - imágenes inline con EI dentro de los datos binarios y sin EI;
// - 10 MiB de operadores triviales, con tiempo acotado y el residente estable
//   entre vueltas (una fuga de la arena se vería como un salto del máximo);
// - q/Q restaurando color de relleno y de trazo, matriz, fuente, tamaño,
//   grosor, guion y recorte.
//
// Los Form XObjects necesitan PdfObj de verdad, así que esta prueba enlaza
// también pdf.c y escribe a mano un PDF mínimo en un fichero temporal
// (pdf_abrir trabaja sobre rutas). El resto del contenido va como bytes
// sueltos, sin abrir ningún documento.
//
// Sin frameworks: main() y la macro COMPROBAR.

#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1  // struct rusage con ru_maxrss es BSD en Darwin
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

#include "anacleto.h"
#include "contenido.h"
#include "pdf.h"

static int fallos;

#define COMPROBAR(cond, ...)                            \
    do {                                                \
        if (!(cond)) {                                  \
            fallos++;                                   \
            printf("FALLO %s:%d: ", __FILE__, __LINE__); \
            printf(__VA_ARGS__);                        \
            printf("\n");                               \
        }                                               \
    } while (0)

// ------------------------------------------------------------------ búfer

typedef struct {
    uint8_t *p;
    size_t n, cap;
} Buf;

static void b_reserva(Buf *b, size_t extra) {
    size_t necesita = b->n + extra;
    if (necesita <= b->cap) return;
    size_t cap = b->cap ? b->cap : 256;
    while (cap < necesita) cap *= 2;
    uint8_t *p = realloc(b->p, cap);
    if (!p) {
        fprintf(stderr, "prueba: sin memoria\n");
        exit(2);
    }
    b->p = p;
    b->cap = cap;
}

static void b_datos(Buf *b, const void *datos, size_t n) {
    b_reserva(b, n);
    if (n) memcpy(b->p + b->n, datos, n);
    b->n += n;
}

static void b_texto(Buf *b, const char *texto) { b_datos(b, texto, strlen(texto)); }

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

static void b_libera(Buf *b) {
    free(b->p);
    b->p = NULL;
    b->n = b->cap = 0;
}

// ------------------------------------------------------------------ grabador

#define MAX_APUNTES 8

// Dispositivo que solo cuenta y apunta lo esencial de cada operación.
typedef struct {
    int n_rellenar, n_trazar, n_recortar, n_texto, n_imagen, n_sombreado;
    int n_grupo_inicio, n_grupo_fin;

    Color relleno, trazo;
    double opacidad;
    double grosor;
    int n_guion;

    char fuente[64];
    double tamano_texto;
    Matriz matriz_texto;
    char texto[256];
    size_t texto_n;

    size_t imagen_datos;
    int imagen_ancho, imagen_alto;

    Punto puntos[MAX_APUNTES];
    int n_puntos;

    size_t clips_n[MAX_APUNTES];
    Rect clips_caja[MAX_APUNTES];
    int n_clips;
} Grabador;

static void apunta_punto(Grabador *g, const RutaContenido *ruta) {
    if (!ruta || ruta->n == 0 || g->n_puntos >= MAX_APUNTES) return;
    g->puntos[g->n_puntos++] = ruta->seg[0].p0;
}

static void apunta_clip(Grabador *g, const Clip *clip) {
    if (!clip || g->n_clips >= MAX_APUNTES) return;
    g->clips_n[g->n_clips] = clip->n;
    g->clips_caja[g->n_clips] = clip->caja;
    g->n_clips++;
}

static void cb_rellenar(void *ctx, const RutaContenido *ruta, int regla, Color color,
                        double opacidad, const Clip *clip) {
    Grabador *g = ctx;
    (void)regla;
    g->n_rellenar++;
    g->relleno = color;
    g->opacidad = opacidad;
    apunta_punto(g, ruta);
    apunta_clip(g, clip);
}

static void cb_trazar(void *ctx, const RutaContenido *ruta, Color color, double opacidad,
                      double grosor, int extremo, int union_, double inglete,
                      const double *guion, int n_guion, double fase, const Clip *clip) {
    Grabador *g = ctx;
    (void)extremo;
    (void)union_;
    (void)inglete;
    (void)guion;
    (void)fase;
    g->n_trazar++;
    g->trazo = color;
    g->opacidad = opacidad;
    g->grosor = grosor;
    g->n_guion = n_guion;
    apunta_punto(g, ruta);
    apunta_clip(g, clip);
}

static void cb_recortar(void *ctx, const RutaContenido *ruta, int regla) {
    Grabador *g = ctx;
    (void)ruta;
    (void)regla;
    g->n_recortar++;
}

static void cb_texto(void *ctx, const Texto *texto, const Clip *clip) {
    Grabador *g = ctx;
    g->n_texto++;
    g->tamano_texto = texto->tamano;
    g->matriz_texto = texto->matriz;
    snprintf(g->fuente, sizeof g->fuente, "%s", texto->fuente ? texto->fuente : "");
    g->texto_n = texto->n < sizeof g->texto - 1 ? texto->n : sizeof g->texto - 1;
    if (g->texto_n) memcpy(g->texto, texto->cadena, g->texto_n);
    g->texto[g->texto_n] = 0;
    apunta_clip(g, clip);
}

static void cb_imagen(void *ctx, const ImagenPintada *imagen, const Clip *clip) {
    Grabador *g = ctx;
    (void)clip;
    g->n_imagen++;
    g->imagen_datos = imagen->n_datos;
    g->imagen_ancho = imagen->ancho;
    g->imagen_alto = imagen->alto;
}

static void cb_sombreado(void *ctx, const Sombreado *sombreado, const Clip *clip) {
    Grabador *g = ctx;
    (void)sombreado;
    (void)clip;
    g->n_sombreado++;
}

static void cb_grupo_inicio(void *ctx, const Grupo *grupo) {
    Grabador *g = ctx;
    (void)grupo;
    g->n_grupo_inicio++;
}

static void cb_grupo_fin(void *ctx) {
    Grabador *g = ctx;
    g->n_grupo_fin++;
}

static Dispositivo dispositivo_grabador(void) {
    Dispositivo d;
    memset(&d, 0, sizeof d);
    d.rellenar = cb_rellenar;
    d.trazar = cb_trazar;
    d.recortar = cb_recortar;
    d.texto = cb_texto;
    d.imagen = cb_imagen;
    d.sombreado = cb_sombreado;
    d.grupo_inicio = cb_grupo_inicio;
    d.grupo_fin = cb_grupo_fin;
    return d;
}

// ------------------------------------------------------------------ ayudas

static AEstado ejecuta_bytes(Grabador *g, const void *datos, size_t n,
                             const AjustesContenido *ajustes) {
    Dispositivo d = dispositivo_grabador();
    return contenido_ejecutar_bytes(NULL, (const uint8_t *)datos, n, NULL, &d, g, ajustes);
}

static AEstado ejecuta_texto(Grabador *g, const char *texto) {
    return ejecuta_bytes(g, texto, strlen(texto), NULL);
}

static int cerca(double a, double b) { return fabs(a - b) < 1e-6; }

// Con ASan el detector de fugas es ASan y su cuarentena hace crecer el residente
// entre vueltas aunque no haya fuga: allí solo se comprueba el tiempo.
#if defined(__SANITIZE_ADDRESS__)
#define CON_ASAN 1
#elif defined(__has_feature)
#if __has_feature(address_sanitizer)
#define CON_ASAN 1
#endif
#endif
#ifndef CON_ASAN
#define CON_ASAN 0
#endif

#if !CON_ASAN
// Máximo residente del proceso. En macOS ru_maxrss viene en bytes y en Linux en
// KiB; se normaliza a bytes.
static size_t rss_maximo(void) {
    struct rusage uso;
    if (getrusage(RUSAGE_SELF, &uso) != 0) return 0;
#ifdef __APPLE__
    return (size_t)uso.ru_maxrss;
#else
    return (size_t)uso.ru_maxrss * 1024;
#endif
}
#endif

// ------------------------------------------------------------------ 10 MiB

// 10 MiB de operadores triviales: una cadena de texto, q y Q.
static uint8_t *contenido_trivial(size_t *n) {
    static const char ciclo[] = "(x) Tj q Q\n";
    const size_t tam_ciclo = sizeof ciclo - 1;
    const size_t total = (size_t)10 << 20;
    uint8_t *p = malloc(total);
    if (!p) {
        fprintf(stderr, "prueba: sin memoria\n");
        exit(2);
    }
    size_t pos = 0;
    while (pos + tam_ciclo <= total) {
        memcpy(p + pos, ciclo, tam_ciclo);
        pos += tam_ciclo;
    }
    memset(p + pos, '\n', total - pos);
    *n = total;
    return p;
}

static void prueba_diez_megas(void) {
    size_t n = 0;
    uint8_t *datos = contenido_trivial(&n);

    // Tres vueltas: si el intérprete no liberase su arena al terminar, el
    // máximo residente crecería unas decenas de MB en cada una. ru_maxrss es
    // un tope histórico, así que una fuga se ve como un salto del máximo.
#if !CON_ASAN
    size_t rss_primera = 0;
#endif
    double inicio = ahora();
    for (int vuelta = 0; vuelta < 3; vuelta++) {
        Grabador g;
        memset(&g, 0, sizeof g);
        AEstado e = ejecuta_bytes(&g, datos, n, NULL);
        COMPROBAR(e == A_OK, "10 MB: estado %d en la vuelta %d", (int)e, vuelta);
        COMPROBAR(g.n_texto > 0 && g.n_rellenar == 0, "10 MB: %d textos y %d rellenos",
                  g.n_texto, g.n_rellenar);
#if !CON_ASAN
        if (vuelta == 0) rss_primera = rss_maximo();
#endif
    }
    double segundos = ahora() - inicio;
#if CON_ASAN
    COMPROBAR(segundos < 60.0, "10 MB: tarda %.2f s", segundos);
#else
    size_t rss_final = rss_maximo();
    COMPROBAR(segundos < 10.0, "10 MB: tarda %.2f s", segundos);
    // Una fuga de la arena serían ~30 MB por vuelta: 16 MB de margen deja
    // pasar el ruido del asignador y sigue viendo la fuga.
    COMPROBAR(rss_final < rss_primera + ((size_t)16 << 20),
             "10 MB: el residente no crece (%zu -> %zu), posible fuga", rss_primera,
             rss_final);
#endif
    free(datos);
}

// ------------------------------------------------------------------ q/Q

static void prueba_qq_profundo(void) {
    Buf b = {0};
    // Color de fuera: tras los 10.000 Q el estado debe volver a este rojo, no
    // quedarse en el verde que se fija dentro.
    b_texto(&b, "1 0 0 rg ");
    for (int i = 0; i < 10000; i++) b_texto(&b, "q ");
    b_texto(&b, "2 0 0 2 0 0 cm 0 1 0 rg ");
    for (int i = 0; i < 10000; i++) b_texto(&b, "Q ");
    b_texto(&b, "Q 10 0 m f");

    Grabador g;
    memset(&g, 0, sizeof g);
    AEstado e = ejecuta_bytes(&g, b.p, b.n, NULL);
    COMPROBAR(e == A_OK, "q/Q 10.000: estado %d", (int)e);
    COMPROBAR(g.n_rellenar == 1, "q/Q 10.000: un relleno (%d)", g.n_rellenar);
    COMPROBAR(cerca(g.relleno.r, 1) && cerca(g.relleno.g, 0) && cerca(g.relleno.b, 0),
              "q/Q 10.000: el color vuelve");
    COMPROBAR(g.n_puntos > 0 && cerca(g.puntos[0].x, 10) && cerca(g.puntos[0].y, 0),
              "q/Q 10.000: la matriz vuelve");
    b_libera(&b);

    // Un q más que el tope de la pila de estado: error de límite, no caída.
    Buf c = {0};
    for (int i = 0; i < 262145; i++) b_texto(&c, "q ");
    Grabador g2;
    memset(&g2, 0, sizeof g2);
    e = ejecuta_bytes(&g2, c.p, c.n, NULL);
    COMPROBAR(e == A_ERR_LIMITE, "q/Q al tope: %d (se esperaba límite)", (int)e);
    b_libera(&c);
}

// ------------------------------------------------------------------ pila

static void prueba_pila_operandos(void) {
    Buf b = {0};
    Grabador g;
    memset(&g, 0, sizeof g);
    for (int i = 0; i < 524289; i++) b_texto(&b, "0 ");
    AEstado e = ejecuta_bytes(&g, b.p, b.n, NULL);
    COMPROBAR(e == A_ERR_LIMITE, "pila: 524.289 operandos cortan (%d)", (int)e);

    // 524.286 valores de fondo y dos más que consume m: justo el tope.
    b.n = 0;
    for (int i = 0; i < 524286; i++) b_texto(&b, "0 ");
    b_texto(&b, "7 8 m f");
    memset(&g, 0, sizeof g);
    e = ejecuta_bytes(&g, b.p, b.n, NULL);
    COMPROBAR(e == A_OK, "pila: 524.288 operandos caben (%d)", (int)e);
    COMPROBAR(g.n_rellenar == 1, "pila: el relleno final");
    COMPROBAR(g.n_puntos == 1 && cerca(g.puntos[0].x, 7) && cerca(g.puntos[0].y, 8),
              "pila: m usa la cima");
    b_libera(&b);

    // Cada operador con menos argumentos de los que pide: no debe leer fuera
    // de la pila ni caer. El camino final sí se pinta.
    Grabador h;
    memset(&h, 0, sizeof h);
    e = ejecuta_texto(&h,
                      "1 2 3 c 1 2 cm Tf TJ d gs Do sh 1 2 3 \" k K 1 2 v 1 y re "
                      "10 w J j M i ri d0 d1 MP DP BMC BDC cs CS sc scn SC SCN "
                      "1 2 m 3 4 l f");
    COMPROBAR(e == A_OK, "argumentos de menos: estado %d", (int)e);
    COMPROBAR(h.n_rellenar == 1, "argumentos de menos: el camino final se pinta (%d)",
              h.n_rellenar);

    // Valores compuestos y marcas sin cerrar.
    memset(&h, 0, sizeof h);
    e = ejecuta_texto(&h, "[ 1 2 3 ] f << /A 1 >> f [ 1 2 << /A");
    COMPROBAR(e == A_OK, "valores sin cerrar: estado %d", (int)e);
    COMPROBAR(h.n_rellenar == 0, "valores: sin camino no hay relleno");
}

// ------------------------------------------------------------------ cadenas

static void prueba_cadenas(void) {
    Grabador g;
    AEstado e;

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "(sin cerrar");
    COMPROBAR(e == A_OK, "cadena sin cerrar: estado %d", (int)e);

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "(escape final\\");
    COMPROBAR(e == A_OK, "escape final: estado %d", (int)e);

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "(((((((((((((((((((( sin cerrar");
    COMPROBAR(e == A_OK, "paréntesis anidados sin cerrar: estado %d", (int)e);

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "<414> Tj");
    COMPROBAR(e == A_OK && strcmp(g.texto, "A@") == 0,
              "hexadecimal impar: estado %d, texto \"%s\"", (int)e, g.texto);

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "<41 4 zz> Tj");
    COMPROBAR(e == A_OK && strcmp(g.texto, "A@") == 0,
              "hexadecimal con basura: estado %d, texto \"%s\"", (int)e, g.texto);

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "<414");
    COMPROBAR(e == A_OK, "hexadecimal sin '>': estado %d", (int)e);

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "% comentario al final sin salto");
    COMPROBAR(e == A_OK, "comentario final: estado %d", (int)e);

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "() Tj");
    COMPROBAR(e == A_OK && g.n_texto == 0, "cadena vacía: sin llamada de texto");

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "(\\777) Tj");
    COMPROBAR(e == A_OK && g.texto_n == 1 && (unsigned char)g.texto[0] == 0xFF,
              "octal fuera de rango: estado %d, %zu bytes", (int)e, g.texto_n);

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "<< /A << /B << /C [1 2 3] >> >> >>");
    COMPROBAR(e == A_OK, "diccionarios anidados: estado %d", (int)e);

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, ">> ] >> ]");
    COMPROBAR(e == A_OK, ">> huérfano: estado %d", (int)e);

    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "<< /A 1 ] >> [ 2 3 >> ]");
    COMPROBAR(e == A_OK, "marcas mezcladas: estado %d", (int)e);
}

// ------------------------------------------------------------------ imágenes inline

static void prueba_imagenes_inline(void) {
    Grabador g;
    AEstado e;

    static const uint8_t normal[] =
        "BI /W 2 /H 2 /BPC 8 /CS /G ID " "\x01\x02\x03\x04" " EI";
    memset(&g, 0, sizeof g);
    e = ejecuta_bytes(&g, normal, sizeof normal - 1, NULL);
    COMPROBAR(e == A_OK && g.n_imagen == 1, "inline normal: estado %d, %d imágenes",
              (int)e, g.n_imagen);
    COMPROBAR(g.imagen_ancho == 2 && g.imagen_alto == 2 && g.imagen_datos == 4,
              "inline normal: %dx%d, %zu datos", g.imagen_ancho, g.imagen_alto,
              g.imagen_datos);

    // Un EI dentro de los datos binarios no corta si no lo rodean espacios.
    static const uint8_t ei_pegado[] =
        "BI /W 1 /H 1 /BPC 8 /CS /G ID " "\x01" "EI" "\x02" " EI";
    memset(&g, 0, sizeof g);
    e = ejecuta_bytes(&g, ei_pegado, sizeof ei_pegado - 1, NULL);
    COMPROBAR(e == A_OK && g.n_imagen == 1, "EI pegado: estado %d, %d imágenes",
              (int)e, g.n_imagen);
    COMPROBAR(g.imagen_datos == 4, "EI pegado: %zu datos", g.imagen_datos);

    // Rodeado de espacios, EI sí es el final: la ambigüedad es del formato y lo
    // que importa es no caer y seguir interpretando el resto.
    static const uint8_t ei_entre_espacios[] =
        "BI /W 1 /H 1 /BPC 8 /CS /G ID " "\x01" " EI " "\x02" " EI";
    memset(&g, 0, sizeof g);
    e = ejecuta_bytes(&g, ei_entre_espacios, sizeof ei_entre_espacios - 1, NULL);
    COMPROBAR(e == A_OK && g.n_imagen == 1, "EI entre espacios: estado %d, %d imágenes",
              (int)e, g.n_imagen);
    COMPROBAR(g.imagen_datos == 1, "EI entre espacios: %zu datos", g.imagen_datos);

    // Sin EI: los datos llegan hasta el final del contenido.
    static const uint8_t sin_ei[] = "BI /W 1 /H 1 /BPC 8 /CS /G ID " "\x01\x02";
    memset(&g, 0, sizeof g);
    e = ejecuta_bytes(&g, sin_ei, sizeof sin_ei - 1, NULL);
    COMPROBAR(e == A_OK && g.n_imagen == 1, "sin EI: estado %d, %d imágenes", (int)e,
              g.n_imagen);
    COMPROBAR(g.imagen_datos == 2, "sin EI: %zu datos", g.imagen_datos);

    // ID final, sin datos.
    static const uint8_t id_final[] = "BI /W 1 /H 1 ID";
    memset(&g, 0, sizeof g);
    e = ejecuta_bytes(&g, id_final, sizeof id_final - 1, NULL);
    COMPROBAR(e == A_OK && g.n_imagen == 1 && g.imagen_datos == 0,
              "ID final: estado %d, %d imágenes, %zu datos", (int)e, g.n_imagen,
              g.imagen_datos);

    // Sin ID: no es una imagen y no se cuelga.
    static const uint8_t sin_id[] = "BI /W 1 /H 1";
    memset(&g, 0, sizeof g);
    e = ejecuta_bytes(&g, sin_id, sizeof sin_id - 1, NULL);
    COMPROBAR(e == A_OK && g.n_imagen == 0, "sin ID: estado %d, %d imágenes", (int)e,
              g.n_imagen);

    // El espacio que sigue a ID puede ser CRLF.
    static const uint8_t crlf[] = "BI /W 1 /H 1 ID\r\n" "\x01" " EI";
    memset(&g, 0, sizeof g);
    e = ejecuta_bytes(&g, crlf, sizeof crlf - 1, NULL);
    COMPROBAR(e == A_OK && g.n_imagen == 1 && g.imagen_datos == 1,
              "ID con CRLF: estado %d, %zu datos", (int)e, g.imagen_datos);

    // Un array como valor de /CS no rompe la lectura del diccionario.
    static const uint8_t cs_array[] = "BI /W 2 /H 1 /CS [/G] ID " "\x07" " EI";
    memset(&g, 0, sizeof g);
    e = ejecuta_bytes(&g, cs_array, sizeof cs_array - 1, NULL);
    COMPROBAR(e == A_OK && g.n_imagen == 1 && g.imagen_ancho == 2 && g.imagen_alto == 1,
              "CS array: estado %d, %dx%d", (int)e, g.imagen_ancho, g.imagen_alto);
}

// ------------------------------------------------------------------ Forms
//
// Los Form XObjects solo existen dentro de un documento: se escribe a mano un
// PDF mínimo con tres páginas y una cadena de Forms que se llama de una en una.

enum {
    FORM_N = 513,                          // Forms de la cadena
    OBJ_RECURSOS = 6,                      // un único diccionario de recursos
    OBJ_CONTENIDO = 7,                     // 7, 8 y 9: contenido de las páginas
    OBJ_FORM_1 = 10,                       // 10..522: F1..F513
    OBJ_FORM_BUCLE = OBJ_FORM_1 + FORM_N,  // 523: el Form que se pinta a sí mismo
    OBJ_ULTIMO = OBJ_FORM_BUCLE,
};

static void xref(Buf *b, const size_t *off, int n) {
    size_t inicio = b->n;
    b_texto(b, "xref\n0 ");
    b_printf(b, "%d\n", n);
    b_texto(b, "0000000000 65535 f \n");
    for (int i = 1; i < n; i++) b_printf(b, "%010zu 00000 n \n", off[i]);
    b_texto(b, "trailer\n<< /Size ");
    b_printf(b, "%d /Root 1 0 R >>\nstartxref\n%zu\n%%%%EOF\n", n, inicio);
}

static void escribe_formularios(Buf *b, size_t *off) {
    b_texto(b, "%PDF-1.7\n");
    off[1] = b->n;
    b_texto(b, "1 0 obj\n<< /Type /Catalog /Pages 2 0 R >>\nendobj\n");
    off[2] = b->n;
    b_texto(b,
            "2 0 obj\n<< /Type /Pages /Kids [3 0 R 4 0 R 5 0 R] /Count 3 >>\nendobj\n");

    for (int i = 0; i < 3; i++) {
        int pagina = 3 + i;
        int contenido = OBJ_CONTENIDO + i;
        off[pagina] = b->n;
        b_printf(b,
                 "%d 0 obj\n<< /Type /Page /Parent 2 0 R /MediaBox [0 0 100 100] "
                 "/Resources %d 0 R /Contents %d 0 R >>\nendobj\n",
                 pagina, OBJ_RECURSOS, contenido);
    }

    off[OBJ_RECURSOS] = b->n;
    b_texto(b, "6 0 obj\n<< /XObject << ");
    for (int k = 1; k <= FORM_N; k++) b_printf(b, "/F%d %d 0 R ", k, OBJ_FORM_1 + k - 1);
    b_printf(b, "/Yo %d 0 R >> >>\nendobj\n", OBJ_FORM_BUCLE);

    // Página 1: 512 Forms (empieza en F2); página 2: 513 (empieza en F1);
    // página 3: el Form que se pinta a sí mismo.
    static const char *contenidos[3] = {"/F2 Do 0 0 m f", "/F1 Do", "/Yo Do"};
    for (int i = 0; i < 3; i++) {
        off[OBJ_CONTENIDO + i] = b->n;
        b_printf(b, "%d 0 obj\n<< /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 OBJ_CONTENIDO + i, strlen(contenidos[i]), contenidos[i]);
    }

    for (int k = 1; k <= FORM_N; k++) {
        int objeto = OBJ_FORM_1 + k - 1;
        char contenido[32];
        if (k < FORM_N) snprintf(contenido, sizeof contenido, "/F%d Do", k + 1);
        else snprintf(contenido, sizeof contenido, "0 0 m f");  // pinta en el fondo
        off[objeto] = b->n;
        b_printf(b,
                 "%d 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 10 10] "
                 "/Resources %d 0 R /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
                 objeto, OBJ_RECURSOS, strlen(contenido), contenido);
    }

    static const char bucle[] = "/Yo Do";
    off[OBJ_FORM_BUCLE] = b->n;
    b_printf(b,
             "%d 0 obj\n<< /Type /XObject /Subtype /Form /BBox [0 0 10 10] "
             "/Resources %d 0 R /Length %zu >>\nstream\n%s\nendstream\nendobj\n",
             OBJ_FORM_BUCLE, OBJ_RECURSOS, strlen(bucle), bucle);

    xref(b, off, OBJ_ULTIMO + 1);
}

// Escribe el búfer a un temporal y devuelve su ruta (0 si falla).
static int escribe_temporal(const Buf *b, char *ruta, size_t cap) {
    const char *dir = getenv("TMPDIR");
    if (!dir || !*dir) dir = ".";
    int escrito = snprintf(ruta, cap, "%s/anacleto_contenido_XXXXXX", dir);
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

static void prueba_formularios(void) {
    Buf b = {0};
    size_t off[OBJ_ULTIMO + 1];
    memset(off, 0, sizeof off);
    escribe_formularios(&b, off);

    char ruta[4096];
    int listo = escribe_temporal(&b, ruta, sizeof ruta);
    COMPROBAR(listo == 0, "formularios: no se pudo escribir el temporal");
    b_libera(&b);
    if (listo != 0) return;

    PdfDoc *doc = NULL;
    AEstado e = pdf_abrir(ruta, &doc);
    unlink(ruta);  // el mmap sigue vivo
    COMPROBAR(e == A_OK && doc != NULL, "formularios: abre el PDF mínimo (%d)", (int)e);
    if (!doc) return;

    // Cadena de 512 Forms: justo el tope por defecto.
    PdfPagina *pagina = pdf_pagina(doc, 1);
    COMPROBAR(pagina != NULL, "formularios: página 1");
    if (pagina) {
        Grabador g;
        memset(&g, 0, sizeof g);
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pagina, &d, &g);
        COMPROBAR(e == A_OK, "formularios: 512 niveles terminan (%d)", (int)e);
        COMPROBAR(g.n_recortar == 512, "formularios: 512 cajas recortadas (%d)",
                  g.n_recortar);
        // El Form del fondo pinta con los 512 recortes acumulados; el relleno
        // de la página, ya fuera de la cadena, sin ninguno.
        COMPROBAR(g.n_rellenar == 2, "formularios: dos rellenos (%d)", g.n_rellenar);
        COMPROBAR(g.n_clips == 2 && g.clips_n[0] == 512 && g.clips_n[1] == 0,
                  "formularios: el recorte del Form se aplica y se libera (%zu, %zu)",
                  g.n_clips > 0 ? g.clips_n[0] : 0, g.n_clips > 1 ? g.clips_n[1] : 0);
        pdf_pagina_libre(pagina);
    }

    // Cadena de 513: un nivel más del tope, debe cortar con error.
    pagina = pdf_pagina(doc, 2);
    COMPROBAR(pagina != NULL, "formularios: página 2");
    if (pagina) {
        Grabador g;
        memset(&g, 0, sizeof g);
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pagina, &d, &g);
        COMPROBAR(e == A_ERR_LIMITE, "formularios: 513 niveles cortan (%d)", (int)e);
        pdf_pagina_libre(pagina);
    }

    // Un Form que se pinta a sí mismo: corta por profundidad, no recursa.
    pagina = pdf_pagina(doc, 3);
    COMPROBAR(pagina != NULL, "formularios: página 3");
    if (pagina) {
        Grabador g;
        memset(&g, 0, sizeof g);
        Dispositivo d = dispositivo_grabador();
        e = contenido_ejecutar(doc, pagina, &d, &g);
        COMPROBAR(e == A_ERR_LIMITE, "formularios: el bucle corta (%d)", (int)e);
        pdf_pagina_libre(pagina);
    }

    pdf_cerrar(doc);
}

// ------------------------------------------------------------------ estado

static void prueba_estado(void) {
    Grabador g;
    AEstado e;

    // Colores de relleno y de trazo.
    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "1 0 0 rg 0 1 0 RG q 0 0 1 rg 0 0 0 RG Q 0 0 m f 10 0 l S");
    COMPROBAR(e == A_OK, "estado: colores (%d)", (int)e);
    COMPROBAR(cerca(g.relleno.r, 1) && cerca(g.relleno.g, 0) && cerca(g.relleno.b, 0),
              "estado: Q restaura el relleno");
    COMPROBAR(cerca(g.trazo.r, 0) && cerca(g.trazo.g, 1) && cerca(g.trazo.b, 0),
              "estado: Q restaura el trazo");

    // Matriz.
    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "q 2 0 0 2 100 100 cm 5 5 m f Q 10 0 m f");
    COMPROBAR(e == A_OK, "estado: matriz (%d)", (int)e);
    COMPROBAR(g.n_puntos == 2, "estado: dos rellenos (%d)", g.n_puntos);
    COMPROBAR(g.n_puntos > 0 && cerca(g.puntos[0].x, 110) && cerca(g.puntos[0].y, 110),
              "estado: la matriz dentro de q");
    COMPROBAR(g.n_puntos > 1 && cerca(g.puntos[1].x, 10) && cerca(g.puntos[1].y, 0),
              "estado: Q restaura la matriz");

    // Fuente y tamaño.
    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "BT /F1 10 Tf q /F2 20 Tf Q (A) Tj ET");
    COMPROBAR(e == A_OK, "estado: fuente (%d)", (int)e);
    COMPROBAR(strcmp(g.fuente, "F1") == 0, "estado: Q restaura la fuente (\"%s\")",
              g.fuente);
    COMPROBAR(cerca(g.tamano_texto, 10), "estado: Q restaura el tamaño (%g)",
              g.tamano_texto);

    // Grosor y guion.
    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "5 w [3 2] 1 d q 1 w [5] 0 d Q 10 0 m S");
    COMPROBAR(e == A_OK, "estado: trazo (%d)", (int)e);
    COMPROBAR(cerca(g.grosor, 5), "estado: Q restaura el grosor (%g)", g.grosor);
    COMPROBAR(g.n_guion == 2, "estado: Q restaura el guion (%d)", g.n_guion);

    // Recorte: dentro del q hay dos recortes; cada Q quita el suyo.
    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g,
                      "q 0 0 200 200 re W n q 0 0 50 50 re W n 1 1 m f "
                      "Q 2 2 m f Q 3 3 m f");
    COMPROBAR(e == A_OK, "estado: recorte (%d)", (int)e);
    COMPROBAR(g.n_recortar == 2, "estado: dos avisos de recorte (%d)", g.n_recortar);
    COMPROBAR(g.n_clips == 3, "estado: tres rellenos con clip (%d)", g.n_clips);
    COMPROBAR(g.n_clips > 0 && g.clips_n[0] == 2, "estado: dos recortes dentro");
    COMPROBAR(g.n_clips > 0 && cerca(g.clips_caja[0].x0, 0) && cerca(g.clips_caja[0].x1, 50),
              "estado: caja del recorte interno");
    COMPROBAR(g.n_clips > 1 && g.clips_n[1] == 1, "estado: Q quita un recorte");
    COMPROBAR(g.n_clips > 1 && cerca(g.clips_caja[1].x1, 200), "estado: caja tras el primer Q");
    COMPROBAR(g.n_clips > 2 && g.clips_n[2] == 0, "estado: Q quita el último recorte");

    // Q sin q y q sin Q: no rompen.
    memset(&g, 0, sizeof g);
    e = ejecuta_texto(&g, "Q Q 0 0 m f q 1 0 0 rg");
    COMPROBAR(e == A_OK, "estado: q/Q desequilibrados (%d)", (int)e);
    COMPROBAR(g.n_rellenar == 1, "estado: el relleno tras los Q de más");
}

int main(void) {
    // Primero: la comprobación de fugas compara el máximo residente.
    prueba_diez_megas();
    prueba_qq_profundo();
    prueba_pila_operandos();
    prueba_cadenas();
    prueba_imagenes_inline();
    prueba_formularios();
    prueba_estado();
    printf("pruebas de estrés de contenido: %d fallos\n", fallos);
    return fallos ? 1 : 0;
}
