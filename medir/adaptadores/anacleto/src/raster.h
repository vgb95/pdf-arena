// raster.h: interfaz del rasterizador de Anacleto.
//
// El uso típico es en tres pasos:
//   1. crear un lienzo (RGBA8 premultiplicado, o RGBA en coma flotante para
//      grupos de transparencia) con paso de fila configurable;
//   2. acumular puntos en una ruta (mover/linea/curva/cerrar/rect);
//   3. dibujar la ruta con un pintor: rellenar (regla no nula o par-impar) o
//      trazar (uniones, extremos, guiones, anchos finísimos o enormes).
//
// Todo el estado pesado vive dentro de cada objeto; no hay variables globales
// y el rasterizador no reserva memoria por píxel. Las bandas [y0, y1) están
// pensadas para repartir el dibujo entre hilos sin depender de un módulo de
// hilos: dos bandas contiguas dan exactamente el mismo resultado que el rango
// completo, porque la arista se recorta en la frontera entera de fila.
//
// Límites conocidos:
// - el punto fijo interno usa 16.16 con coordenadas de hasta ±2^30, así que el
//   alto útil del lienzo es de 16384 filas;
// - los guiones con periodo proyectado menor de 1/2 píxel se aproximan por el
//   trazo continuo con la opacidad media del patrón (corregida por remates);
// - los trazos más finos que un píxel se dibujan con su cobertura exacta
//   (área), no con un modelo óptico de capas solapadas: dos pasadas muy finas
//   que se cruzan se combinan con la regla de relleno del contorno.
#ifndef ANACLETO_RASTER_H
#define ANACLETO_RASTER_H

#include "anacleto.h"

// ------------------------------------------------------------------ lienzos

typedef enum {
    LIENZO_U8,   // RGBA de 8 bits por canal, alfa premultiplicado
    LIENZO_F32,  // RGBA en coma flotante, alfa premultiplicado (grupos de transparencia)
} LienzoFormato;

// Lienzo de dibujo: píxeles RGBA premultiplicados con paso de fila.
typedef struct Lienzo {
    int ancho, alto, paso;
    LienzoFormato formato;
    void *datos;
} Lienzo;

Lienzo *lienzo_nuevo(int ancho, int alto);
Lienzo *lienzo_nuevo_paso(int ancho, int alto, int paso);
Lienzo *lienzo_nuevo_float(int ancho, int alto);
Lienzo *lienzo_nuevo_float_paso(int ancho, int alto, int paso);
void lienzo_libre(Lienzo *l);
void lienzo_borrar(Lienzo *l);
int lienzo_ancho(const Lienzo *l);
int lienzo_alto(const Lienzo *l);
int lienzo_paso(const Lienzo *l);
LienzoFormato lienzo_formato(const Lienzo *l);
uint8_t *lienzo_datos(Lienzo *l);
const uint8_t *lienzo_datos_const(const Lienzo *l);
float *lienzo_datos_float(Lienzo *l);
// Compone el lienzo sobre blanco y escribe RGB de 8 bits (ancho*alto*3).
void lienzo_a_rgb(const Lienzo *l, uint8_t *destino);
// Pone a cero (transparente) la zona indicada, en píxeles y recortada al lienzo.
void lienzo_limpiar_zona(Lienzo *l, Rect r);

// ------------------------------------------------------------------ rutas

typedef struct Ruta Ruta;

Ruta *ruta_nueva(void);
void ruta_libre(Ruta *r);
void ruta_reiniciar(Ruta *r);
void ruta_reservar(Ruta *r, int capacidad);
void ruta_mover(Ruta *r, double x, double y);
void ruta_linea(Ruta *r, double x, double y);
void ruta_curva(Ruta *r, double x1, double y1, double x2, double y2, double x3, double y3);
void ruta_cerrar(Ruta *r);
void ruta_rect(Ruta *r, double x, double y, double ancho, double alto);
// 1 si la ruta se truncó por el tope de puntos o por falta de memoria.
int ruta_rota(const Ruta *r);
// Caja de los puntos de control (conservadora para las curvas).
Rect ruta_caja(const Ruta *r);

// ------------------------------------------------------------------ pintor

typedef enum {
    REGLA_NO_NULA = 0,
    REGLA_PAR_IMPAR = 1,
} ReglaRelleno;

typedef enum {
    UNION_MITER = 0,
    UNION_REDONDA = 1,
    UNION_BISEL = 2,
} TipoUnion;

typedef enum {
    EXTREMO_RECTO = 0,
    EXTREMO_REDONDO = 1,
    EXTREMO_CUADRADO = 2,
} TipoExtremo;

typedef struct Pintor Pintor;

Pintor *pintor_nuevo(Lienzo *l);
void pintor_libre(Pintor *p);
void pintor_matriz(Pintor *p, Matriz m);
Matriz pintor_matriz_actual(const Pintor *p);
// Recorte en píxeles de dispositivo; cada llamada interseca con la anterior.
void pintor_clip_rect(Pintor *p, Rect r);
void pintor_clip_reiniciar(Pintor *p);
// Pila del recorte: guarda el actual y lo restaura (q/Q del contenido).
void pintor_clip_guardar(Pintor *p);
void pintor_clip_restaurar(Pintor *p);
// Máscara de recorte de 8 bits (un byte por píxel, paso de fila en bytes).
// Se multiplica por la cobertura; NULL la quita.
void pintor_clip_mascara(Pintor *p, const uint8_t *mascara, int paso);
// Recorte por un camino: se rasteriza una vez a una máscara del tamaño del
// lienzo y queda como máscara de recorte, intersecada con la anterior si la
// había. 1 si quedó puesta; 0 si no (sin pintor, sin lienzo, sin ruta, ruta
// rota o sin memoria), y entonces el recorte anterior no cambia.
int pintor_clip_ruta(Pintor *p, const Ruta *r, ReglaRelleno regla);
void pintor_color_relleno(Pintor *p, Color c);
void pintor_color_trazo(Pintor *p, Color c);
void pintor_opacidad(Pintor *p, float o);
void pintor_grosor(Pintor *p, double g);
void pintor_union(Pintor *p, TipoUnion u);
void pintor_limite_miter(Pintor *p, double limite);
void pintor_extremo(Pintor *p, TipoExtremo e);
// Patrón de guiones en unidades de usuario (n par; si es impar se repite).
// fase es el desplazamiento inicial del patrón.
void pintor_guion(Pintor *p, const double *patron, int n, double fase);
void pintor_sin_guion(Pintor *p);

void pintor_rellenar(Pintor *p, const Ruta *r, ReglaRelleno regla);
void pintor_rellenar_rango(Pintor *p, const Ruta *r, ReglaRelleno regla, int y0, int y1);
void pintor_trazar(Pintor *p, const Ruta *r);
void pintor_trazar_rango(Pintor *p, const Ruta *r, int y0, int y1);

#endif  // ANACLETO_RASTER_H
