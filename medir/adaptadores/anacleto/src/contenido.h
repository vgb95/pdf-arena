// contenido.h: intérprete de flujos de contenido de página.
//
// Traduce el contenido de una página (o de un Form XObject) a operaciones de un
// dispositivo abstracto: este módulo no rasteriza nada. Las rutas llegan al
// dispositivo en coordenadas de página (el espacio de usuario del PDF) y cada
// operación lleva la matriz y el clip vigentes ya resueltos.
#ifndef CONTENIDO_H
#define CONTENIDO_H

#include <stddef.h>
#include <stdint.h>

#include "anacleto.h"
#include "pdf.h"

// De pdf.h este módulo usa: PdfDoc, PdfPagina, PdfObj, PdfTipo con las
// constantes PDF_ARRAY, PDF_DICT, PDF_STREAM, PDF_NOMBRE, PDF_NUM, PDF_BOOL y
// PDF_CADENA; y las funciones pdf_pagina_recursos, pdf_pagina_contenido,
// pdf_pagina_caja, pdf_resolver, pdf_tipo, pdf_num, pdf_bool, pdf_nombre,
// pdf_cadena, pdf_array_len, pdf_array_get, pdf_dict_get y pdf_stream.

// ------------------------------------------------------------------ rutas

// Un segmento de camino. Las coordenadas ya están en espacio de página.
typedef enum {
    SEG_MOVER = 0,  // p0: destino
    SEG_LINEA,      // p0: destino
    SEG_CURVA,      // p0, p1: controles; p2: destino
    SEG_CERRAR,     // p0: punto inicial del subcamino
} SegTipo;

typedef struct {
    SegTipo tipo;
    Punto p0, p1, p2;
} Segmento;

// Lista de segmentos. Vive en la arena del intérprete: solo es válida durante
// la llamada al dispositivo que la recibe.
typedef struct {
    Segmento *seg;
    size_t n, cap;
    Rect caja;
} RutaContenido;

// ------------------------------------------------------------------ recortes

typedef enum {
    REGLA_NO_CERO = 0,
    REGLA_PAR = 1,
} ReglaRellenoContenido;

typedef struct {
    const RutaContenido *ruta;
    int regla;  // ReglaRellenoContenido
} Recorte;

// Clip vigente: todos los recortes acumulados (intersección) y su caja.
typedef struct {
    const Recorte *recortes;
    size_t n;
    Rect caja;  // intersección de las cajas; rect_vacio_p si no queda nada
} Clip;

// El recorte de texto (Tr 4-7) se acumula aquí como uno más: se registra al
// mostrar la cadena y q/Q lo restaura. En los modos de trazo (5 y 7) se usa el
// contorno relleno del glifo: Recorte solo lleva una regla de relleno y el
// trazador no devuelve geometría.

// ------------------------------------------------------------------ operaciones

typedef struct {
    const char *fuente;       // nombre del recurso de fuente, terminado en cero
    const PdfObj *fuente_obj; // objeto de la fuente, ya resuelto (puede ser NULL)
    double tamano;
    Matriz matriz;            // espacio de texto (em) -> página
    const uint8_t *cadena;
    size_t n;
    Color color;
    int modo_render;          // Tr
    Color color_trazo;        // si a > 0, color de trazo; si no, usa color
    double grosor_trazo;      // si > 0, grosor en espacio de usuario
    int extremo_trazo;        // line cap (0..2)
    int union_trazo;          // line join (0..2)
    double inglete_trazo;     // miter limit (si > 0)
    double interletra;        // Tc
    double interpalabra;      // Tw
    double escala_h;          // Tz/100 (si != 0)
} Texto;

typedef struct {
    const PdfObj *objeto;     // XObject de imagen; NULL en imágenes inline
    const uint8_t *datos;     // datos en bruto de la imagen inline
    size_t n_datos;
    int ancho, alto;
    int bpc;
    int componentes;
    const char *filtro;       // filtro inline ("Fl", "AHx"...) o NULL
    const char *filtros[4];   // cadena de filtros inline (si n_filtros > 0)
    int n_filtros;
    int con_mascara;          // /IM true
    int hay_decode;
    double decode[8];
    int n_decode;
    int hay_dp;
    int ccitt_k;
    int ccitt_cols;
    int ccitt_rows;
    int ccitt_align;
    int ccitt_black1;
    int ccitt_eol;
    int ccitt_eob;
    int predictor;
    int dp_colors;
    int dp_bpc;
    int dp_cols;
    Matriz matriz;            // cuadrado unidad -> página
    Color color;              // color de relleno para /ImageMask
    double opacidad;          // opacidad de relleno (/ca) para /ImageMask
} ImagenPintada;

typedef struct {
    const PdfObj *objeto;     // diccionario de sombreado, ya resuelto
    Matriz matriz;
} Sombreado;

// Relleno con patrón (/Pattern cs /P1 scn, o no coloreado
// [/Pattern /DeviceRGB] cs r g b /P1 scn). `objeto` es el patrón ya resuelto
// por el recurso /Pattern (NULL si falta), `matriz` su /Matrix compuesta con la
// CTM vigente al pintar (espacio del patrón -> página) y, en el no coloreado,
// `color_base` el color de los componentes del espacio base y `sin_color` = 1.
// Ojo al construir el Patron en el dispositivo: patron_pintar ya compone la
// /Matrix del Patron, así que o se le pone identidad y se usa esta matriz, o se
// le pone la del diccionario y se usa solo la CTM (no las dos).
typedef struct {
    const PdfObj *objeto;
    Matriz matriz;
    Color color_base;
    int sin_color;
} PatronRelleno;

