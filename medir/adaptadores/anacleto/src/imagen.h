// Módulo de imágenes de Anacleto.
//
// Ataca el gigapixel: una imagen RGB de 46.341 x 46.341 px (2.147.488.281
// píxeles, más de 2^31, 6 GB sin comprimir) con Flate de nivel 1. Se
// descomprime por filas y se reduce por media de cajas mientras se lee: nunca
// se guarda la imagen entera. Los tamaños y los contadores son de 64 bits.
// Cubre además los espacios de color (DeviceGray/RGB/CMYK, Indexed y ICCBased a
// través de su /Alternate), /Decode, /ImageMask, /SMask, los predictores
// PNG/TIFF y los filtros ASCIIHex, ASCII85, RunLength y LZW (DCT/JPX se
// rechazan de momento), y el dibujo bilineal en el lienzo.
#ifndef ANACLETO_IMAGEN_H
#define ANACLETO_IMAGEN_H

#include "anacleto.h"

// Tipos del documento, que define el analizador.
typedef struct PdfObj PdfObj;
typedef struct PdfDoc PdfDoc;

// Lienzo mínimo mientras no exista raster.h: RGB de 8 bits, filas de ancho*3.
// En cuanto raster.h exista se incluye él y este bloque desaparece. El dibujo
// solo usa los campos ancho, alto y datos.
#if defined(__has_include)
#  if __has_include("raster.h")
#    include "raster.h"
#  else
#    define IMAGEN_LIENZO_PROPIO 1
#  endif
#else
#  define IMAGEN_LIENZO_PROPIO 1
#endif
#ifdef IMAGEN_LIENZO_PROPIO
typedef struct {
    int ancho, alto;
    uint8_t *datos;  // RGB de 8 bits, filas de ancho*3
} Lienzo;
#endif

// Filtros de flujo que entiende el módulo.
typedef enum {
    IM_FILTRO_CRUDO = 0,
    IM_FILTRO_FLATE,
    IM_FILTRO_ASCIIHEX,
    IM_FILTRO_ASCII85,
    IM_FILTRO_RUNLENGTH,
    IM_FILTRO_LZW,
    IM_FILTRO_DCT,  // rechazado de momento
    IM_FILTRO_JPX,  // rechazado de momento
    IM_FILTRO_OTRO  // desconocido: se rechaza
} ImFiltro;

// Espacio de color de una muestra (o de la paleta de Indexed).
typedef enum {
    IM_ESPACIO_GRAY = 0,
    IM_ESPACIO_RGB,
    IM_ESPACIO_CMYK
} ImEspacio;

// Imagen PDF ya desreferenciada del diccionario; la rellena el puente con el
// analizador (pdf_imagen_fuente). Todo lo que puede ser enorme es de 64 bits.
typedef struct FuenteImagen {
    int64_t ancho, alto;       // píxeles; se admite hasta 2^31-1 por lado
    int bpc;                   // bits por componente: 1, 2, 4 u 8
    int componentes;           // muestras por píxel del flujo: 1, 3 o 4
    ImEspacio espacio;         // espacio de la muestra, o de la paleta si Indexed
    int indexed;               // 1 si cada muestra es un índice de paleta
    int n_entradas;            // Indexed: entradas de la paleta (1..256)
    const uint8_t *paleta;     // Indexed: n_entradas * componentes(espacio) bytes
    const double *decodifica;  // /Decode: 2 valores por componente, o NULL
    int mascara;               // /ImageMask: esténcil de 1 bit
    Color relleno;             // /ImageMask: color con que se pinta
    const uint8_t *datos;      // flujo tal cual llega (sin desescapar)
    size_t n_datos;
    ImFiltro filtros[4];       // en el orden en que se decodifican
    int n_filtros;
    int predictor;             // 1 (nada), 2 (TIFF) o 10..15 (PNG)
    int columnas;              // /Columns del predictor (0 = ancho)
    int colores;               // /Colors (0 = componentes)
    int bpc_predictor;         // /BitsPerComponent del predictor (0 = bpc)
    int lzw_sin_temprano;       // /EarlyChange 0
    const struct FuenteImagen *smask;  // /SMask suave, o NULL
} FuenteImagen;

// Imagen ya reducida: es lo único que se materializa.
typedef struct {
    int ancho, alto;
    uint8_t *rgb;   // 3 bytes por píxel
    uint8_t *alfa;  // 1 byte por píxel, o NULL si es opaca
} ImagenReducida;

// Contadores de 64 bits: píxeles de la fuente y bytes de muestra.
typedef struct {
    uint64_t pixeles;
    uint64_t bytes;
} CuentaImagen;

// Mide sin decodificar (y comprueba desbordamientos). Para pruebas y diagnóstico.
AEstado imagen_medir(const FuenteImagen *f, CuentaImagen *cuenta);

// Decodifica reduciendo por media de cajas a ancho x alto (nunca amplía: si se
// pide más que la fuente, se queda en el tamaño de la fuente). Lee fila a fila.
AEstado imagen_decodificar(const FuenteImagen *f, int ancho, int alto, ImagenReducida *salida);
AEstado imagen_decodificar_con(const FuenteImagen *f, int ancho, int alto,
                               ImagenReducida *salida, CuentaImagen *cuenta);
void imagen_reducida_liberar(ImagenReducida *im);

// Dibuja una imagen ya reducida con interpolación bilineal, transformada por m
// y recortada a clip (coordenadas del lienzo; rect_vacio() = sin recorte).
AEstado imagen_dibujar_reducida(const ImagenReducida *im, Lienzo *l, Matriz m, Rect clip);

// Dibuja un objeto de imagen PDF en el lienzo.
AEstado imagen_dibujar(PdfDoc *d, const PdfObj *obj, Lienzo *l, Matriz m, Rect clip);

// Puente con el analizador: rellena f con el diccionario y el flujo de obj
// (resolviendo referencias, /SMask, ICCBased -> /Alternate, etc.). Lo
// implementa el módulo del analizador o el adaptador de la arena.
AEstado pdf_imagen_fuente(PdfDoc *d, const PdfObj *obj, FuenteImagen *f);

#endif  // ANACLETO_IMAGEN_H
