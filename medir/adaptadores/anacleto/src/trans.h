// Composición con transparencia para Anacleto.
//
// Cubre los modos de fusión del PDF (ISO 32000-1, 11.3.5), los grupos de
// transparencia aislados (/I true, 11.4), las máscaras suaves de luminancia
// (/SMask, 11.6.5) y las opacidades de relleno y trazo (/ca y /CA, 11.6.4.4).
//
// Es la base del fractal y de la malla: el fractal anida millones de grupos con
// Multiply, Screen, Difference y Luminosity sobre una SMask de luminancia, y la
// malla funde el segundo sombreado con Hue sobre una SMask. Por eso el modo
// Normal va en enteros sin ramas por píxel (NEON en AArch64, escalar en el
// resto) y los modos no lineales en tablas de 256x256.
//
// Convenciones:
// - Todo color va premultiplicado: cada componente de color es como mucho el
//   alfa del píxel.
// - Coordenadas en píxeles, origen arriba a la izquierda.
// - Una máscara suave se alinea con el origen de la fuente a la que se aplica;
//   fuera de ella el alfa es 0.
// - No se admiten lienzos con zancada negativa ni que fuente y destino se
//   solapen en la misma zona.
#ifndef TRANS_H
#define TRANS_H

#include <stddef.h>
#include <stdint.h>

#include "anacleto.h"

// ------------------------------------------------------------------ lienzos

// LienzoTrans de 8 bits premultiplicado, RGBA en ese orden (el alfa en el cuarto
// byte). Es la vista local del lienzo del rasterizador que este módulo compone.
typedef struct {
    int ancho, alto;
    ptrdiff_t zancada;  // bytes por fila; al menos ancho*4
    uint8_t *datos;
} LienzoTrans;

// El mismo lienzo en coma flotante 0..1, premultiplicado, para acumular
// composiciones sin perder precisión.
typedef struct {
    int ancho, alto;
    ptrdiff_t zancada;  // floats por fila; al menos ancho*4
    float *datos;
} LienzoF;

// Máscara suave (/SMask): un canal gris de 8 bits; su luminancia es el alfa que
// multiplica a la fuente.
typedef struct {
    int ancho, alto;
    ptrdiff_t zancada;  // bytes por fila
    const uint8_t *datos;
} MascaraSuave;

// Modos de fusión del PDF (11.3.5), con su nombre en inglés entre paréntesis.
// Los cuatro últimos no son separables por canal.
typedef enum {
    TRANS_NORMAL = 0,       // Normal
    TRANS_MULTIPLICAR,      // Multiply
    TRANS_TRAMA,            // Screen
    TRANS_SUPERPONER,       // Overlay
    TRANS_OSCURECER,        // Darken
    TRANS_ACLARAR,          // Lighten
    TRANS_SOBREEXPOSICION,  // ColorDodge
    TRANS_SUBEXPOSICION,    // ColorBurn
    TRANS_LUZ_INTENSA,      // HardLight
    TRANS_LUZ_SUAVE,        // SoftLight
    TRANS_DIFERENCIA,       // Difference
    TRANS_EXCLUSION,        // Exclusion
    TRANS_TONO,             // Hue
    TRANS_SATURACION,       // Saturation
    TRANS_COLOR,            // Color
    TRANS_LUMINOSIDAD,      // Luminosity
    TRANS_MODO_N
} ModoFusion;

// Estado de transparencia de un ExtGState (/ca, /CA, /BM, /SMask y /AIS).
typedef struct {
    ModoFusion modo;
    float alfa_relleno;          // /ca, opacidad de relleno
    float alfa_trazo;            // /CA, opacidad de trazo
    const MascaraSuave *mascara;  // /SMask, compartida: no se copia
    int aislado;                 // /AIS
} Transparencia;

// Un grupo de transparencia aislado en curso: su lienzo (empieza
// transparente), el modo y el alfa con que se compondrá contra el fondo al
// cerrarlo, y la máscara suave opcional.
typedef struct EntrePaso EntrePaso;
struct EntrePaso {
    LienzoTrans lienzo;
    ModoFusion modo;
    float alfa;
    const MascaraSuave *mascara;
    int aislado;
    int knockout;
    EntrePaso *siguiente;  // para que el intérprete anide grupos como una pila
};

// ------------------------------------------------------------------ lienzos

// Inicia un lienzo transparente de ancho x alto (zancada = ancho*4). Devuelve 0
// si no hay memoria o las medidas no valen. Se llama sobre un lienzo vacío o
// ya liberado: no libera el anterior.
int lienzo_inicia(LienzoTrans *l, int ancho, int alto);

// Libera el lienzo y lo deja a cero.
void lienzo_libera(LienzoTrans *l);

// Deja todo el lienzo transparente.
void lienzo_limpia(LienzoTrans *l);

// 1 si el lienzo se puede recorrer: datos no nulos, medidas positivas y
// zancada suficiente.
int lienzo_valido(const LienzoTrans *l);

int lienzof_inicia(LienzoF *l, int ancho, int alto);
void lienzof_libera(LienzoF *l);
void lienzof_limpia(LienzoF *l);
int lienzof_valido(const LienzoF *l);

// Convierte la zona común de origen a destino: 8 bits -> float, o float -> 8
// bits redondeando y recortando a 0..255. En AArch64 van por NEON.
void lienzo_a_f(const LienzoTrans *origen, LienzoF *destino);
void lienzof_a_8(const LienzoF *origen, LienzoTrans *destino);

// ------------------------------------------------------------------ modos

// Modo por su nombre PDF ("Normal", "Multiply"... "Luminosity"; "Compatible"
// cuenta como Normal). Un nombre desconocido o NULL es Normal.
ModoFusion trans_modo_por_nombre(const char *nombre);