typedef struct {
    const PdfObj *mascara;    // /SMask del ExtGState, ya resuelto, o NULL
    int mascara_luminancia;
    const char *fusion;       // /BM del grupo, terminado en cero ("Normal"...)
    double alfa;              // /ca vigente al abrir el grupo (alfa no estriado)
    int aislado;              // /I
    int knockout;             // /K
    Rect caja;                // /BBox del grupo, en espacio de página
    const PdfObj *objeto;     // Form XObject si el grupo proviene de Do, o NULL
    Rect bbox_local;          // /BBox del Form en su espacio local
    int hay_bbox_local;
    Matriz ctm_local;         // espacio local del Form -> espacio de página
    Matriz smask_ctm;         // CTM vigente al fijar /SMask (independiente de ctm_local)
    int hay_smask_ctm;
    int recortado;            // 1 si el /BBox quedó recortado significativamente por el clip padre
    const Clip *clip_externo; // recorte arbitrario del llamador al aislar un Form
    int hay_estado_heredado;  // 1 si los campos siguientes vienen del Estado del intérprete
    Color relleno_heredado;
    Color trazo_heredado;
    double grosor_heredado;
    int extremo_heredado;
    int union_heredado;
    double inglete_heredado;
    double opacidad_t_heredada;
} Grupo;

// Destino de las operaciones. Todos los callbacks son opcionales (NULL).
typedef struct Dispositivo {
    void (*rellenar)(void *ctx, const RutaContenido *ruta, int regla, Color color,
                     double opacidad, const Clip *clip);
    void (*trazar)(void *ctx, const RutaContenido *ruta, Color color, double opacidad,
                   double grosor, int extremo, int union_, double inglete,
                   const double *guion, int n_guion, double fase,
                   const Clip *clip);
    // Aviso de un recorte nuevo, en el momento de instalarlo. El Clip de cada
    // operación ya lo incluye, así que el dispositivo no necesita llevarlo.
    void (*recortar)(void *ctx, const RutaContenido *ruta, int regla);
    void (*texto)(void *ctx, const Texto *texto, const Clip *clip);
    void (*imagen)(void *ctx, const ImagenPintada *imagen, const Clip *clip);
    void (*sombreado)(void *ctx, const Sombreado *sombreado, const Clip *clip);
    void (*grupo_inicio)(void *ctx, const Grupo *grupo);
    void (*grupo_fin)(void *ctx);
    // Relleno con patrón. Si es NULL, el relleno con patrón no se pinta (no se
    // sustituye por el color plano anterior).
    void (*rellenar_patron)(void *ctx, const RutaContenido *ruta, int regla,
                            const PatronRelleno *patron, const Clip *clip);
    // Opcional: devuelve distinto de 0 cuando el dispositivo está omitiendo el
    // contenido de un grupo cacheado, permitiendo saltar subárboles enteros.
    int (*saltando)(void *ctx);
    // Opcional: escala máxima del dispositivo (píxeles / unidad de página),
    // para que el salto rápido de texto subpíxel conozca el tamaño real en px.
    double (*escala_dispositivo)(void *ctx);
    // Opcional: activa (k != 0) o desactiva (k == 0) el modo knockout para el
    // grupo de relleno+trazo (B/B*/b/b*) con transparencia (ISO 32000-1 §11.7.4.4).
    void (*grupo_knockout)(void *ctx, int k);
    // Opcional: trazo con CTM anisotrópica o inclinada (ISO 32000-1 §8.4.3.2);
    // recibe grosor y guiones en espacio de usuario junto con la CTM vigente.
    void (*trazar_ctm)(void *ctx, const RutaContenido *ruta, Color color,
                       double opacidad, double grosor_u, int extremo, int union_,
                       double inglete, const double *guion_u, int n_guion,
                       double fase_u, Matriz ctm, const Clip *clip);
    // Opcional: trazo con patrón de sombreado (/Pattern CS /P scn|SCN).
    void (*trazar_patron)(void *ctx, const RutaContenido *ruta,
                          const PatronRelleno *patron, double opacidad,
                          double grosor_u, int extremo, int union_,
                          double inglete, const double *guion_u, int n_guion,
                          double fase_u, Matriz ctm, const Clip *clip);
} Dispositivo;

// ------------------------------------------------------------------ límites

typedef struct {
    int64_t limite_operaciones;  // <= 0: sin límite
    int profundidad_maxima;      // <= 0: valor por defecto
} AjustesContenido;

// Por defecto no hay límite de operaciones: la arena ya corta por tiempo y un
// fractal legítimo encadena miles de millones. La profundidad sí se acota.
#define CONTENIDO_OPERACIONES_POR_DEFECTO INT64_C(0)
#define CONTENIDO_PROFUNDIDAD_POR_DEFECTO 256

// Ejecuta el contenido de una página con los límites por defecto.
AEstado contenido_ejecutar(PdfDoc *documento, PdfPagina *pagina,
                           const Dispositivo *dispositivo, void *ctx);

// Ejecuta un buffer de contenido suelto, para pruebas. `recursos` puede ser
// NULL y `ajustes` también (se usan los valores por defecto).
AEstado contenido_ejecutar_bytes(PdfDoc *documento, const uint8_t *datos,
                                 size_t n, const PdfObj *recursos,
                                 const Dispositivo *dispositivo, void *ctx,
                                 const AjustesContenido *ajustes);

#endif  // CONTENIDO_H
