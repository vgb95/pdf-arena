// Fuentes y glifos de Anacleto.
//
// Cubre fuentes TrueType/OpenType incrustadas (contornos glyf y CFF), las 14
// fuentes estándar de PDF (con sustitución por una fuente del sistema para
// dibujar) y las codificaciones Latinas más comunes.
//
// Ataca al abismo, con 1,4 M de rótulos en Helvetica sin incrustar: el ancho de
// cada glifo sale de una tabla de 1000 unidades por em y el dibujo de una única
// fuente sustituida, sin tocar el disco por glifo. El resto de monstruos no
// lleva texto, así que aquí no hay trabajo por píxel.
#ifndef FUENTE_H
#define FUENTE_H

#include <stddef.h>
#include <stdint.h>

#include "anacleto.h"

// ------------------------------------------------------------------ contornos

// Tipo de segmento de una ruta de glifo. Las curvas se guardan siempre como
// cúbicas: las cuadráticas de TrueType se convierten de forma exacta.
typedef enum {
    GLIFO_MOVER,
    GLIFO_LINEA,
    GLIFO_CURVA,
    GLIFO_CERRAR,
} GlifoTipo;

typedef struct {
    GlifoTipo tipo;
    Punto destino;  // punto final del segmento
    Punto c1, c2;   // puntos de control de GLIFO_CURVA
} GlifoSegmento;

typedef struct {
    GlifoSegmento *segmentos;
    size_t n, cap;
} RutaGlifo;

// Las funciones de salida inicializan la ruta: el llamante debe liberarla con
// glifo_libre y no reutilizarla sin liberarla antes.
void glifo_inicia(RutaGlifo *r);
void glifo_libre(RutaGlifo *r);
int glifo_mover(RutaGlifo *r, Punto p);
int glifo_linea(RutaGlifo *r, Punto p);
int glifo_curva(RutaGlifo *r, Punto c1, Punto c2, Punto p);
int glifo_cerrar(RutaGlifo *r);

// Caja que encierra el trazo (extremos exactos de las curvas). Vacía si no hay
// segmentos.
Rect glifo_caja(const RutaGlifo *r);

// ------------------------------------------------------------------ fuentes

typedef struct Fuente Fuente;

// Carga una fuente TrueType/OpenType. En las colecciones (TTC) usa la primera
// cara. `datos` se toma prestado y debe seguir vivo hasta fuente_libre.
// Devuelve NULL si el fichero no es una fuente válida. Si no tiene cmap sigue
// cargando para usar fuente_glifo_gid y fuente_avance_gid.
Fuente *fuente_ttf(const uint8_t *datos, size_t n);

// Igual que fuente_ttf, pero elige la cara `cara` (0..numFonts-1) dentro de
// una colección TTC ('ttcf'). En un SFNT simple solo vale cara == 0.
Fuente *fuente_ttf_cara(const uint8_t *datos, size_t n, int cara);

// Marca la fuente como simbólica (/Flags & 4) para que la búsqueda de glifos
// priorice la subtabla cmap (3, 0) Symbol de Microsoft.
void fuente_establecer_simbolica(Fuente *f, int es_simbolica);

// Resuelve el GID (> 0) de un código de fuente simbólica usando cmap (3, 0)
// (probando 0xF000 + codigo y luego codigo); si no hay (3, 0) cae a la cmap
// general. Devuelve 0 si no existe.
int fuente_glifo_por_cod_simbolico(Fuente *f, int codigo);

// CFF suelto (FontFile3 /Type1C o /CIDFontType0C sin envoltorio sfnt) y Type 1
// (FontFile: PFA, PFB o el flujo claro+eexec del PDF). `datos` se toma prestado.
Fuente *fuente_cff(const uint8_t *datos, size_t n);
Fuente *fuente_type1(const uint8_t *datos, size_t n);

// Contorno y avance por GID (1 <= gid < num_glifos) o por nombre de glifo
// (charset CFF o diccionario CharStrings de Type 1). Misma normalización y
// códigos de retorno que fuente_glifo.
int fuente_glifo_gid(Fuente *f, int gid, RutaGlifo *salida, Rect *caja);
double fuente_avance_gid(Fuente *f, int gid);
int fuente_glifo_nombre(Fuente *f, const char *nombre, RutaGlifo *salida, Rect *caja);

// Devuelve un GID canónico estable cuando varios GIDs comparten los mismos
// bytes de contorno (p. ej. tabla loca TrueType con desplazamientos repetidos).
int fuente_gid_canonico(Fuente *f, int gid);

// CFF CID-keyed (CIDFontType0C con operador ROS 12 30): mapa CID -> GID vía
// charset y FDArray/FDSelect (formatos 0 y 3).
int fuente_es_cff_cid(const Fuente *f);
int fuente_glifo_cid(Fuente *f, int cid, RutaGlifo *salida, Rect *caja);
double fuente_avance_cid(Fuente *f, int cid);