// Nombre PDF del modo ("Normal" para valores fuera de rango).
const char *trans_nombre_modo(ModoFusion modo);

// B(Cb, Cs) de la especificación sobre los tres canales, componentes 0..1.
// `fondo` (Cb) y `fuente` (Cs) sin premultiplicar; `salida` puede ser uno de
// ellos. Recorta el resultado a 0..1.
void trans_fusion_color(ModoFusion modo, const float fondo[3], const float fuente[3],
                        float salida[3]);

// ------------------------------------------------------------------ estado

// ExtGState con los valores por defecto del PDF: Normal, /ca y /CA a 1, sin
// máscara y sin grupo aislado.
Transparencia trans_estado(void);

// Luminancia de un color de 8 bits: 0.3 R + 0.59 G + 0.11 B (77/150/28 sobre
// 255 en enteros).
uint8_t trans_luminancia(uint8_t r, uint8_t g, uint8_t b);

// ------------------------------------------------------------------ máscaras y opacidad

// Multiplica el lienzo por `alfa` (0..1): lo que hacen /ca o /CA sobre lo ya
// dibujado. Con alfa <= 0 lo deja transparente.
void trans_opacidad(LienzoTrans *l, float alfa);

// Aplica una máscara suave de luminancia al lienzo, alineada con su origen:
// cada píxel se multiplica por el gris de la máscara y lo que queda fuera de
// ella se hace transparente.
void trans_mascara_suave(LienzoTrans *l, const MascaraSuave *mascara);

// Convierte en el sitio la zona [0, ancho) x [0, alto) de un lienzo RGBA
// premultiplicado (por ejemplo el resultado de pintar el formulario /G de una
// /SMask) en una máscara suave de un canal, y devuelve su vista. Con
// `luminancia` distinto de cero cada píxel vale 0,3 R + 0,59 G + 0,11 B; con 0,
// su alfa. La máscara ocupa los primeros bytes de cada fila del lienzo, que
// queda inservible como color: así no reserva memoria aparte. Las medidas se
// recortan al lienzo.
MascaraSuave trans_mascara_de_lienzo(LienzoTrans *l, int ancho, int alto, int luminancia);

// ------------------------------------------------------------------ composición

// Funde `fuente` sobre `destino` (los dos premultiplicados) con el modo, la
// opacidad de la fuente (0..1) y la máscara suave opcional. La fuente se coloca
// con su esquina superior izquierda en (x, y), recortada al destino.
void trans_mezcla(LienzoTrans *destino, const LienzoTrans *fuente, int x, int y,
                  ModoFusion modo, float alfa, const MascaraSuave *mascara);

// Lo mismo con lienzos en coma flotante.
void trans_mezcla_f(LienzoF *destino, const LienzoF *fuente, int x, int y,
                    ModoFusion modo, float alfa, const MascaraSuave *mascara);

// Compone un elemento dentro de un grupo knockout (ISO 32000-1 §11.4.6):
// combina el elemento (con forma `forma` o el alfa de `elemento` si es NULL, y
// opacidad escalar `opacidad` en 0..1) contra `fondo_inicial` (NULL si el grupo
// es aislado /I true), y mezcla con el acumulado `destino` según la forma.
void trans_knockout_mezcla(LienzoTrans *destino, const LienzoTrans *fondo_inicial,
                           const LienzoTrans *elemento, const MascaraSuave *forma,
                           int x, int y, ModoFusion modo, float opacidad,
                           const MascaraSuave *mascara);

// ------------------------------------------------------------------ grupos

// Abre un grupo de transparencia aislado (/I true): un lienzo propio
// transparente de ancho x alto que se compondrá sobre el fondo con `modo` y
// `alfa` al cerrarlo. Devuelve NULL si no hay memoria. El lienzo sale de la
// lista libre del hilo si hay uno del mismo tamaño (ya limpio).
EntrePaso *trans_nuevo(int ancho, int alto, ModoFusion modo, float alfa);

// Fija la máscara suave del grupo. No se copia: debe seguir viva hasta
// componerlo.
void trans_pon_mascara(EntrePaso *paso, const MascaraSuave *mascara);

// Compone el grupo sobre `destino` en (x, y), sin liberarlo.
void trans_componer(LienzoTrans *destino, const EntrePaso *paso, int x, int y);

// Compone una fuente RGBA premultiplicada (convertida a CMYKA por UCR exacto)
// sobre un búfer CMYKA de 5 bytes/píxel (C, M, Y, K sin premultiplicar y A en
// 0..255) aplicando mezcla sustractiva (ISO 32000-1 §11.3.5.1):
// r_i = 1 - B_add(1 - b_i, 1 - s_i).
void trans_componer_cmyk(uint8_t *dst_cmyka, int dst_w, int dst_h,
                         const LienzoTrans *src_rgba, int x, int y,
                         ModoFusion modo, float alfa,
                         const MascaraSuave *mascara);

// Lo mismo con un destino en coma flotante, a través de un lienzo temporal en
// coma flotante.
void trans_componer_f(LienzoF *destino, const EntrePaso *paso, int x, int y);

// Compone y libera el grupo.
void trans_cerrar(LienzoTrans *destino, EntrePaso *paso, int x, int y);

// Libera el grupo. Su lienzo queda aparcado en la lista libre del hilo para el
// siguiente grupo del mismo tamaño; la lista se acota y vive mientras el hilo.
void trans_libre(EntrePaso *paso);

// Solo con -DANACLETO_PRUEBAS: fuerza la ruta NEON (1) o la escalar (0) para
// compararlas en las pruebas. Sin NEON en el destino no hace nada.
#ifdef ANACLETO_PRUEBAS
void trans_ruta_neon(int activo);
#endif

#endif  // TRANS_H
