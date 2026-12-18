// Espacios de color de PDF y conversión a RGB.
//
// Ataca al fractal, la malla y el abismo: allí se convierten millones de
// muestras de color. Lo caro (Indexed, funciones de tinte, /Decode con
// funciones) se evalúa una vez al crear el espacio y queda en tablas de 256
// entradas como mucho; después, convertir un píxel es multiplicar y buscar
// (color_convertir_uno).
//
// Solo depende de pdf.h para leer diccionarios PDF. Si pdf.h todavía no
// existe, el módulo compila igual y color_espacio() devuelve NULL; los
// constructores directos y las conversiones funcionan sin él.
#ifndef ANACLETO_COLOR_H
#define ANACLETO_COLOR_H

#include <stddef.h>
#include <stdint.h>

#if defined(__has_include)
#  if __has_include("pdf.h")
#    include "pdf.h"
#    define ANA_COLOR_CON_PDF 1
#  endif
#endif
#ifndef ANA_COLOR_CON_PDF
// Mientras pdf.h no exista basta con los nombres de sus tipos.
typedef struct PdfDoc PdfDoc;
typedef struct PdfObj PdfObj;
#endif

// Clase de espacio de color.
typedef enum {
    CE_NINGUNO = 0,
    CE_GRAY,        // DeviceGray
    CE_RGB,         // DeviceRGB
    CE_CMYK,        // DeviceCMYK
    CE_CALGRAY,     // CalGray
    CE_CALRGB,      // CalRGB
    CE_LAB,         // Lab
    CE_INDEXADO,    // Indexed
    CE_ICCBASED,    // ICCBased (se usa /Alternate: el perfil no se interpreta)
    CE_SEPARATION,  // Separation
    CE_DEVICEN,     // DeviceN
} ColorTipo;

// Función de tinte (Separation/DeviceN) o de transferencia: recibe n_entrada
// componentes, escribe n_salida y devuelve 1 si lo consiguió.
typedef int (*ColorFuncion)(void *ctx, int n_entrada, const float *entrada,
                           int n_salida, float *salida);

// Evaluador de funciones PDF tipo 4. Lo registra el intérprete con
// color_funcion4() porque solo él sabe ejecutar el código de la función.
typedef int (*ColorFunc4)(void *ctx, const PdfObj *funcion, int n_entrada,
                          const float *entrada, int n_salida, float *salida);

// Transferencia de /Decode para n componentes: lineal (mínimo y máximo por
// componente) o una tabla de 256 valores si la entrada es una función
// (tipos 2 y 3 evaluados aquí; tipo 4 por callback).
typedef struct {
    int n;
    float *min;     // n
    float *max;     // n
    float *dmin;    // n: dominio de la tabla
    float *dmax;    // n
    float **tabla;  // n tablas de 256 valores, o NULL por componente
} Transferencia;

typedef struct ColorEspacio ColorEspacio;

// Espacio ya preparado. Los campos son de solo lectura para quien lo usa;
// están visibles porque color_convertir_uno() debe ser inline.
struct ColorEspacio {
    ColorTipo tipo;
    int n;              // componentes de entrada
    int n_base;         // componentes del espacio base o alternativo
    uint8_t *tabla1;    // 256 colores RGB cuando n == 1, o NULL
    float escala1;      // factor de la clave de tabla1: 255 salvo en Indexed (1)
    float blanco[3];    // CalGray, CalRGB y Lab
    float negro[3];     // BlackPoint de CalGray y CalRGB
    float gamma[3];     // CalGray (gamma[0]) y CalRGB
    float matriz[9];    // CalRGB, por filas
    float rango[2];     // Lab: rango de a y b
    ColorEspacio *base; // Indexed, ICCBased, Separation y DeviceN
    int hival;          // Indexed
    uint8_t *consulta;  // Indexed: (hival + 1) * n_base componentes
    ColorFuncion tinte; // Separation y DeviceN
    void *tinte_ctx;
    int tinte_propio;   // 1 si tinte_ctx lo creó este módulo y hay que liberarlo
    int n_tinte;        // componentes que produce la función de tinte
};

