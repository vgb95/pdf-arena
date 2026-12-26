// Módulo de imágenes de Anacleto.
//
// Ataca el gigapixel: una imagen RGB de 46.341 x 46.341 px (2.147.488.281
// píxeles, más de 2^31, 6 GB sin comprimir) con Flate de nivel 1. Se
// descomprime por filas y se reduce por media de cajas mientras se lee: nunca
// se guarda la imagen entera. Los tamaños y los contadores son de 64 bits.
// Cubre además los espacios de color (DeviceGray/RGB/CMYK, Indexed y ICCBased a
// través de su /Alternate), /Decode, /ImageMask, /SMask, /Mask (imagen o clave
// de color), los predictores PNG/TIFF y los filtros ASCIIHex, ASCII85,
// RunLength y LZW (DCT/JPX se rechazan de momento), y el dibujo bilineal en el
// lienzo.
#ifndef ANACLETO_IMAGEN_H
#define ANACLETO_IMAGEN_H

#include "anacleto.h"

// Tipos del documento, que define el analizador.
typedef struct PdfObj PdfObj;
typedef struct PdfDoc PdfDoc;

// Lienzo del rasterizador (RGBA premultiplicado, U8 o F32, con paso de fila).
#include "raster.h"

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
//
// Propiedad de la memoria: datos, paleta, decodifica, smask, mascara_dura y
// clave_color apuntan a lo que reserva el puente. El módulo no las libera ni
// las copia mientras decodifica, y deben seguir vivas durante toda la
// decodificación. Los búferes de datos (datos y el de cada /SMask o /Mask de
// imagen) los libera quien llama a pdf_imagen_fuente; imagen_dibujar, como
// consumidor final, ya lo hace al terminar.
// n_paleta, n_decodifica y n_clave_color declaran cuántos bytes/valores
// válidos hay en cada una para poder validarlas.
typedef struct FuenteImagen {
    int64_t ancho, alto;       // píxeles; se admite hasta 2^31-1 por lado
    int bpc;                   // bits por componente: 1, 2, 4 u 8
    int componentes;           // muestras por píxel del flujo: 1, 3 o 4
    ImEspacio espacio;         // espacio de la muestra, o de la paleta si Indexed
    int indexed;               // 1 si cada muestra es un índice de paleta
    int n_entradas;            // Indexed: entradas de la paleta (1..256)
    const uint8_t *paleta;     // Indexed: n_entradas * componentes(espacio) bytes
    size_t n_paleta;           // bytes válidos de paleta
    const double *decodifica;  // /Decode: 2 valores por componente, o NULL
    int n_decodifica;          // valores válidos de decodifica (2 por componente)
    int mascara;               // /ImageMask: esténcil de 1 bit
    Color relleno;             // /ImageMask: color premultiplicado (su alfa es /ca)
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
    // /Mask dura, que se aplica al alfa como el /SMask. El puente la rellena
    // con una de las dos formas (el /Mask es una cosa u otra):
    // - mascara_dura: imagen del flujo /Mask, de 1 bit y con /ImageMask
    //   implícita (bpc 1, componentes 1); su /Decode se respeta.
    // - clave_color: los 2*n valores [min max] por componente del array
    //   /Mask, con n_clave_color su longitud. Se compara con la muestra tal
    //   como llega del flujo, antes de /Decode; en Indexed, con el índice.
    const struct FuenteImagen *mascara_dura;  // /Mask de imagen, o NULL
    const double *clave_color;               // /Mask de clave de color, o NULL
    int n_clave_color;                       // valores válidos de clave_color
    // Conversión opcional de color (CalGray, CalRGB, Lab, ICCBased,
    // Separation, DeviceN e Indexed sobre cualquiera de ellos). Opcional para
    // mantener imagen.c libre de dependencias de color.c/pdf.c.
    void (*color_convertir_fn)(void *ctx, const float *entrada, int n, uint8_t *rgb);
    void (*color_liberar_fn)(void *ctx);
    void *color_ctx;
    int color_componentes;  // Indexed: componentes de la paleta (0 = según espacio)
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

// Solo con -DANACLETO_PRUEBAS: fuerza la ruta NEON (1) o la escalar (0) de la
// suma de cajas para compararlas en las pruebas. Sin NEON en el destino no
// hace nada.
#ifdef ANACLETO_PRUEBAS
void imagen_ruta_neon(int activo);
#endif

// Dibuja una imagen ya reducida con interpolación bilineal, transformada por m
// y recortada a clip (coordenadas del lienzo; rect_vacio() = sin recorte).
AEstado imagen_dibujar_reducida(const ImagenReducida *im, Lienzo *l, Matriz m, Rect clip);

// Dibuja un objeto de imagen PDF en el lienzo.
AEstado imagen_dibujar(PdfDoc *d, const PdfObj *obj, Lienzo *l, Matriz m, Rect clip);
AEstado imagen_dibujar_color(PdfDoc *d, const PdfObj *obj, Lienzo *l, Matriz m, Rect clip,
                             Color relleno);

// Puente con el analizador: rellena f con el diccionario y el flujo de obj
// (resolviendo referencias, /SMask, /Mask, ICCBased -> /Alternate, etc.). Lo
// implementa el módulo del analizador o el adaptador de la arena.
AEstado pdf_imagen_fuente(PdfDoc *d, const PdfObj *obj, FuenteImagen *f);

#endif  // ANACLETO_IMAGEN_H
