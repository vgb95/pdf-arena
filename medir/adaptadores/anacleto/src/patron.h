// Patrones de mosaico (tiling patterns) anidados y su color medio.
//
// Ataca `babel`: 42 niveles de patrones de mosaico en los que cada celda pinta dos
// patrones del nivel siguiente, 10^84 celdas a escala de página. Este módulo no
// interpreta contenidos: recorre las celdas que tocan una región, avisa por callback
// de cada una y, cuando el periodo de la celda mide menos que un píxel, deja de
// recorrer y rellena la región con el color medio (recursivo y memoizado).
//
// Espacios de coordenadas
// -----------------------
// - Espacio del patrón: el de /BBox, /XStep, /YStep y el contenido de una celda.
// - Espacio de usuario: el del llamador (la página o el formulario que pinta).
// - Dispositivo: píxeles del lienzo del llamador.
//
// `patron_pintar` recibe la matriz de usuario a dispositivo y compone dentro la
// /Matrix del patrón, así que el llamador no la aplica a mano. El callback recibe
// por celda la matriz de espacio del patrón a dispositivo, lista para interpretar
// el contenido de esa celda.
//
// `region` es una caja en dispositivo: el recorte exacto (el camino relleno) es cosa
// del llamador; el módulo recorta además por la /BBox de cada celda. Como la /BBox
// puede estar girada, la región que llega al callback es su caja envolvente: quien
// necesite el recorte exacto puede invertir la matriz y recortar a la /BBox. Una
// /BBox mayor que el paso (celdas solapadas) se recorta a un periodo por celda: la
// parte que sobra la pinta la celda vecina con el mismo contenido.
#ifndef ANACLETO_PATRON_H
#define ANACLETO_PATRON_H

#include "anacleto.h"

// Un patrón de mosaico: /BBox, /XStep, /YStep, /Matrix, el contenido de la celda,
// sus recursos y los patrones hijos por nombre de recurso ("A", "B"...).
typedef struct Patron Patron;

// Estado de un pintado: pila de matrices para el límite de profundidad y la
// detección de ciclos, presupuesto de celdas compartido por todos los niveles y
// caché de colores medios.
typedef struct PintorPatron PintorPatron;

// Pinta el contenido de una celda. `hijo` es el patrón de la celda; `m` lleva su
// espacio de patrón a dispositivo; `region` es la parte visible de la celda en
// dispositivo (la /BBox trasladada recortada a la región pedida) y el callback
// debe recortar a ella.
typedef void (*PintaCelda)(void *ctx, const Patron *hijo, Matriz m, Rect region);

// Rellena `region` (dispositivo) con un color uniforme. Solo se usa para celdas
// menores que un píxel, donde el mosaico se sustituye por su color medio.
typedef void (*PintaColor)(void *ctx, Color color, Rect region);

// ------------------------------------------------------------------ construcción

// Patrón vacío: /BBox [0 0 1 1], paso 1, matriz identidad y fondo transparente.
Patron *patron_nuevo(void);

// Libera el patrón y los nombres de sus hijos. No libera el contenido, los
// recursos ni los patrones hijos: son del llamador y pueden compartirse.
void patron_libre(Patron *p);

void patron_bbox(Patron *p, Rect bbox);
void patron_paso(Patron *p, double xstep, double ystep);
void patron_matriz(Patron *p, Matriz m);
void patron_contenido(Patron *p, const uint8_t *datos, size_t longitud);
void patron_recursos(Patron *p, const void *recursos);

// Color que se ve en la celda donde no pinta ningún hijo; base del color medio.
void patron_fondo(Patron *p, Color c);

// Añade o sustituye el hijo `nombre` con un peso (fracción de área de la celda que
// cubre, para el color medio). Devuelve 0 o -1 si no hay memoria.
int patron_hijo(Patron *p, const char *nombre, const Patron *hijo, double peso);

const Patron *patron_buscar_hijo(const Patron *p, const char *nombre);

// ------------------------------------------------------------------ consulta

Rect patron_bbox_de(const Patron *p);
double patron_xstep_de(const Patron *p);
double patron_ystep_de(const Patron *p);
Matriz patron_matriz_de(const Patron *p);
const uint8_t *patron_contenido_de(const Patron *p, size_t *longitud);
const void *patron_recursos_de(const Patron *p);
Color patron_fondo_de(const Patron *p);
size_t patron_num_hijos(const Patron *p);

// i-ésimo hijo (0 <= i < patron_num_hijos). Devuelve el patrón y, si no son NULL,
// el nombre y el peso.
const Patron *patron_hijo_en(const Patron *p, size_t i, const char **nombre, double *peso);

// ------------------------------------------------------------------ pintado

// Crea un pintor con límite de anidamiento: 1..4096 (fuera de ese rango se
// recorta; 0 o negativo usa 64). Devuelve NULL si no hay memoria.
PintorPatron *pintor_patron_nuevo(int max_profundidad);
void pintor_patron_libre(PintorPatron *pp);

// Callback para las celdas menores que un píxel (relleno de color medio).
void pintor_patron_color(PintorPatron *pp, PintaColor cb, void *ctx);

// Presupuesto de celdas de cada pintado: se comparte entre todos sus niveles
// anidados y se recarga al empezar uno nuevo. Cuando una llamada no cabe entera,
// su región se resume con el color medio (o se abandona sin callback de color).
// `celdas <= 0` restaura el valor por defecto.
void pintor_patron_presupuesto(PintorPatron *pp, double celdas);

// Vacía la caché de colores medios y reinicia sus contadores y el presupuesto
// (útil si el llamador cambia el contenido o los hijos de los patrones que ya se
// habían consultado).
void pintor_patron_limpiar(PintorPatron *pp);

// Aciertos y fallos de la caché de colores medios, para depurar y probar.
void pintor_patron_estadisticas(const PintorPatron *pp, size_t *aciertos, size_t *fallos);

// Pinta `p` sobre `region`: recorre las celdas que toca y llama a `cb` por cada una
// con la matriz de la celda. Si el periodo de la celda baja de 0,6 px (muy por
// debajo de un píxel), no recorre nada y rellena la región con el color medio
// usando el callback de color del pintor (sin él, esas celdas no se pintan). `m`
// lleva el espacio de usuario a dispositivo. Sin efecto si la matriz es singular,
// la región es vacía o se supera el límite de profundidad. El trabajo total está
// acotado por el presupuesto de celdas del pintor (ver
// pintor_patron_presupuesto), compartido entre los niveles anidados.
void patron_pintar(PintorPatron *pp, const Patron *p, Matriz m, Rect region,
                   PintaCelda cb, void *ctx);

// Color medio de una celda de `p`, calculado recursivamente sobre los hijos
// ponderados y memoizado. El recorrido es iterativo y usa como mucho un marco
// por nivel de anidamiento (el mismo límite que el pintado). `m` solo
// interviene, por su parte lineal, en la clave de la caché: el modelo de pesos
// es invariante a la matriz.
Color patron_color_medio(PintorPatron *pp, const Patron *p, Matriz m);

#endif  // ANACLETO_PATRON_H