// Crea el espacio que describe obj (ya sin referencias indirectas), o NULL si
// no es un espacio de color que este módulo dibuje (Pattern, por ejemplo).
ColorEspacio *color_espacio(PdfDoc *d, const PdfObj *obj);

// Convierte un color a RGB de 8 bits. entrada lleva n componentes en las
// unidades naturales de cada espacio: 0..1 salvo Lab (L de 0 a 100 y a/b en su
// rango), Indexed (el índice) y DeviceN (un tinte por componente). Los
// componentes que falten valen 0.
void color_convertir(const ColorEspacio *cs, const float *entrada, int n, uint8_t *rgb);

// Cuantiza un componente a 8 bits, recortando a 0..1 (NaN cuenta como 0).
static inline uint8_t color_byte(float x) {
    if (!(x > 0.0f)) return 0;
    if (x >= 1.0f) return 255;
    return (uint8_t)(x * 255.0f + 0.5f);
}

// Ruta rápida por píxel: usa la tabla precalculada si la hay y, si no, los
// caminos directos de Gray, RGB y CMYK. entrada debe traer cs->n componentes.
static inline void color_convertir_uno(const ColorEspacio *cs, const float *entrada, uint8_t *rgb) {
    if (!cs) {
        rgb[0] = rgb[1] = rgb[2] = 0;
        return;
    }
    if (cs->tabla1) {
        float x = entrada[0] * cs->escala1;
        unsigned i;
        if (!(x > 0.0f)) i = 0;
        else if (x >= 255.0f) i = 255;
        else i = (unsigned)(x + 0.5f);
        rgb[0] = cs->tabla1[3 * i];
        rgb[1] = cs->tabla1[3 * i + 1];
        rgb[2] = cs->tabla1[3 * i + 2];
    } else if (cs->tipo == CE_RGB) {
        rgb[0] = color_byte(entrada[0]);
        rgb[1] = color_byte(entrada[1]);
        rgb[2] = color_byte(entrada[2]);
    } else if (cs->tipo == CE_CMYK) {
        float k = 1.0f - entrada[3];
        rgb[0] = color_byte((1.0f - entrada[0]) * k);
        rgb[1] = color_byte((1.0f - entrada[1]) * k);
        rgb[2] = color_byte((1.0f - entrada[2]) * k);
    } else {
        color_convertir(cs, entrada, cs->n, rgb);
    }
}

// Constructores directos, sin pdf.h. Los que reciben `base` o `alterno` toman
// su propiedad: se liberan con el espacio (también si el constructor falla).
ColorEspacio *color_gray(void);
ColorEspacio *color_rgb(void);
ColorEspacio *color_cmyk(void);
ColorEspacio *color_calgray(const float blanco[3], const float negro[3], float gamma);
ColorEspacio *color_calrgb(const float blanco[3], const float negro[3],
                          const float gamma[3], const float matriz[9]);
ColorEspacio *color_lab(const float blanco[3], float rmin, float rmax);
ColorEspacio *color_indexado(ColorEspacio *base, int hival, const uint8_t *consulta,
                            size_t consulta_len);
ColorEspacio *color_iccbased(ColorEspacio *alterno, int n);
ColorEspacio *color_separation(ColorEspacio *alterno, ColorFuncion tinte, void *ctx);
ColorEspacio *color_devicen(ColorEspacio *alterno, int n, ColorFuncion tinte, void *ctx);

// Componentes de entrada del espacio (0 si cs es NULL).
int color_componentes(const ColorEspacio *cs);
void color_espacio_libre(ColorEspacio *cs);

// Lee un /Decode de n componentes (array de 2n números o de funciones).
Transferencia *transferencia_pdf(PdfDoc *d, const PdfObj *decode, int n);
void transferencia_aplicar(const Transferencia *t, const float *entrada, float *salida);
void transferencia_libre(Transferencia *t);

// Registra el evaluador de funciones tipo 4. Se llama una vez, antes de crear
// espacios de color; sin él, las funciones tipo 4 se tratan como identidad.
void color_funcion4(ColorFunc4 fn, void *ctx);

#endif // ANACLETO_COLOR_H