// Crea una de las 14 fuentes estándar de PDF por su nombre base ("Helvetica",
// "Times-Bold", "Courier-Oblique", "Symbol", "ZapfDingbats"...). El nombre puede
// llevar prefijo de subconjunto ("ABCDEF+Helvetica"): se busca la familia dentro
// del texto. Un nombre desconocido usa las métricas de Helvetica.
//
// Para dibujar intenta cargar una fuente del sistema (macOS y Linux); si no la
// encuentra, el glifo es una caja con el ancho correcto. Las fuentes
// equivalentes (misma familia y estilo) comparten la sustituta cargada.
Fuente *fuente_estandar14(const char *nombre_base);

// Devuelve los bits de estilo reales de la fuente sustituta cargada (bit 0 =
// negrita, bit 1 = cursiva), o 0 si f es NULL, no es TIPO_ESTANDAR14 o no hay
// sustituta cargada.
int fuente_estilo_sustituta(const Fuente *f);

// Índice de fuente estándar 14 (0..13) según BaseFont (admite prefijo ABCDEF+
// y alias comunes como Arial/TimesNewRoman), o -1 si no corresponde.
int fuente_std14_indice(const char *nombre_base);
// Ancho AFM en em (unidades/1000) de una fuente estándar 14 para (codigo, unicode),
// o < 0 si no está definido en la tabla.
double fuente_std14_ancho(int std14_idx, int codigo, int unicode);

// Carga una fuente CJK del sistema (macOS o Linux) adecuada para el /Ordering
// del CIDFont ("Japan1", "Korea1", "GB1", "CNS1"...), o NULL si no hay ninguna.
Fuente *fuente_sistema_cjk(const char *ordering);

void fuente_libre(Fuente *f);

// Ancho de avance horizontal en em (1.0 = un tamaño de fuente).
double fuente_avance(Fuente *f, int unicode);

// Contorno del glifo en coordenadas de glifo normalizadas: 1.0 = em, y hacia
// arriba. Devuelve 1 si hay contorno, 0 si el glifo no existe o no tiene trazo
// (un espacio) y -1 si falta memoria o se pasa de un tope de seguridad (un
// compuesto o una subrutina que se expanden sin fin). `caja` puede ser NULL.
int fuente_glifo(Fuente *f, int unicode, RutaGlifo *salida, Rect *caja);

// Igual, pero escalado a `tam` puntos y con las curvas aplanadas con una
// tolerancia de tam/500, nunca menor de 1e-3 pt. El resultado se guarda en la
// caché de la fuente, por (código, tamaño redondeado a 1/64 de punto).
int fuente_glifo_tam(Fuente *f, int unicode, double tam, RutaGlifo *salida, Rect *caja);

// Área de tinta aproximada del glifo a tamaño `tam` (puntos²). Para un glifo
// menor que un píxel sirve de cobertura: área / (tam² · ancho · alto de la caja).
double fuente_area_tinta(Fuente *f, int unicode, double tam);

// Métricas verticales en em (ascendente > 0, descendente < 0).
double fuente_ascendente(Fuente *f);
double fuente_descendente(Fuente *f);
double fuente_interlineado(Fuente *f);

// ------------------------------------------------------------------ codificaciones

// Unicode del código `codigo` (0..255) en la codificación `nombre`:
// "WinAnsiEncoding", "MacRomanEncoding" o "StandardEncoding". Devuelve -1 si el
// código no tiene carácter asignado o la codificación es desconocida.
int codificacion_a_unicode(const char *nombre, int codigo);

// Unicode de un nombre de glifo según un subconjunto de la Adobe Glyph List
// (latinos acentuados, griego, matemáticas, TeX, ZapfDingbats a1..a206),
// sufijos tras '.', uniXXXX y uXXXX..uXXXXXX. Devuelve -1 si es desconocido.
int nombre_glifo_a_unicode(const char *nombre);

// ------------------------------------------------------------------ pruebas

#ifdef ANACLETO_PRUEBAS
// Solo para las pruebas: topes de seguridad y ganchos para ejercitarlos sin
// depender de fuentes del sistema.
size_t fuente_prueba_segmentos_max(void);
long fuente_prueba_operaciones_max(void);
// Aplana una curva cúbica con `tol` (acotada por el mínimo) y deja el resultado
// en `r`: devuelve los segmentos, o -1 si falla.
int fuente_prueba_aplanar(Punto p0, Punto c1, Punto c2, Punto p3, double tol, RutaGlifo *r);
// Ejecuta un charstring tipo 2 sin fuente: `datos` no debe llevar callsubr ni
// callgsubr. Devuelve 0, o -1 si se pasa del tope de operaciones.
int fuente_prueba_t2(const uint8_t *datos, size_t n);
// Carga un glifo compuesto sintético: `niveles` compuestos encadenados, cada
// uno con `hijos` referencias al siguiente, que acaba en un glifo simple de
// `puntos` puntos. Deja en *segmentos los de la ruta. Devuelve 0, o -1 si se
// pasa de un tope.
int fuente_prueba_compuesto(int niveles, int hijos, int puntos, size_t *segmentos);
#endif

#endif  // FUENTE_H
