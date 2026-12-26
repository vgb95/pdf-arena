// sombra.h: sombreados PDF (tipos 1 a 7) evaluados por píxel.
//
// Un sombreado PDF es una función del espacio del sombreado al color: el tipo 1
// evalúa una función sobre un dominio rectangular, los tipos 2 y 3 son
// gradientes axial y radial con /Extend, y los tipos 4 a 7 son mallas
// (Gouraud, Coons y tensor) con el color dado en cada vértice.
//
// Las funciones PDF (tipos 2, 3 y 4) no se compilan aquí: llegan ya resueltas
// por un FuncEval. El módulo solo las llama.
#ifndef SOMBRA_H
#define SOMBRA_H

#include "anacleto.h"

// ------------------------------------------------------------------ lienzo
// Vista mínima del lienzo que el sombreado necesita: tamaño, canales y datos.
typedef struct {
    int ancho, alto;        // tamaño en píxeles
    int canales;            // 1 = gris, 3 = RGB, 4 = RGBA
    unsigned char *datos;   // ancho*alto*canales, sRGB de 8 bits, fila a fila
} LienzoSombra;

// ------------------------------------------------------------------ funciones

// Evalúa una función PDF. `in` lleva `nent` valores (2 en el tipo 1, 1 en los
// tipos 2 y 3) y `out` recibe `def->ncomp` componentes en 0..1.
typedef void (*FuncEval)(void *ctx, const double *in, double *out);

// Opcional: evalúa `n` puntos de tipo 1 en lote (in[i*2..], out[i*ncomp..]).
typedef void (*FuncEvalLote)(void *ctx, const double *in, double *out, int n);

// ------------------------------------------------------------------ definición

typedef enum {
    SOMBRA_FUNCION = 1,        // función sobre el dominio
    SOMBRA_AXIAL = 2,          // gradiente axial
    SOMBRA_RADIAL = 3,         // gradiente radial
    SOMBRA_MALLA_LIBRE = 4,     // malla de Gouraud libre
    SOMBRA_MALLA_RETICULA = 5,  // malla de Gouraud en retícula
    SOMBRA_PARCHE_COONS = 6,    // malla de parches Coons
    SOMBRA_PARCHE_TENSOR = 7,   // malla de parches tensor
} SombraTipo;

// Espacio de color de salida admitido por el sombreado.
#define SOMBRA_MAX_COMP 32

// Todo lo que define un sombreado, ya normalizado por el intérprete.
//
// Los componentes de color se convierten a RGB con `a_rgb`; si es NULL se
// interpreta el número de componentes: 1 gris, 3 RGB, 4 CMYK y, para otros,
// los tres primeros componentes (ver sombra_color_estandar).
typedef struct {
    SombraTipo tipo;

    // Tipos 1, 2 y 3.
    double dominio[4];   // tipo 1: x0 x1 y0 y1, dominio de la función
    double coords[6];    // tipo 2: x0 y0 x1 y1; tipo 3: x0 y0 r0 x1 y1 r1
    int extender[2];     // tipos 2 y 3: /Extend [e0 e1]

    // Color de salida.
    int ncomp;           // componentes que devuelve la función o lleva cada vértice
    void (*a_rgb)(void *ctx, const double *comp, float rgb[3]);
    void *ctx_color;

    // Mallas (tipos 4, 5, 6 y 7): flujo de bits del sombreado, ya descomprimido.
    const unsigned char *datos;
    size_t datos_len;
    int bits_coord;      // BitsPerCoordinate (1..32)
    int bits_comp;       // BitsPerComponent (1..16)
    int bits_flag;       // BitsPerFlag (0 si el tipo 5 no lo lleva)
    double decode[4 + 2 * SOMBRA_MAX_COMP];  // /Decode: xmin xmax ymin ymax y colores
    int columnas;        // tipo 5: VerticesPerRow
    int vertices_parche; // tipos 6 y 7: VerticesPerPatch (12 o 16)
    int alinear_filas;   // tipo 5: cada fila empieza en un byte (por defecto 1)
    int con_funcion;     // tipos 4..7: 1 si cada vértice guarda t para /Function
    FuncEvalLote fn_lote; // opcional: evaluador por lotes para el tipo 1
    int hay_fondo;       // 1 si /Background se pinta antes (patrones de sombreado)
    float fondo[3];      // color RGB [0..1] de /Background
} SombraDef;

// Sombreado preparado: copia validada de una definición para dibujarla varias
// veces sin repetir la validación. No copia el flujo de bits: `def->datos`
// debe seguir vivo mientras viva el Sombra.
typedef struct Sombra Sombra;

// ------------------------------------------------------------------ dibujo

// Dibuja el sombreado sobre `l`.
//
//   m     matriz del sombreado al dispositivo: la /Matrix del sombreado
//         compuesta con la CTM. El dispositivo es el lienzo: origen arriba a
//         la izquierda, x a la derecha, y hacia abajo, centros de píxel en
//         (x + 0.5, y + 0.5).
//   clip  recorte en píxeles del lienzo, semirrectángulo [x0, x1) x [y0, y1).
//   fn    evaluador de la función de color; obligatorio en los tipos 1, 2 y 3,
//         ignorado en las mallas (el color va en los vértices).
AEstado sombra_dibujar(LienzoSombra *l, const SombraDef *def, Matriz m, Rect clip,
                       FuncEval fn, void *fnctx);

// Las mismas piezas por separado, para reutilizar un sombreado preparado.
Sombra *sombra_preparar(const SombraDef *def);
AEstado sombra_pintar(LienzoSombra *l, const Sombra *s, Matriz m, Rect clip,
                      FuncEval fn, void *fnctx);
// Igual que sombra_pintar, repartiendo sombreados de función grandes entre
// 'n_hilos' hilos (<= 1 equivale a sombra_pintar).
AEstado sombra_pintar_paralelo(LienzoSombra *l, const Sombra *s, Matriz m, Rect clip,
                               FuncEval fn, void *fnctx, int n_hilos);
void sombra_destruir(Sombra *s);

// Conversión de color por defecto. `ctx` es el número de componentes como
// puntero: (void *)(intptr_t)n.
void sombra_color_estandar(void *ctx, const double *comp, float rgb[3]);

#endif  // SOMBRA_H
