// dispositivo.c: la vtable de dibujo del intérprete de contenido.
//
// Convierte las órdenes del contenido (rellenar, trazar, recortar, texto,
// imagen, sombreado y grupos de transparencia) en trabajo del rasterizador y de
// los demás módulos.
//
// Monstruo que ataca: el fractal, con 12 M de grupos de transparencia y 48,8 M
// de rosetas. Por eso:
//   - el estado vive en una pila que crece una vez y se reutiliza;
//   - los lienzos de grupo se reciclan con su pintor y solo se limpia la zona
//     que se ensució;
//   - las texturas de los grupos repetidos se guardan y se recomponen en vez
//     de reinterpretar su contenido;
//   - los guiones se copian a una arena, así q/Q son copias de valores;
//   - el rasterizado se reparte en bandas solo si la forma cubre muchas filas.
//
// Las máscaras suaves (/SMask) se pintan en un lienzo de la reserva y se aplican
// al componer el grupo (ver la sección de grupos).
//
// Hace de puente: el intérprete entrega objetos PDF (sombreados, imágenes,
// fuentes) y aquí se convierten a las estructuras normalizadas de cada módulo
// (SombraDef, Fuente, Patron...). Los caminos del intérprete llegan en
// coordenadas de página y se copian al formato del rasterizador.
//
// El recorte preciso vive en el rasterizador, pero su interfaz pública solo
// ofrece recorte rectangular y máscaras: se usa la caja del camino, exacta para
// los rectángulos y las BBox, que es lo que usan los PDFs de la arena.

#include "anacleto.h"
#include "pdf.h"

#include <limits.h>
#include <stdint.h>
#include <stdatomic.h>

// contenido.h, fuente.h y raster.h tienen cada uno su tipo Ruta, y contenido.h
// y raster.h su ReglaRelleno. Se incluyen con nombres distintos para que
// convivan en esta unidad: RutaContenido y ReglaRellenoContenido para lo que
// entrega el intérprete, RutaGlifo para los contornos de glifo y Ruta y
// ReglaRelleno para lo del rasterizador. Si una cabecera ya trae el nombre
// bueno, el #define no hace nada.
#define Ruta RutaContenido
#define ReglaRelleno ReglaRellenoContenido
#include "contenido.h"
#undef ReglaRelleno
#undef Ruta

#define Ruta RutaGlifo
#include "fuente.h"
#undef Ruta

#include "raster.h"
#include "hilos.h"
#include "imagen.h"
#include "inflar.h"
#include "patron.h"
#include "sombra.h"
#include "trans.h"
#include "color.h"
#include "cmap.h"
#include "jit.h"
#include "perfil.h"

#include "dispositivo.h"

// ------------------------------------------------------------------ constantes

#define ESTADO_INICIAL 64
#define GRUPOS_INICIAL 16
#define LIENZOS_LIBRES_MAX 16
#define FILAS_POR_BANDA 64
#define BANDAS_MAX 16
#define LADO_MAX 1000000  // tope de píxeles por lado al convertir una caja
#define FUNCION_MAX_DIM 64
#define PATRON_PROFUNDIDAD 256
#define MASCARA_PROFUNDIDAD 8  // /SMask anidadas como mucho

// Caché de texturas de grupos repetidos (ver la sección de texturas).
// Cubre varios niveles de Form XObjects anidados con distintas escalas.
#define TEXTURAS_MAX 128
#define TEXTURA_BYTES_MAX (128u * 1024 * 1024)  // presupuesto total
#define TEXTURA_USOS_MIN 1   // guarda al primer renderizado para reutilizar desde el 2º
#define TEXTURA_LADO_MIN 1   // cachea incluso formas subpíxel (clave en fractales profundos)
#define TEXTURA_CLASE 64     // el tamaño pedido se cuantiza a múltiplos de 64
#define TEXTURA_PENDIENTES 16  // contadores de usos por clave (correspondencia directa)

// Caché por fuente de bitmaps alfa 8 bits para glifos rellenos (4×4 fases subpíxel).
#define GLIFO_CACHE_SLOTS 4096
#define GLIFO_CACHE_MAX_LADO 256
#define GLIFO_CACHE_BYTES_MAX (32u * 1024u * 1024u)

// Guardia de ciclos para Forms y Patrones recursivos (pila dinámica).
#define CICLO_OBJ_INICIAL 64
#define CICLO_OBJ_MAX 4096

// Caché de celdas rasterizadas de patrones de mosaico (FIFO).
#define PAT_CELL_CACHE_MAX 32
#define PAT_CELL_CACHE_BYTES_MAX (16u * 1024u * 1024u)
#define PAT_CELL_MAX_LADO 1024
#define PAT_CELL_MAX_BYTES (4u * 1024u * 1024u)

// ------------------------------------------------------------------ tipos internos

// Un estado de la pila de gráficos: lo que q guarda y Q restaura.
typedef struct {
    Matriz ctm;
    Rect clip;  // en espacio de dispositivo (píxeles de la página)
    Color relleno;
    Color trazo;
    double grosor;
    const double *guion;  // apunta a la arena del dispositivo
    int nguion;
    double fase;
    double opacidad_relleno;
    double opacidad_trazo;
    Fuente *fuente;
    double tamano;
    int modo_render;
    uint8_t clip_agregado;
    uint8_t toco_lienzo;
} Estado;

typedef struct {
    int w, h;
    uint8_t *datos;
} TexturaMip;

// Una textura de grupo guardada: lo que el grupo pintó en su lienzo aislado,
// para volver a componerlo sin reinterpretar su contenido. La clave es
// (objeto, firma, tamaño): la posición no entra, porque una textura mayor sirve
// para un uso menor reescalada.
typedef struct {
    const PdfObj *objeto;  // identidad del grupo si se conoce (/Form o /SMask), o NULL
    uint64_t firma;        // resto de la clave: modo, alfa, forma, recorte y estado
    int profundidad;       // anidamiento al dibujarla: separa niveles del mismo Form
    int ancho, alto;       // píxeles guardados
    int sin_rotar;         // 1: renderizada en espacio local sin giro
    Rect bbox_local;       // /BBox local cuando sin_rotar == 1
    uint8_t *datos;        // RGBA premultiplicado, ancho*4 por fila
    TexturaMip *mips;      // pirámide mipmap 2×2 premultiplicada (1/2, 1/4, ..., 1×1)
    int n_mips;
    size_t bytes;
    uint64_t orden;        // para el desalojo FIFO
    int refs;              // grupos abiertos que referencian esta textura
} Textura;

// Un contador de usos por clave: cuántas veces se ha pedido ya un grupo con esa
// firma. Tabla pequeña y de correspondencia directa (la firma módulo el tamaño):
// una colisión solo pierde una cuenta, nunca dibuja mal.
typedef struct {
    uint64_t firma;
    unsigned usos;
} Pendiente;

typedef struct ClipMascara ClipMascara;

// Un grupo de transparencia abierto.
typedef struct {
    Lienzo *lienzo;   // lienzo aislado del grupo, o NULL si no se aisló
    Lienzo *anterior;  // destino al que se vuelve al cerrar
    Punto origen_anterior;
    Pintor *pincel_anterior;        // pintor del destino anterior
    Lienzo *pincel_lienzo_anterior;  // lienzo al que sirve
    ModoFusion modo;
    MascaraSuave mascara;    // máscara suave del grupo, sobre lienzo_mascara
    Lienzo *lienzo_mascara;   // lienzo donde se pintó la /SMask, o NULL
    Rect sucio_mascara;       // zona sucia real del lienzo de máscara
    ClipMascara *clip_mask;   // recorte externo del llamador si se aisló el Form
    Pintor *pincel_mascara;   // pintor aparcado de ese lienzo
    int tiene_mascara;
    int aislado;                  // 1 si el grupo es aislado (/I true)
    int knockout;                 // 1 si el grupo es knockout (/K true)
    Lienzo *fondo_ko;             // instantánea B_0 para knockout no aislado (/I false /K true)
    int ko_w, ko_h;               // tamaño lógico de fondo_ko
    Lienzo *fondo_b0;             // instantánea B_0 para retirada de fondo en /I false (§11.4.4)
    uint8_t *alfa_g;              // alfa acumulada del grupo (a_g) para /I false
    uint8_t *forma_g;             // forma acumulada del grupo (f_g) si está dentro de /K true
    int b0_w, b0_h;               // tamaño lógico de fondo_b0/alfa_g/forma_g
    Rect area;                   // zona del lienzo de grupo en espacio de dispositivo
    Rect sucio;                  // zona pintada del lienzo de grupo, para limpiar solo eso
    Rect sucio_anterior;         // zona pintada del destino anterior
    float alfa;                  // opacidad de relleno (/ca) vigente al abrir
    size_t estado_n;             // altura de la pila de estado antes de abrir
    // Caché de texturas: clave del grupo y, si su contenido se omitió, la
    // textura que se compone al cerrar.
    int cacheable;               // el grupo se puede guardar como textura
    int sin_rotar;               // 1: el lienzo del grupo está en /BBox local sin giro
    int bw, bh;                  // tamaño lógico del lienzo sin giro (sin redondeo del pool)
    Rect bbox_local;             // /BBox local si sin_rotar == 1
    Matriz m_local_dev;          // espacio local del Form -> espacio de dispositivo
    const PdfObj *objeto;        // Form XObject de origen, o NULL
    uint64_t firma;              // clave sin el tamaño
    int profundidad;             // anidamiento al abrir
    unsigned usos;               // veces que se había pedido esa clave al abrir
    uint64_t textura_orden;      // orden de textura reutilizada (0 = ninguna)
    int saltado;                 // el contenido del grupo se omite
    int ciclo_pushed;            // 1 si g.objeto se empujó a d->ciclo_objs
    double escala_tex_anterior;  // escala de supersampling de textura previa
    int es_cmyk;                 // 1 si /Group /CS es /DeviceCMYK
    uint8_t *cmyka;              // búfer 5 B/px (C,M,Y,K sin premul, A)
    int cmyk_w, cmyk_h;
} GrupoTrans;

// Un lienzo de grupo aparcado para reutilizar, con su pintor.
typedef struct {
    Lienzo *lienzo;
    Rect sucio;  // zona que quedó pintada la última vez
    Pintor *pincel;
} LienzoLibre;

// Un guion copiado a la arena. Cada uno es un bloque propio para que los
// punteros guardados en la pila de estados sigan válidos siempre.
typedef struct GuionBloque {
    double *valores;
    struct GuionBloque *siguiente;
} GuionBloque;

// Caché por fuente de métricas y cobertura de glifos ASCII subpíxel: evita
// decodificar y rasterizar cada rótulo diminuto en mapas con cientos de miles
// de caracteres.
typedef struct {
    uint8_t estado;  // 0: sin calcular, 1: vacío/espacio, 2: válido
    Rect caja;
    double avance;
    double cobertura;
} SubpxGlifo;

typedef struct {
    uint32_t c0, c1;
    double w;
    float *ws;
    int n_ws;
} AnchoCid;

typedef struct {
    uint32_t id;
    int32_t ma, mb, mc, md;
    uint8_t tipo_id;    // 0: unicode, 1: gid, 2: cid, 3: fast; |4: trazo
    uint8_t subpx_x;    // 0..3
    uint8_t subpx_y;    // 0..3
    uint8_t trazo_est;  // 0 para relleno; extremo | (union << 2) para trazo
    uint32_t trazo_gw;  // 0 para relleno; grosor_px * 64 cuantizado para trazo
} GlifoBitKey;

typedef struct {
    GlifoBitKey key;
    uint8_t ocupado;
    int16_t ox, oy;
    uint16_t w, h;
    double avance;
    uint8_t *alfa;
} GlifoBit;

// Una fuente cargada y el flujo del que salió, que debe seguir vivo.
typedef struct {
    const PdfObj *objeto;
    Fuente *fuente;
    uint8_t *datos;
    SubpxGlifo *subpx;
    GlifoBit *glifos_cache;
    CMap *cmap;
    CMap *to_unicode;
    CMap *cmaps_extra[64];
    int n_cmaps_extra;
    int es_utf16_be;
    uint8_t cjk_orden;  // 0=ninguno, 1=Japan1, 2=GB1, 3=CNS1, 4=Korea1
    int es_cjk_fallback;
    int es_fallback;
    int es_negrita;
    int es_cursiva;
    int std14_idx;
    int fuente_prestada;
    uint8_t *cid_a_gid;
    size_t cid_a_gid_n;
    int wmode;
    int simbolica;
    double dw2[2];
    double anchos[256];
    uint8_t tiene_ancho[256];
    int tiene_anchos_simple;
    double dw;
    AnchoCid *rangos_w;
    int n_rangos_w;
} FuenteGuardada;

// Función PDF (tipos 0, 2, 3, 4 y 5 compuesto por canal) ya preparada para evaluarse.
typedef struct FuncionPdf FuncionPdf;
struct FuncionPdf {
    const PdfObj *obj;
    int cargando;
    int tipo;
    int n_entrada, n_salida;
    double dominio[2 * FUNCION_MAX_DIM];
    // Tipo 0 (muestreada).
    const uint8_t *muestras;
    size_t n_muestras;
    int tam[FUNCION_MAX_DIM];
    int n_dim;
    int bits_muestra;
    double codifica[2 * FUNCION_MAX_DIM];
    double decodifica[2 * FUNCION_MAX_DIM];
    // Tipo 2 (exponencial).
    double c0[FUNCION_MAX_DIM], c1[FUNCION_MAX_DIM];
    double exponente;
    // Tipo 3 (concatenada) y tipo 5 (array de funciones por canal).
    FuncionPdf **hijos;
    int n_hijos;
    int cap_hijos;
    double *limites;
    double *codifica_hijos;
    uint8_t compartidos;  // 1=hijos, 2=limites, 4=codifica_hijos (propiedad de SombraPdf)
    // Tipo 4 (calculadora PostScript).
    JitFunc *jit;
    const uint8_t *codigo;  // flujo de la función, para el intérprete de respaldo
    size_t n_codigo;
    FuncionPdf *siguiente;  // cadena para liberarlas todas
};

// Flujo decodificado que hay que liberar al terminar el sombreado.
typedef struct Flujo {
    uint8_t *datos;
    struct Flujo *siguiente;
} Flujo;

typedef struct FuncionHijosCache {
    const PdfObj *obj;
    FuncionPdf **hijos;
    int n;
    int cargando;
    struct FuncionHijosCache *siguiente;
} FuncionHijosCache;

typedef struct FuncionNumsCache {
    const PdfObj *obj;
    int n_req;
    uint8_t es_encode;
    double *vals;
    struct FuncionNumsCache *siguiente;
} FuncionNumsCache;

// Todo lo que vive durante un sombreado: funciones, flujos y espacio de color.
typedef struct {
    FuncionPdf *funciones;
    int n_funciones;
    FuncionPdf **func_ht;            // 4096 entradas, reserva perezosa si n_funciones >= 16
    FuncionHijosCache *cache_hijos;
    FuncionNumsCache *cache_nums;
    Flujo *flujos;
    FuncionPdf *funcion;  // la del /Function del sombreado
    ColorEspacio *espacio;
} SombraPdf;

// Contexto del evaluador de funciones que espera sombra.h.
typedef struct {
    FuncionPdf *funcion;
    int ncomp;
    int n_in;
} EvalSombra;

// Un sombreado preparado: la Sombra y todo lo que su definición referencia
// (funciones, flujos y espacio de color) viven hasta destruir el dispositivo.
typedef struct {
    const PdfObj *objeto;
    Sombra *sombra;
    Sombra *sombra_directa;
    SombraPdf datos;
    FuncionPdf *funcion;
    int ncomp;
    int es_malla5;
    int hay_fondo;
    float fondo[3];
    int hay_bbox;
    Rect bbox;
    Matriz matriz;
} SombraGuardada;

// Máscara alfa de 8 bits para recortes arbitrarios (W/W*) con conteo de
// referencias para tolerar reentradas (patrones, SMask, Forms anidados).
#define CLIP_TILE_MAX_PX 4194304       // 4M px por tesela (<= 16M px)
#define CLIP_CACHE_MAX_SEG 65536       // tope de segmentos copiados para la caché
struct ClipMascara {
    uint8_t *alfa;
    int x0, y0, w, h;
    Matriz m_dev;
    int n_recortes;
    size_t total_seg;
    int *reglas;
    size_t *counts;
    Segmento *segs;
    int vacio;
    int cacheable;
    int ultimo_acierto;
    int refs;
};

struct DispositivoAnacleto;

// Contexto de una celda de patrón: el dispositivo y la profundidad actual.
typedef struct {
    struct DispositivoAnacleto *d;
    int profundidad;
    Color color_base;  // color del espacio base para un patrón incoloro
    int sin_color;
    int sin_color_activo;
} CtxCelda;

// Un patrón de mosaico construido desde su objeto PDF. El contenido
// decodificado vive aquí (patron_contenido no lo copia) hasta liberar el
// dispositivo, y los hijos se comparten por la caché del dispositivo.
typedef struct {
    const PdfObj *objeto;
    Patron *patron;
    uint8_t *contenido;
    uint8_t *tex;
    int tex_w, tex_h;
    int tex_es_mascara;
    Color media;
    int tiene_media;
    int calculando_media;
    int bm_no_normal;  // 0=sin comprobar, 1=solo Normal, 2=tiene BM != Normal
    unsigned usos;
} PatronConstruido;

typedef struct {
    const PdfObj *objeto;
    int32_t ma, mb, mc, md;
    int64_t xstep_q, ystep_q;
    int64_t bx0_q, by0_q, bx1_q, by1_q;
    uint8_t sin_color;
    uint32_t color_rgba;
    int tw, th;
    uint8_t *datos;
    size_t bytes;
    uint64_t orden;
} PatCellEntry;

// ------------------------------------------------------------------ patrones DAG

#define PAT_DAG_MAX_NODES 4096
#define PAT_DAG_MAX_DEPTH 64
#define PAT_DAG_SKIP_MAX_DEPTH 128
#define PAT_DAG_MAX_CMDS 4096

typedef enum {
    PAT_CMD_FILL_RECT = 0,
    PAT_CMD_STROKE_RECT = 1,
    PAT_CMD_FILL_SUBPAT_RECT = 2,
    PAT_CMD_FILL_CIRCLE = 3,
    PAT_CMD_FILL_POLY = 4,
    PAT_CMD_STROKE_POLY = 5,
    PAT_CMD_FILL_SUBPAT_POLY = 6,
} PatCmdTipo;

typedef struct {
    PatCmdTipo tipo;
    double x0, y0, x1, y1;  // bbox normalizada en espacio del patrón padre
    double lw_x, lw_y;      // grosor del trazo en ejes X/Y del patrón padre
    double cx, cy, rx, ry;  // centro y semiejes para PAT_CMD_FILL_CIRCLE
    Punto *pts;             // vértices (heap) para *_POLY
    int n_pts;
    int poly_par;           // 1: par-impar (f*), 0: no-nula (f/F)
    float rgb[3];
    int sub_pat_idx;        // índice en d->pat_dag para PAT_CMD_FILL_SUBPAT_*
    Matriz pat_to_sub;      // afín: patrón padre → subpatrón
    double sub_scale;       // escala máxima de pat_to_sub
} PatDagCmd;

typedef struct {
    const PdfObj *objeto;
    int valid;          // 1: DAG válido; 0: no soportado (caer a patron_pintar)
    int parsing;        // guardia de ciclos durante el análisis
    int has_avg;
    int opaque;         // 1: cubre todo el periodo [xstep,ystep] de forma opaca
    int full_cell;      // 1: bbox cubre al menos [xstep,ystep]
    uint8_t binary_alpha; // 1: toda muestra evaluada tiene alfa 0 o 1
    Rect bbox;          // normalizada: x0 <= x1, y0 <= y1
    double xstep, ystep;// pasos absolutos (> 0)
    Matriz matrix;      // /Matrix del diccionario del patrón
    PatDagCmd *cmds;
    int n_cmds, cap_cmds;
    double *grid_ux;
    double *grid_uy;
    int grid_nx, grid_ny;
    int16_t *grid_top;  // (grid_nx-1)*(grid_ny-1): -1 vacío, -2 no opaco, >=0 cmd opaco
    uint8_t *cell_rgba; // textura 64x64 RGBA8 premultiplicada para hojas sub-Nyquist
    double leaf_scale_umbral; // escala sobre la cual todos los subpatrones usan avg
    float avg_rgb[3];   // RGB premultiplicado medio ponderado por área
    float avg_a;        // alfa medio (0..1) ponderado por área
} PatDagNode;

#define IMAGEN_CACHE_SLOTS 4
#define IMAGEN_CACHE_MAX_BYTES (8u << 20)
#define IMAGEN_CACHE_MIN_PIXELS INT64_C(65536)

typedef struct {
    const PdfObj *objeto;
    int ancho, alto;
    const PdfObj *default_cs[3];
    int con_mascara;
    uint32_t rgba_mask;
    int tiene_sig;
    uint64_t sig_hash;
    int64_t sig_w, sig_h;
    int sig_bpc;
    uint32_t sig_cs_filt;
    const uint8_t *sig_raw;
    size_t sig_raw_n;
    ImagenReducida red;
    uint64_t lru;
    int valido;
} ImagenCacheSlot;

struct DispositivoAnacleto {
    Dispositivo base;  // primero: el cast desde Dispositivo * es válido
    Lienzo *lienzo;
    Lienzo *destino;
    Punto origen;  // esquina (0,0) del destino en espacio de dispositivo
    Pool *pool;
    PdfDoc *doc;
    Estado *estado;
    size_t n_estado, cap_estado;
    GrupoTrans *grupos;
    size_t n_grupos, cap_grupos;
    LienzoLibre *libres;
    int n_libres, cap_libres;
    GuionBloque *guiones;
    Rect sucio;  // zona pintada del destino actual, en coordenadas del lienzo
    Pintor *pincel;
    Lienzo *pincel_lienzo;
    FuenteGuardada *fuentes;
    size_t n_fuentes, cap_fuentes;
    SombraGuardada *sombras;
    size_t n_sombras, cap_sombras;
    PintorPatron *pintor_patron;
    CtxCelda celda;
    // Patrones de mosaico construidos desde sus objetos PDF, por objeto.
    PatronConstruido *patrones;
    int n_patrones, cap_patrones;
    // Caché FIFO de celdas rasterizadas de patrones de mosaico.
    PatCellEntry pat_cell_cache[PAT_CELL_CACHE_MAX];
    int n_pat_cell_cache;
    size_t pat_cell_bytes;
    uint64_t pat_cell_orden;
    // Caché del evaluador DAG rápido para patrones Type 1 PaintType 1.
    PatDagNode *pat_dag;
    int n_pat_dag, cap_pat_dag;
    int solo_media;           // 1 mientras se calcula el color medio de una celda
    int profundidad_mascara;  // /SMask que se están pintando ahora mismo
    Lienzo *media_lienzo;     // lienzo 32×32 reutilizado para el color medio
    Pintor *media_pincel;     // pintor aparcado de media_lienzo
    uint8_t *afin_buf;        // búfer reutilizado por textura_componer_afin
    size_t afin_cap;
    // Caché de texturas de grupos repetidos.
    Textura *texturas;
    int n_texturas, cap_texturas;
    size_t textura_bytes;    // suma de textura[i].bytes
    uint64_t textura_orden;   // contador para el FIFO
    Pendiente pendientes[TEXTURA_PENDIENTES];  // usos por clave
    int saltar;               // profundidad de grupos cuyo contenido se omite
    // Forma normalizada del último recorte visto: el /BBox de un Form llega
    // justo antes de abrir su grupo y distingue rotaciones y volteos.
    double recorte_forma[4];
    Rect recorte_caja;
    int hay_recorte_forma;
#ifdef ANACLETO_PRUEBAS
    unsigned long texturas_reutilizadas;  // para comprobar que la caché se usa
#endif
#define POLY_MAX_VERT 64
#define POLY_MAX_SPANS 16
#define POLY_MAX_CROSS 32

    // Acumulador incremental de recortes circulares o poligonales simples
    // (incluidas estrellas no convexas) seguidos de rellenos opacos:
    // 4 sub-líneas por fila y suma aditiva premultiplicada.
    int ult_circ_valido;
    double ult_circ_cx, ult_circ_cy, ult_circ_r;
    int ult_poly_valido;
    int ult_poly_n;
    int ult_poly_regla;
    Punto ult_poly_pts[POLY_MAX_VERT];
    int circ_activo;
    int circ_es_poly;
    int circ_w, circ_h;
    int circ_lr_cap;
    int poly_lr_cap;
    int poly_ws_cap;
    size_t circ_acc_cap;
    int circ_orig_y0, circ_orig_y1;
    int circ_x0, circ_x1;
    int circ_y0, circ_y1;
    int circ_prev_valido;
    size_t circ_prev_n_clips;
    Lienzo *circ_prev_destino;
    uint32_t circ_color;
    size_t circ_n_clips;
    Lienzo *circ_destino;
    ClipMascara *circ_clip_mask;
    float *circ_l, *circ_r;
    uint8_t *poly_n;
    float *poly_x0, *poly_x1;
    uint8_t *poly_cn;
    float *poly_cx;
    int8_t *poly_cd;
    float *circ_acc;
    // Acumulador aditivo de trazos con micro-guiones (periodo < 0.5 px) para
    // franjas paralelas disjuntas del mismo color: elimina la costura Source-Over.
    int guion_activo;
    Lienzo *guion_destino;
    ClipMascara *guion_clip_mask;
    Color guion_color;
    double guion_ux, guion_uy, guion_nx, guion_ny, guion_mitad, guion_sbase;
    int guion_w, guion_h, guion_y0, guion_y1;
    float *guion_acc;
    size_t guion_acc_cap;
    uint64_t guion_bits[64];  // 4096 franjas disjuntas [-2048, +2047]
    // Acumulador MSAA 4×4 por máscara de bits para trazos opacos cortos o de
    // longitud cero con remate redondo y micro-cuadrados rellenos: calcula la
    // unión exacta sin sobrecoste Source-Over.
    int punto_activo;
    Lienzo *punto_destino;
    uint32_t punto_rgba;
    Rect punto_clip;
    ClipMascara *punto_clip_mask;
    int punto_w, punto_h, punto_y0, punto_y1;
    uint16_t *punto_mask;
    size_t punto_mask_cap;
    // Pintores reutilizables por banda (evita miles de pintor_nuevo/libre en líneas).
    Pintor *pintores_banda[BANDAS_MAX];
    Lienzo *pintores_banda_lienzo[BANDAS_MAX];
    // Caché de un solo elemento para mallas tipo 5 reutilizadas (p. ej. como /SMask).
    const PdfObj *sombra_cache_obj;
    Matriz sombra_cache_m;
    int sombra_cache_w, sombra_cache_h;
    uint8_t *sombra_cache_datos;
    // Caché refcounted de la última máscara de recorte arbitrario (W/W*).
    ClipMascara *clip_mask;
    // Caché de bitmaps alfa 8 bits de glifos rellenos (se conserva entre páginas).
    Lienzo *glifo_scratch;
    Pintor *glifo_pintor;
    size_t glifo_cache_bytes;
    // Fuentes CJK del sistema cacheadas por Ordering (0: JP, 1: KR, 2: ZH/otro).
    Fuente *cjk_fuente[3];
    uint8_t cjk_intentado[3];
    // Acumulador de trazos idénticos consecutivos translúcidos (p. ej. 40k trazos anchos).
    int trazo_rep_activo;
    Lienzo *trazo_rep_destino;
    Punto trazo_rep_origen;
    Rect trazo_rep_clip;
    Rect trazo_rep_area;
    Matriz trazo_rep_ctm;
    Punto trazo_rep_p0, trazo_rep_p1;
    Color trazo_rep_color;
    double trazo_rep_grosor;
    int trazo_rep_extremo;
    double trazo_rep_uno_menos_a;
    // Acumulador de imágenes alineadas opacas de altura subpíxel (< 1 px).
    int im_sub_activo;
    Lienzo *im_sub_destino;
    int im_sub_w, im_sub_h, im_sub_y0, im_sub_y1;
    double im_sub_cov_y0, im_sub_cov_y1;
    float *im_sub_acc;
    size_t im_sub_acc_cap;
    const PdfObj *im_sub_last_obj;
    int im_sub_last_w;
    uint8_t *im_sub_last_rgba;
    size_t im_sub_last_cap;
    // Acumulador float premultiplicado para glifos subpíxel (letras_diminutas).
    int glifo_sub_activo;
    Lienzo *glifo_sub_destino;
    int glifo_sub_w, glifo_sub_h;
    int glifo_sub_x0, glifo_sub_y0, glifo_sub_x1, glifo_sub_y1;
    float *glifo_sub_acc;
    size_t glifo_sub_acc_cap;
    // Reentrada protegida para ops directas sobre grupos /DeviceCMYK.
    int en_cmyk_op;
    // Sobrescritura de /K para el siguiente grupo_inicio() (gancho de contenido.c).
    int sig_knockout;
    // Pila dinámica de objetos activos (Forms y Patrones) para cortar ciclos.
    const PdfObj **ciclo_objs;
    int ciclo_prof;
    int ciclo_cap;
    // Caché LRU de imágenes grandes ya reducidas (p. ej. gigante_repetida).
    ImagenCacheSlot img_cache[IMAGEN_CACHE_SLOTS];
    uint64_t img_cache_orden;
    // Factor acumulado de supersampling en texturas sin rotar (para hairlines).
    double escala_tex;
    AEstado ultimo_error;    // primer fallo de dibujo no fatal (la vtable no devuelve estado)
};

// Tarea de una banda de filas: cada banda usa su propio pintor porque el
// rasterizador se reparte entre hilos.
typedef struct {
    Lienzo *lienzo;
    const Ruta *ruta;
    int regla;
    Color color;
    Matriz m;
    Rect recorte;  // en coordenadas del lienzo
    double alto_banda;
    double grosor;
    const double *guion;
    int nguion;
    double fase;
    int extremo, union_;
    double inglete;
    DispositivoAnacleto *dev;
} TareaBanda;

// ------------------------------------------------------------------ geometría

static Rect rect_lienzo(const Lienzo *l) {
    return (Rect){0, 0, (double)lienzo_ancho(l), (double)lienzo_alto(l)};
}

static Rect rect_trasladar(Rect r, double dx, double dy) {
    return (Rect){r.x0 + dx, r.y0 + dy, r.x1 + dx, r.y1 + dy};
}

static Matriz traslacion(double x, double y) {
    return (Matriz){1, 0, 0, 1, x, y};
}

static int rect_finito(Rect r) {
    return isfinite(r.x0) && isfinite(r.y0) && isfinite(r.x1) && isfinite(r.y1);
}

// Caja que ocupa r tras aplicarle m (las cuatro esquinas).
static Rect caja_transformada(Rect r, Matriz m) {
    if (rect_vacio_p(r)) return r;
    Punto p[4] = {{r.x0, r.y0}, {r.x1, r.y0}, {r.x0, r.y1}, {r.x1, r.y1}};
    Rect s = rect_vacio();
    for (int i = 0; i < 4; i++) {
        Punto q = matriz_aplica(m, p[i]);
        s = rect_union(s, (Rect){q.x, q.y, q.x, q.y});
    }
    return s;
}

// Redondea hacia fuera a la rejilla de píxeles.
static Rect rect_pixeles(Rect r) {
    if (rect_vacio_p(r)) return r;
    return (Rect){floor(r.x0), floor(r.y0), ceil(r.x1), ceil(r.y1)};
}

// Longitud en píxeles, acotada para que la conversión a int no desborde.
static int pixeles_de(double v) {
    if (!(v > 0)) return 0;
    if (v >= LADO_MAX) return LADO_MAX;
    return (int)ceil(v);
}

// Escala máxima que aplica m a una dirección (para engordar cajas de trazo).
static double matriz_escala(Matriz m) {
    double sx = hypot(m.a, m.b);
    double sy = hypot(m.c, m.d);
    return sx > sy ? sx : sy;
}

// Igualdad exacta de matrices comparando campo a campo: -0.0 == +0.0, así que
// una cm partida en dos por Pluma no invalida la caché de sombras.
static inline int matriz_igual(Matriz a, Matriz b) {
    return a.a == b.a && a.b == b.b && a.c == b.c &&
           a.d == b.d && a.e == b.e && a.f == b.f;
}

// Color premultiplicado por un alfa adicional en [0,1].
static Color color_con_alfa(Color c, double alfa) {
    if (!(alfa > 0)) return (Color){0, 0, 0, 0};
    if (alfa > 1) alfa = 1;
    float f = (float)alfa;
    float a = c.a * f;
    if (a > 1) a = 1;
    return (Color){c.r * f, c.g * f, c.b * f, a};
}

// ------------------------------------------------------------------ lectura PDF

static double num_clave(const PdfObj *o, const char *clave, double por_defecto) {
    const PdfObj *v = pdf_dict_get(o, clave);
    return v ? pdf_num(v, por_defecto) : por_defecto;
}

// Copia hasta `max` números del array o. Devuelve cuántos.
static int lee_nums(const PdfObj *o, double *dst, int max) {
    int n = pdf_array_len(o);
    if (n > max) n = max;
    for (int i = 0; i < n; i++) dst[i] = pdf_num(pdf_array_get(o, i), 0);
    return n;
}

static Matriz matriz_de_array(const PdfObj *o) {
    double v[6];
    if (lee_nums(o, v, 6) < 6) return matriz_identidad();
    return (Matriz){v[0], v[1], v[2], v[3], v[4], v[5]};
}

// Rectángulo de un array [x0 y0 x1 y1], normalizado. 0 si no lo es.
static int rect_de_array(const PdfObj *o, Rect *r) {
    double v[4];
    if (lee_nums(o, v, 4) < 4) return 0;
    r->x0 = fmin(v[0], v[2]);
    r->x1 = fmax(v[0], v[2]);
    r->y0 = fmin(v[1], v[3]);
    r->y1 = fmax(v[1], v[3]);
    return 1;
}

// ------------------------------------------------------------------ pila de estado

static Estado *estado_actual(DispositivoAnacleto *d) {
    return &d->estado[d->n_estado - 1];
}

static int estado_empujar(DispositivoAnacleto *d) {
    if (d->n_estado == d->cap_estado) {
        size_t nc = d->cap_estado ? d->cap_estado * 2 : ESTADO_INICIAL;
        Estado *p = a_realloc(d->estado, nc * sizeof *p);
        if (!p) return 0;
        d->estado = p;
        d->cap_estado = nc;
    }
    if (d->n_estado > 0) {
        d->estado[d->n_estado] = d->estado[d->n_estado - 1];
        d->estado[d->n_estado].clip_agregado = 0;
        d->estado[d->n_estado].toco_lienzo = 0;
    } else {
        Estado *e = &d->estado[0];
        memset(e, 0, sizeof *e);
        e->ctm = matriz_identidad();
        e->clip = d->lienzo ? rect_lienzo(d->lienzo) : rect_vacio();
        e->relleno = (Color){0, 0, 0, 1};
        e->trazo = (Color){0, 0, 0, 1};
        e->grosor = 1;
        e->opacidad_relleno = 1;
        e->opacidad_trazo = 1;
    }
    d->n_estado++;
    return 1;
}

void dispositivo_guardar(Dispositivo *base) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    estado_empujar(d);
}

static void circ_flush(DispositivoAnacleto *d);

static uint64_t bits_double(double v);

void dispositivo_restaurar(Dispositivo *base) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d || d->n_estado <= 1) return;
    const Estado *e = &d->estado[d->n_estado - 1];
    const Estado *ant = &d->estado[d->n_estado - 2];
    int mismo_clip = (bits_double(e->clip.x0) == bits_double(ant->clip.x0) &&
                      bits_double(e->clip.y0) == bits_double(ant->clip.y0) &&
                      bits_double(e->clip.x1) == bits_double(ant->clip.x1) &&
                      bits_double(e->clip.y1) == bits_double(ant->clip.y1));
    if (e->clip_agregado || e->toco_lienzo || !mismo_clip) {
        circ_flush(d);
        d->ult_circ_valido = 0;
        d->ult_poly_valido = 0;
    }
    d->n_estado--;
}

// ------------------------------------------------------------------ arena de guiones

// Copia el guion a la arena y devuelve su sitio. Los estados apuntan ahí, así
// que no se libera hasta destruir el dispositivo. NULL si no hay memoria.
static const double *guion_guardar(DispositivoAnacleto *d, const double *valores, int n) {
    if (!valores || n <= 0) return NULL;
    GuionBloque *b = a_malloc(sizeof *b);
    if (!b) return NULL;
    b->valores = a_malloc((size_t)n * sizeof *b->valores);
    if (!b->valores) {
        free(b);
        return NULL;
    }
    memcpy(b->valores, valores, (size_t)n * sizeof *valores);
    b->siguiente = d->guiones;
    d->guiones = b;
    return b->valores;
}

// ------------------------------------------------------------------ pintor y lienzos

// Pintor del destino actual. Se reutiliza mientras el destino no cambie.
static Pintor *pincel_de(DispositivoAnacleto *d) {
    if (!d->destino) return NULL;
    if (d->pincel && d->pincel_lienzo == d->destino) return d->pincel;
    if (d->pincel) pintor_libre(d->pincel);
    d->pincel = pintor_nuevo(d->destino);
    d->pincel_lienzo = d->pincel ? d->destino : NULL;
    return d->pincel;
}

// Vista de un lienzo del rasterizador como lienzo de transparencia.
static int lienzo_trans_de(Lienzo *l, LienzoTrans *t) {
    if (!l || lienzo_formato(l) != LIENZO_U8) return 0;
    t->ancho = lienzo_ancho(l);
    t->alto = lienzo_alto(l);
    t->zancada = lienzo_paso(l);
    t->datos = lienzo_datos(l);
    return 1;
}

// Toma un lienzo de la reserva que quepa (el más justo) o crea uno. La zona
// sucia de su último uso se limpia antes de entregarlo; su pintor aparcado se
// devuelve en *pincel.
static Lienzo *lienzo_tomar(DispositivoAnacleto *d, int ancho, int alto, Pintor **pincel) {
    *pincel = NULL;
    int mejor = -1;
    for (int i = 0; i < d->n_libres; i++) {
        Lienzo *l = d->libres[i].lienzo;
        if (lienzo_ancho(l) < ancho || lienzo_alto(l) < alto) continue;
        if (mejor < 0 ||
            (int64_t)lienzo_ancho(l) * lienzo_alto(l) <
                (int64_t)lienzo_ancho(d->libres[mejor].lienzo) *
                    lienzo_alto(d->libres[mejor].lienzo)) {
            mejor = i;
        }
    }
    if (mejor >= 0) {
        LienzoLibre elegido = d->libres[mejor];
        d->libres[mejor] = d->libres[--d->n_libres];
        if (!rect_vacio_p(elegido.sucio)) lienzo_limpiar_zona(elegido.lienzo, elegido.sucio);
        *pincel = elegido.pincel;
        return elegido.lienzo;
    }
    return lienzo_nuevo(ancho, alto);
}

static void pintores_banda_olvidar(DispositivoAnacleto *d, const Lienzo *l) {
    if (!d || !l) return;
    for (int i = 0; i < BANDAS_MAX; i++) {
        if (d->pintores_banda_lienzo[i] == l) {
            pintor_libre(d->pintores_banda[i]);
            d->pintores_banda[i] = NULL;
            d->pintores_banda_lienzo[i] = NULL;
        }
    }
}

// Aparca un lienzo de grupo con su zona sucia y su pintor. Si la reserva está
// llena, se liberan los dos.
static void lienzo_devolver(DispositivoAnacleto *d, Lienzo *l, Rect sucio, Pintor *pincel) {
    if (!l) {
        pintor_libre(pincel);
        return;
    }
    if (d->n_libres >= LIENZOS_LIBRES_MAX) {
        pintores_banda_olvidar(d, l);
        pintor_libre(pincel);
        lienzo_libre(l);
        return;
    }
    if (d->n_libres == d->cap_libres) {
        int nc = d->cap_libres ? d->cap_libres * 2 : 4;
        LienzoLibre *p = a_realloc(d->libres, (size_t)nc * sizeof *p);
        if (!p) {
            pintores_banda_olvidar(d, l);
            pintor_libre(pincel);
            lienzo_libre(l);
            return;
        }
        d->libres = p;
        d->cap_libres = nc;
    }
    d->libres[d->n_libres].lienzo = l;
    d->libres[d->n_libres].sucio = sucio;
    d->libres[d->n_libres].pincel = pincel;
    d->n_libres++;
}

// Anota en la zona sucia del destino actual lo que se acaba de pintar.
static inline void marcar_sucio(DispositivoAnacleto *d, Rect area) {
    if (!d->destino) return;
    double ox = d->origen.x, oy = d->origen.y;
    double lx0 = area.x0 - ox, ly0 = area.y0 - oy;
    double lx1 = area.x1 - ox, ly1 = area.y1 - oy;
    if (!(lx1 > lx0) || !(ly1 > ly0)) return;
    if (lx0 >= d->sucio.x0 && ly0 >= d->sucio.y0 &&
        lx1 <= d->sucio.x1 && ly1 <= d->sucio.y1)
        return;
    double lw = (double)lienzo_ancho(d->destino);
    double lh = (double)lienzo_alto(d->destino);
    if (lx0 < 0.0) lx0 = 0.0;
    if (ly0 < 0.0) ly0 = 0.0;
    if (lx1 > lw) lx1 = lw;
    if (ly1 > lh) ly1 = lh;
    if (!(lx1 > lx0) || !(ly1 > ly0)) return;
    if (rect_vacio_p(d->sucio)) {
        d->sucio = (Rect){lx0, ly0, lx1, ly1};
    } else {
        if (lx0 < d->sucio.x0) d->sucio.x0 = lx0;
        if (ly0 < d->sucio.y0) d->sucio.y0 = ly0;
        if (lx1 > d->sucio.x1) d->sucio.x1 = lx1;
        if (ly1 > d->sucio.y1) d->sucio.y1 = ly1;
    }
}

// ------------------------------------------------------------------ texturas

// Mezcla un valor en la clave con el finalizador de splitmix64: barato y con
// buena dispersión, que es lo que necesita una caché.
static uint64_t clave_mezcla(uint64_t h, uint64_t v) {
    h += v + UINT64_C(0x9e3779b97f4a7c15);
    h = (h ^ (h >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    h = (h ^ (h >> 27)) * UINT64_C(0x94d049bb133111eb);
    return h ^ (h >> 31);
}

// Bits de un double: compara números sin pérdida ni tolerancia.
static uint64_t bits_double(double v) {
    uint64_t u;
    memcpy(&u, &v, sizeof u);
    return u;
}

// Número para la clave, escalado y acotado: ni NaN ni un desbordamiento de la
// conversión a entero (que sería indefinida).
static uint64_t clave_escala(double v, double escala) {
    if (!isfinite(v)) return bits_double(v);
    double x = v * escala;
    if (x > 1e18) x = 1e18;
    else if (x < -1e18) x = -1e18;
    return (uint64_t)(int64_t)x;
}

// Lado cuantizado hacia arriba a múltiplos de 64: dos tamaños de la misma clase
// se consideran el mismo a efectos de reutilizar una textura.
static int lado_clase(double v) {
    if (!(v > 0)) return 0;
    if (v >= LADO_MAX) return LADO_MAX;
    return (int)(((uint64_t)ceil(v) + TEXTURA_CLASE - 1) / TEXTURA_CLASE * TEXTURA_CLASE);
}

// ¿Una textura de lado `guardado` cubre un uso de lado `pedido`? Siempre que no
// haya que estirarla; se tolera una diferencia de redondeo dentro de la misma
// clase de 64 px, como mucho un 12,5 % de estirado.
static int textura_cubre(int guardado, int pedido) {
    if (guardado >= pedido) return 1;
    return lado_clase(guardado) == lado_clase(pedido) && guardado * 8 >= pedido * 7;
}

// Clave de textura sin el tamaño: todo lo que cambia el dibujo del grupo salvo
// su escala. Grupo no lleva el PdfObj del Form, así que la identidad se
// aproxima con lo que sí llega: el objeto de la máscara (si lo hay), los
// atributos del grupo, la forma del /BBox proyectado, el recorte relativo y el
// estado gráfico heredado.
static int matriz_inversa_d(Matriz m, Matriz *inv) {
    double det = m.a * m.d - m.b * m.c;
    if (!isfinite(det) || fabs(det) < 1e-300) return 0;
    double id = 1.0 / det;
    *inv = (Matriz){m.d * id, -m.b * id, -m.c * id, m.a * id,
                    (m.c * m.f - m.d * m.e) * id,
                    (m.b * m.e - m.a * m.f) * id};
    return 1;
}

static uint64_t firma_textura(const DispositivoAnacleto *d, const Estado *e,
                              const Grupo *grupo, int knockout, Rect zona, Rect area,
                              int sin_rotar) {
    uint64_t h = UINT64_C(1469598103934665603);
    if (!grupo->objeto) h = clave_mezcla(h, (uint64_t)d->profundidad_mascara);
    h = clave_mezcla(h, (uint64_t)(uintptr_t)grupo->objeto);
    h = clave_mezcla(h, (uint64_t)(uintptr_t)grupo->recursos_form);
    if (grupo->hay_bbox_local) {
        h = clave_mezcla(h, bits_double(grupo->bbox_local.x0));
        h = clave_mezcla(h, bits_double(grupo->bbox_local.y0));
        h = clave_mezcla(h, bits_double(grupo->bbox_local.x1));
        h = clave_mezcla(h, bits_double(grupo->bbox_local.y1));
    }
    if (!sin_rotar) {
        Matriz mt = grupo->hay_bbox_local ? matriz_mul(grupo->ctm_local, e->ctm) : e->ctm;
        double sx = hypot(mt.a, mt.b), sy = hypot(mt.c, mt.d);
        if (sx > 1e-12 && sy > 1e-12) {
            h = clave_mezcla(h, clave_escala(mt.a / sx, 1024.0));
            h = clave_mezcla(h, clave_escala(mt.b / sx, 1024.0));
            h = clave_mezcla(h, clave_escala(mt.c / sy, 1024.0));
            h = clave_mezcla(h, clave_escala(mt.d / sy, 1024.0));
        }
    }
    if (!(grupo->objeto && grupo->aislado))
        h = clave_mezcla(h, (uint64_t)(uintptr_t)grupo->mascara);
    h = clave_mezcla(h, (uint64_t)(sin_rotar != 0));
    // El modo de fusión y el alfa del grupo se aplican al componer, no al
    // dibujar su lienzo aislado, así que dos usos con distinto /BM o /ca
    // comparten la misma textura.
    if (!grupo->objeto) {
        h = clave_mezcla(h, (uint64_t)trans_modo_por_nombre(grupo->fusion));
        h = clave_mezcla(h, clave_escala(grupo->alfa, 255.0));
    }
    if (!(grupo->objeto && grupo->aislado)) {
        h = clave_mezcla(h, (uint64_t)(grupo->mascara != NULL));
        h = clave_mezcla(h, (uint64_t)(grupo->mascara_luminancia != 0));
    }
    h = clave_mezcla(h, (uint64_t)(grupo->aislado != 0));
    h = clave_mezcla(h, (uint64_t)(knockout != 0));
    double ancho = zona.x1 - zona.x0, alto = zona.y1 - zona.y0;
    if (!sin_rotar && ancho > 0 && alto > 0 && rect_finito(zona)) {
        // Forma del BBox y recorte relativo: invariantes de escala y posición.
        h = clave_mezcla(h, clave_escala(ancho / alto, 1024.0));
        h = clave_mezcla(h, clave_escala((area.x0 - zona.x0) / ancho, 1024.0));
        h = clave_mezcla(h, clave_escala((area.y0 - zona.y0) / alto, 1024.0));
        h = clave_mezcla(h, clave_escala((area.x1 - zona.x0) / ancho, 1024.0));
        h = clave_mezcla(h, clave_escala((area.y1 - zona.y0) / alto, 1024.0));
        // La forma del último recorte solo cuenta si es la caja del grupo (el
        // /BBox de un Form): así un giro o un volteo no reutilizan una textura
        // alineada. Con cajas simétricas el resto de la clave no los distingue.
        if (d->hay_recorte_forma) {
            // El recorte llega en espacio de página y la zona ya está en píxeles.
            Rect c = caja_transformada(d->recorte_caja, e->ctm);
            double tol = 0.5 + 1e-4 * (ancho + alto);
            if (fabs(c.x0 - zona.x0) <= tol && fabs(c.y0 - zona.y0) <= tol &&
                fabs(c.x1 - zona.x1) <= tol && fabs(c.y1 - zona.y1) <= tol) {
                for (int i = 0; i < 4; i++)
                    h = clave_mezcla(h, clave_escala(d->recorte_forma[i], 1e6));
            }
        }
    }
    // Estado heredado que el contenido del grupo puede leer.
    if (grupo->hay_estado_heredado) {
        h = clave_mezcla(h, bits_double(grupo->relleno_heredado.r));
        h = clave_mezcla(h, bits_double(grupo->relleno_heredado.g));
        h = clave_mezcla(h, bits_double(grupo->relleno_heredado.b));
        h = clave_mezcla(h, bits_double(grupo->relleno_heredado.a));
        h = clave_mezcla(h, bits_double(grupo->trazo_heredado.r));
        h = clave_mezcla(h, bits_double(grupo->trazo_heredado.g));
        h = clave_mezcla(h, bits_double(grupo->trazo_heredado.b));
        h = clave_mezcla(h, bits_double(grupo->trazo_heredado.a));
        h = clave_mezcla(h, bits_double(grupo->grosor_heredado));
        h = clave_mezcla(h, (uint64_t)(unsigned)grupo->extremo_heredado);
        h = clave_mezcla(h, (uint64_t)(unsigned)grupo->union_heredado);
        h = clave_mezcla(h, bits_double(grupo->inglete_heredado));
        h = clave_mezcla(h, bits_double(grupo->opacidad_t_heredada));
    } else {
        h = clave_mezcla(h, bits_double(e->relleno.r));
        h = clave_mezcla(h, bits_double(e->relleno.g));
        h = clave_mezcla(h, bits_double(e->relleno.b));
        h = clave_mezcla(h, bits_double(e->relleno.a));
        h = clave_mezcla(h, bits_double(e->trazo.r));
        h = clave_mezcla(h, bits_double(e->trazo.g));
        h = clave_mezcla(h, bits_double(e->trazo.b));
        h = clave_mezcla(h, bits_double(e->trazo.a));
        h = clave_mezcla(h, bits_double(e->grosor));
        h = clave_mezcla(h, bits_double(e->opacidad_trazo));
    }
    h = clave_mezcla(h, (uint64_t)e->nguion);
    for (int i = 0; i < e->nguion; i++) h = clave_mezcla(h, bits_double(e->guion[i]));
    h = clave_mezcla(h, bits_double(e->fase));
    h = clave_mezcla(h, bits_double(e->opacidad_relleno));
    h = clave_mezcla(h, (uint64_t)(uintptr_t)e->fuente);
    h = clave_mezcla(h, bits_double(e->tamano));
    h = clave_mezcla(h, (uint64_t)e->modo_render);
    return h;
}

// Índice de la textura desalojable más vieja (refs == 0), o -1 si todas
// están fijadas por grupos abiertos.
static int textura_mas_vieja(const DispositivoAnacleto *d) {
    int vieja = -1;
    for (int i = 0; i < d->n_texturas; i++) {
        if (d->texturas[i].refs > 0) continue;
        if (vieja < 0 || d->texturas[i].orden < d->texturas[vieja].orden) vieja = i;
    }
    return vieja;
}

static Textura *textura_por_orden(DispositivoAnacleto *d, uint64_t orden) {
    if (!d || orden == 0) return NULL;
    for (int i = 0; i < d->n_texturas; i++)
        if (d->texturas[i].orden == orden) return &d->texturas[i];
    return NULL;
}

static void textura_mip_liberar(Textura *t) {
    if (!t) return;
    if (t->mips) {
        for (int i = 0; i < t->n_mips; i++) free(t->mips[i].datos);
        free(t->mips);
        t->mips = NULL;
        t->n_mips = 0;
    }
}

static void textura_elegir_mip(const Textura *t, double dev_w, double dev_h,
                               const uint8_t **out_datos, int *out_w, int *out_h) {
    *out_datos = t->datos;
    *out_w = t->ancho;
    *out_h = t->alto;
    if (!t->mips || t->n_mips <= 0 || !(dev_w > 0.0) || !(dev_h > 0.0)) return;
    double rx = (double)t->ancho / dev_w;
    double ry = (double)t->alto / dev_h;
    double ratio = rx > ry ? rx : ry;
    if (!(ratio >= 2.0) || !isfinite(ratio)) return;
    int lvl = (int)floor(log2(ratio));
    if (lvl < 1) return;
    if (lvl > t->n_mips) lvl = t->n_mips;
    const TexturaMip *m = &t->mips[lvl - 1];
    if (m->datos && m->w > 0 && m->h > 0) {
        *out_datos = m->datos;
        *out_w = m->w;
        *out_h = m->h;
    }
}

// Suelta la textura i. El hueco lo llena la última: el orden FIFO lo lleva
// `orden`, no la posición en la lista.
static void textura_soltar(DispositivoAnacleto *d, int i) {
    Textura *t = &d->texturas[i];
    free(t->datos);
    textura_mip_liberar(t);
    d->textura_bytes -= t->bytes;
    d->texturas[i] = d->texturas[--d->n_texturas];
}

// La textura guardada más pequeña que cubra (ancho, alto) para esa clave. NULL
// si no hay ninguna. La profundidad separa niveles distintos del mismo Form:
// una textura de un ancestro nunca sustituye a un descendiente.
static Textura *textura_buscar(DispositivoAnacleto *d, const PdfObj *objeto,
                               uint64_t firma, int profundidad, int ancho, int alto) {
    if (ancho < TEXTURA_LADO_MIN || alto < TEXTURA_LADO_MIN) return NULL;
    Textura *mejor = NULL;
    for (int i = 0; i < d->n_texturas; i++) {
        Textura *t = &d->texturas[i];
        if (t->objeto != objeto || t->firma != firma || (!objeto && t->profundidad != profundidad))
            continue;
        if (!textura_cubre(t->ancho, ancho) || !textura_cubre(t->alto, alto)) continue;
        if (!mejor || (int64_t)t->ancho * t->alto < (int64_t)mejor->ancho * mejor->alto)
            mejor = t;
    }
    return mejor;
}

// Apunta un uso de la clave y devuelve cuántos lleva: a partir de
// TEXTURA_USOS_MIN merece la pena guardar la textura al cerrar.
static unsigned textura_anotar_uso(DispositivoAnacleto *d, uint64_t firma) {
    Pendiente *p = &d->pendientes[firma % TEXTURA_PENDIENTES];
    if (p->firma == firma) {
        p->usos++;
    } else {
        p->firma = firma;
        p->usos = 1;
    }
    return p->usos;
}

// Guarda como textura lo que quedó pintado en el lienzo del grupo, si cabe en
// el presupuesto. Desaloja en FIFO lo más viejo hasta que quepa.
static void textura_guardar(DispositivoAnacleto *d, const GrupoTrans *g) {
    if (!g->lienzo || !g->cacheable) return;
    int w = g->sin_rotar ? g->bw : pixeles_de(g->area.x1 - g->area.x0);
    int h = g->sin_rotar ? g->bh : pixeles_de(g->area.y1 - g->area.y0);
    if (w < TEXTURA_LADO_MIN || h < TEXTURA_LADO_MIN) return;
    if (w > lienzo_ancho(g->lienzo) || h > lienzo_alto(g->lienzo)) return;
    if (lienzo_formato(g->lienzo) != LIENZO_U8) return;
    int paso = lienzo_paso(g->lienzo);
    const uint8_t *src = lienzo_datos_const(g->lienzo);
    if (!src || paso < w * 4) return;
    size_t bytes = (size_t)w * (size_t)h * 4;
    if (bytes > TEXTURA_BYTES_MAX) return;
    uint8_t *datos = a_malloc(bytes);
    if (!datos) return;
    for (int y = 0; y < h; y++)
        memcpy(datos + (size_t)y * (size_t)w * 4, src + (size_t)y * (size_t)paso,
               (size_t)w * 4);
    // Pirámide mipmap 2×2 premultiplicada para evitar aliasing y oscurecimiento
    // al reutilizar una textura grande en una escala menor.
    TexturaMip *mips = NULL;
    int n_mips = 0;
    size_t total_bytes = bytes;
    if (w > 1 || h > 1) {
        TexturaMip tmp_mips[16];
        int pw = w, ph = h;
        const uint8_t *prev = datos;
        while ((pw > 1 || ph > 1) && n_mips < 16) {
            int nw = (pw + 1) >> 1;
            int nh = (ph + 1) >> 1;
            size_t mbytes = (size_t)nw * (size_t)nh * 4u;
            if (total_bytes + mbytes > TEXTURA_BYTES_MAX) break;
            uint8_t *md = a_malloc(mbytes);
            if (!md) break;
            for (int y = 0; y < nh; y++) {
                int y0 = y * 2;
                int y1 = (y0 + 1 < ph) ? (y0 + 1) : y0;
                const uint8_t *r0 = prev + (size_t)y0 * (size_t)pw * 4u;
                const uint8_t *r1 = prev + (size_t)y1 * (size_t)pw * 4u;
                uint8_t *dst_m = md + (size_t)y * (size_t)nw * 4u;
                for (int x = 0; x < nw; x++) {
                    int x0 = x * 2;
                    int x1 = (x0 + 1 < pw) ? (x0 + 1) : x0;
                    const uint8_t *p00 = r0 + (size_t)x0 * 4u;
                    const uint8_t *p10 = r0 + (size_t)x1 * 4u;
                    const uint8_t *p01 = r1 + (size_t)x0 * 4u;
                    const uint8_t *p11 = r1 + (size_t)x1 * 4u;
                    for (int c = 0; c < 4; c++) {
                        unsigned v = (unsigned)p00[c] + (unsigned)p10[c] +
                                     (unsigned)p01[c] + (unsigned)p11[c] + 2u;
                        dst_m[x * 4 + c] = (uint8_t)(v >> 2);
                    }
                }
            }
            tmp_mips[n_mips].w = nw;
            tmp_mips[n_mips].h = nh;
            tmp_mips[n_mips].datos = md;
            n_mips++;
            total_bytes += mbytes;
            prev = md;
            pw = nw;
            ph = nh;
        }
        if (n_mips > 0) {
            mips = a_malloc((size_t)n_mips * sizeof *mips);
            if (mips) {
                memcpy(mips, tmp_mips, (size_t)n_mips * sizeof *mips);
            } else {
                for (int i = 0; i < n_mips; i++) free(tmp_mips[i].datos);
                n_mips = 0;
                total_bytes = bytes;
            }
        }
    }
    while (d->n_texturas > 0 && d->textura_bytes + total_bytes > TEXTURA_BYTES_MAX) {
        int vieja = textura_mas_vieja(d);
        if (vieja < 0) {
            free(datos);
            for (int i = 0; i < n_mips; i++) free(mips[i].datos);
            free(mips);
            return;
        }
        textura_soltar(d, vieja);
    }
    if (d->n_texturas == d->cap_texturas) {
        if (d->cap_texturas >= TEXTURAS_MAX) {
            int vieja = textura_mas_vieja(d);
            if (vieja < 0) {
                free(datos);
                for (int i = 0; i < n_mips; i++) free(mips[i].datos);
                free(mips);
                return;
            }
            textura_soltar(d, vieja);
        } else {
            int nc = d->cap_texturas ? d->cap_texturas * 2 : 1;
            if (nc > TEXTURAS_MAX) nc = TEXTURAS_MAX;
            Textura *p = a_realloc(d->texturas, (size_t)nc * sizeof *p);
            if (!p) {
                free(datos);
                for (int i = 0; i < n_mips; i++) free(mips[i].datos);
                free(mips);
                return;
            }
            d->texturas = p;
            d->cap_texturas = nc;
        }
    }
    Textura *t = &d->texturas[d->n_texturas++];
    memset(t, 0, sizeof *t);
    t->objeto = g->objeto;
    t->firma = g->firma;
    t->profundidad = g->profundidad;
    t->sin_rotar = g->sin_rotar;
    t->bbox_local = g->bbox_local;
    t->ancho = w;
    t->alto = h;
    t->datos = datos;
    t->mips = mips;
    t->n_mips = n_mips;
    t->bytes = total_bytes;
    t->orden = ++d->textura_orden;
    d->textura_bytes += total_bytes;
}

// Compone la textura sobre el destino actual, reescalada al área pedida, con
// el modo y el alfa del grupo. Se hace al cerrar el grupo, así que respeta el
// orden del flujo.
static void textura_componer(DispositivoAnacleto *d, const Textura *t, Rect area,
                             ModoFusion modo, float alfa,
                             const MascaraSuave *mascara) {
    if (!d->destino || !t || rect_vacio_p(area)) return;
    LienzoTrans destino;
    if (!lienzo_trans_de(d->destino, &destino)) return;
    int w = pixeles_de(area.x1 - area.x0);
    int h = pixeles_de(area.y1 - area.y0);
    if (w <= 0 || h <= 0) return;
    int x = (int)floor(area.x0 - d->origen.x);
    int y = (int)floor(area.y0 - d->origen.y);
    if (w == t->ancho && h == t->alto) {
        if (modo == TRANS_NORMAL && alfa >= 0.999f && !mascara &&
            lienzo_formato(d->destino) == LIENZO_U8) {
            uint8_t *dst_base = lienzo_datos(d->destino);
            int dst_paso = lienzo_paso(d->destino);
            int ry0 = y < 0 ? -y : 0;
            int ry1 = y + h > destino.alto ? destino.alto - y : h;
            int rx0 = x < 0 ? -x : 0;
            int rx1 = x + w > destino.ancho ? destino.ancho - x : w;
            for (int ry = ry0; ry < ry1; ry++) {
                const uint32_t *src = (const uint32_t *)(t->datos + (size_t)ry * (size_t)t->ancho * 4u);
                uint32_t *dst = (uint32_t *)(dst_base + (size_t)(y + ry) * (size_t)dst_paso + (size_t)x * 4u);
                for (int rx = rx0; rx < rx1; rx++) {
                    uint32_t s = src[rx];
                    if (!s) continue;
                    unsigned sa = s >> 24;
                    if (sa == 255u) {
                        dst[rx] = s;
                    } else if (sa > 0u) {
                        uint32_t dpx = dst[rx];
                        unsigned inv = 255u - sa;
                        unsigned sr = s & 255u, sg = (s >> 8) & 255u, sb = (s >> 16) & 255u;
                        unsigned dr = dpx & 255u, dg = (dpx >> 8) & 255u, db = (dpx >> 16) & 255u, da = dpx >> 24;
                        unsigned r = sr + ((dr * inv + 127u) / 255u);
                        unsigned g = sg + ((dg * inv + 127u) / 255u);
                        unsigned b = sb + ((db * inv + 127u) / 255u);
                        unsigned a = sa + ((da * inv + 127u) / 255u);
                        if (r > 255u) r = 255u;
                        if (g > 255u) g = 255u;
                        if (b > 255u) b = 255u;
                        if (a > 255u) a = 255u;
                        dst[rx] = r | (g << 8) | (b << 16) | (a << 24);
                    }
                }
            }
            return;
        }
        LienzoTrans fuente = {t->ancho, t->alto, (ptrdiff_t)t->ancho * 4, t->datos};
        trans_mezcla(&destino, &fuente, x, y, modo, alfa, mascara);
        return;
    }
    // Reescalado bilineal sobre el nivel mipmap adecuado (premultiplicado).
    const uint8_t *src_datos = t->datos;
    int sw = t->ancho, sh = t->alto;
    textura_elegir_mip(t, (double)w, (double)h, &src_datos, &sw, &sh);
    if (w == sw && h == sh) {
        LienzoTrans fuente = {sw, sh, (ptrdiff_t)sw * 4, (uint8_t *)src_datos};
        trans_mezcla(&destino, &fuente, x, y, modo, alfa, mascara);
        return;
    }
    uint8_t *tmp = a_malloc((size_t)w * (size_t)h * 4);
    if (!tmp) return;
    for (int fy = 0; fy < h; fy++) {
        double sy = ((double)fy + 0.5) * sh / h - 0.5;
        int y0 = (int)floor(sy);
        double fyf = sy - y0;
        int y1 = y0 + 1;
        if (y0 < 0) {
            y0 = 0;
            fyf = 0;
        }
        if (y0 >= sh) y0 = sh - 1;
        if (y1 >= sh) y1 = sh - 1;
        for (int fx = 0; fx < w; fx++) {
            double sx = ((double)fx + 0.5) * sw / w - 0.5;
            int x0 = (int)floor(sx);
            double fxf = sx - x0;
            int x1 = x0 + 1;
            if (x0 < 0) {
                x0 = 0;
                fxf = 0;
            }
            if (x0 >= sw) x0 = sw - 1;
            if (x1 >= sw) x1 = sw - 1;
            const uint8_t *p00 = src_datos + ((size_t)y0 * (size_t)sw + (size_t)x0) * 4u;
            const uint8_t *p10 = src_datos + ((size_t)y0 * (size_t)sw + (size_t)x1) * 4u;
            const uint8_t *p01 = src_datos + ((size_t)y1 * (size_t)sw + (size_t)x0) * 4u;
            const uint8_t *p11 = src_datos + ((size_t)y1 * (size_t)sw + (size_t)x1) * 4u;
            uint8_t *out = tmp + ((size_t)fy * (size_t)w + (size_t)fx) * 4u;
            for (int c = 0; c < 4; c++) {
                double arriba = p00[c] + (p10[c] - p00[c]) * fxf;
                double abajo = p01[c] + (p11[c] - p01[c]) * fxf;
                double v = arriba + (abajo - arriba) * fyf;
                out[c] = (uint8_t)(v + 0.5);
            }
        }
    }
    LienzoTrans fuente = {w, h, (ptrdiff_t)w * 4, tmp};
    trans_mezcla(&destino, &fuente, x, y, modo, alfa, mascara);
    free(tmp);
}

// Una franja de filas de la ruta rápida 1:1 de textura_componer_afin: cada
// franja escribe filas de destino distintas, sin solaparse entre hilos.
typedef struct {
    const uint8_t *datos;
    ptrdiff_t tpaso;
    uint8_t *dst;
    ptrdiff_t zancada;
    int th, flip_y, dx0, dy0, fx0, fx1;
    int fy_base, fy_count;
} TexturaAfinaBanda;

static void textura_afina_banda(void *ctx, int i, int n) {
    TexturaAfinaBanda *t = (TexturaAfinaBanda *)ctx;
    int r0 = t->fy_base + (int)(((long)i * t->fy_count) / n);
    int r1 = t->fy_base + (int)(((long)(i + 1) * t->fy_count) / n);
    for (int fy = r0; fy < r1; fy++) {
        int sy = t->flip_y ? (t->th - 1 - fy) : fy;
        const uint8_t *sr = t->datos + (size_t)sy * (size_t)t->tpaso;
        uint8_t *dr = t->dst + (size_t)(t->dy0 + fy) * (size_t)t->zancada;
        int fx = t->fx0;
        while (fx < t->fx1) {
            if (fx + 4 <= t->fx1) {
                uint64_t z0, z1;
                memcpy(&z0, sr + (size_t)fx * 4, 8);
                memcpy(&z1, sr + (size_t)fx * 4 + 8, 8);
                if ((z0 | z1) == 0u) {
                    fx += 4;
                    continue;
                }
            }
            const uint8_t *s = sr + (size_t)fx * 4;
            unsigned sa = s[3];
            if (sa != 0u) {
                uint8_t *dst = dr + (size_t)(t->dx0 + fx) * 4;
                if (sa == 255u) {
                    memcpy(dst, s, 4);
                } else {
                    unsigned inv = 255u - sa;
                    for (int c = 0; c < 4; c++) {
                        unsigned tt = (unsigned)dst[c] * inv + 128u;
                        unsigned v = (unsigned)s[c] + ((tt + (tt >> 8)) >> 8);
                        dst[c] = (uint8_t)(v > 255u ? 255u : v);
                    }
                }
            }
            fx++;
        }
    }
}

// Compone una textura renderizada en espacio local del Form (sin giro) sobre
// el destino, aplicando la matriz afín local->dispositivo con muestreo bilineal.
static void textura_componer_afin(DispositivoAnacleto *d, const uint8_t *datos,
                                  int tw, int th, ptrdiff_t tpaso, Rect bbox_local,
                                  Matriz m_local_dev, Rect area, ModoFusion modo,
                                  float alfa, const MascaraSuave *mascara) {
    if (!d->destino || !datos || tw <= 0 || th <= 0 || rect_vacio_p(area)) return;
    double bw = bbox_local.x1 - bbox_local.x0;
    double bh = bbox_local.y1 - bbox_local.y0;
    if (!(bw > 0) || !(bh > 0)) return;
    Matriz inv;
    if (!matriz_inversa_d(m_local_dev, &inv)) return;
    LienzoTrans destino;
    if (!lienzo_trans_de(d->destino, &destino)) return;
    int w = pixeles_de(area.x1 - area.x0);
    int h = pixeles_de(area.y1 - area.y0);
    if (w <= 0 || h <= 0) return;
    int dx0 = (int)floor(area.x0 - d->origen.x);
    int dy0 = (int)floor(area.y0 - d->origen.y);
    // Ruta rápida 1:1 alineada a ejes (p. ej. la cenefa compartida de pergamino):
    // evita el búfer intermedio, el muestreo bilineal y los píxeles transparentes.
    if (modo == TRANS_NORMAL && alfa >= 0.999f && !mascara &&
        fabs(m_local_dev.b) < 1e-6 && fabs(m_local_dev.c) < 1e-6 &&
        m_local_dev.a > 0.0 && tw == w && th == h) {
        double x_a = m_local_dev.a * bbox_local.x0 + m_local_dev.e;
        double x_b = m_local_dev.a * bbox_local.x1 + m_local_dev.e;
        double y_a = m_local_dev.d * bbox_local.y0 + m_local_dev.f;
        double y_b = m_local_dev.d * bbox_local.y1 + m_local_dev.f;
        int flip_y = m_local_dev.d < 0.0;
        if (fabs(x_a - area.x0) < 0.05 && fabs(x_b - area.x1) < 0.05 &&
            fabs((flip_y ? y_b : y_a) - area.y0) < 0.05 &&
            fabs((flip_y ? y_a : y_b) - area.y1) < 0.05) {
            int fy0 = dy0 < 0 ? -dy0 : 0;
            int fy1 = dy0 + h > destino.alto ? destino.alto - dy0 : h;
            int fx0 = dx0 < 0 ? -dx0 : 0;
            int fx1 = dx0 + w > destino.ancho ? destino.ancho - dx0 : w;
            TexturaAfinaBanda tb = {datos, tpaso, destino.datos, destino.zancada,
                                    th, flip_y, dx0, dy0, fx0, fx1,
                                    fy0, fy1 - fy0};
            if (d->pool && pool_nucleos(d->pool) >= 2 && (fy1 - fy0) >= 128) {
                int n_strips = pool_nucleos(d->pool);
                if (n_strips > 16) n_strips = 16;
                pool_paralelo(d->pool, textura_afina_banda, &tb, n_strips);
            } else {
                textura_afina_banda(&tb, 0, 1);
            }
            return;
        }
    }
    uint8_t tmp_pila[4096 * 4];
    uint8_t *tmp;
    size_t npix = (size_t)w * (size_t)h;
    if (h > 0 && npix / (size_t)h != (size_t)w) return;
    if (npix > SIZE_MAX / 4u) return;
    size_t nbytes = npix * 4u;
    int tmp_en_pila = nbytes <= sizeof tmp_pila;
    if (tmp_en_pila) {
        tmp = tmp_pila;
        if (nbytes <= sizeof tmp_pila) memset(tmp_pila, 0, nbytes);
    } else {
        if (nbytes > d->afin_cap) {
            uint8_t *nbuf = a_realloc(d->afin_buf, nbytes);
            if (!nbuf) return;
            d->afin_buf = nbuf;
            d->afin_cap = nbytes;
        }
        tmp = d->afin_buf;
        if (!tmp) return;
        memset(tmp, 0, nbytes);
    }
    double sx_f = (double)tw / bw;
    double sy_f = (double)th / bh;
    for (int fy = 0; fy < h; fy++) {
        double py = area.y0 + (double)fy + 0.5;
        Punto p0 = matriz_aplica(inv, (Punto){area.x0 + 0.5, py});
        double tx = (p0.x - bbox_local.x0) * sx_f - 0.5;
        double ty = (p0.y - bbox_local.y0) * sy_f - 0.5;
        double dtx = inv.a * sx_f;
        double dty = inv.b * sy_f;
        uint8_t *out = tmp + (size_t)fy * (size_t)w * 4;
        int usar_fp = tw <= 16384 && th <= 16384 &&
                      fabs(dtx) < 32768.0 && fabs(dty) < 32768.0 &&
                      fabs(tx) < 1e9 && fabs(ty) < 1e9;
        if (usar_fp) {
            int64_t tx_fp = (int64_t)llround(tx * 65536.0);
            int64_t ty_fp = (int64_t)llround(ty * 65536.0);
            int64_t dtx_fp = (int64_t)llround(dtx * 65536.0);
            int64_t dty_fp = (int64_t)llround(dty * 65536.0);
            int64_t tw_max = ((int64_t)tw << 16) - 32768;
            int64_t th_max = ((int64_t)th << 16) - 32768;
            for (int fx = 0; fx < w; fx++, tx_fp += dtx_fp, ty_fp += dty_fp, out += 4) {
                if (tx_fp < -32768 || tx_fp >= tw_max || ty_fp < -32768 || ty_fp >= th_max)
                    continue;
                int x0 = tx_fp < 0 ? -1 : (int)((uint64_t)tx_fp >> 16);
                int y0 = ty_fp < 0 ? -1 : (int)((uint64_t)ty_fp >> 16);
                int64_t frac_x = tx_fp - (int64_t)x0 * 65536 + 128;
                int64_t frac_y = ty_fp - (int64_t)y0 * 65536 + 128;
                unsigned fxf = frac_x < 0 ? 0u : (unsigned)((uint64_t)frac_x >> 8);
                unsigned fyf = frac_y < 0 ? 0u : (unsigned)((uint64_t)frac_y >> 8);
                if (fxf > 256u) fxf = 256u;
                if (fyf > 256u) fyf = 256u;
                unsigned w00 = (256u - fxf) * (256u - fyf);
                unsigned w10 = fxf * (256u - fyf);
                unsigned w01 = (256u - fxf) * fyf;
                unsigned w11 = fxf * fyf;
                if (x0 >= 0 && x0 + 1 < tw && y0 >= 0 && y0 + 1 < th) {
                    const uint8_t *p00 = datos + (size_t)y0 * (size_t)tpaso + (size_t)x0 * 4;
                    const uint8_t *p10 = p00 + 4;
                    const uint8_t *p01 = p00 + (size_t)tpaso;
                    const uint8_t *p11 = p01 + 4;
                    for (int c = 0; c < 4; c++) {
                        out[c] = (uint8_t)((p00[c] * w00 + p10[c] * w10 + p01[c] * w01 +
                                            p11[c] * w11 + 32768u) >> 16);
                    }
                } else {
                    int ok_x0 = (x0 >= 0 && x0 < tw);
                    int ok_x1 = (x0 + 1 >= 0 && x0 + 1 < tw);
                    int ok_y0 = (y0 >= 0 && y0 < th);
                    int ok_y1 = (y0 + 1 >= 0 && y0 + 1 < th);
                    unsigned acc[4] = {32768u, 32768u, 32768u, 32768u};
                    if (ok_y0) {
                        const uint8_t *row0 = datos + (size_t)y0 * (size_t)tpaso;
                        if (ok_x0) {
                            const uint8_t *p00 = row0 + (size_t)x0 * 4;
                            for (int c = 0; c < 4; c++) acc[c] += (unsigned)p00[c] * w00;
                        }
                        if (ok_x1) {
                            const uint8_t *p10 = row0 + (size_t)(x0 + 1) * 4;
                            for (int c = 0; c < 4; c++) acc[c] += (unsigned)p10[c] * w10;
                        }
                    }
                    if (ok_y1) {
                        const uint8_t *row1 = datos + (size_t)(y0 + 1) * (size_t)tpaso;
                        if (ok_x0) {
                            const uint8_t *p01 = row1 + (size_t)x0 * 4;
                            for (int c = 0; c < 4; c++) acc[c] += (unsigned)p01[c] * w01;
                        }
                        if (ok_x1) {
                            const uint8_t *p11 = row1 + (size_t)(x0 + 1) * 4;
                            for (int c = 0; c < 4; c++) acc[c] += (unsigned)p11[c] * w11;
                        }
                    }
                    for (int c = 0; c < 4; c++) out[c] = (uint8_t)(acc[c] >> 16);
                }
            }
        } else {
            for (int fx = 0; fx < w; fx++, tx += dtx, ty += dty, out += 4) {
                if (tx < -0.5 || tx >= (double)tw - 0.5 || ty < -0.5 || ty >= (double)th - 0.5)
                    continue;
                int x0 = (int)floor(tx), y0 = (int)floor(ty);
                float fxf = (float)(tx - x0), fyf = (float)(ty - y0);
                float w00 = (1.0f - fxf) * (1.0f - fyf);
                float w10 = fxf * (1.0f - fyf);
                float w01 = (1.0f - fxf) * fyf;
                float w11 = fxf * fyf;
                if (x0 >= 0 && x0 + 1 < tw && y0 >= 0 && y0 + 1 < th) {
                    const uint8_t *p00 = datos + (size_t)y0 * (size_t)tpaso + (size_t)x0 * 4;
                    const uint8_t *p10 = p00 + 4;
                    const uint8_t *p01 = p00 + (size_t)tpaso;
                    const uint8_t *p11 = p01 + 4;
                    for (int c = 0; c < 4; c++) {
                        float v = (float)p00[c] * w00 + (float)p10[c] * w10 +
                                  (float)p01[c] * w01 + (float)p11[c] * w11;
                        out[c] = (uint8_t)(v + 0.5f);
                    }
                } else {
                    int ok_x0 = (x0 >= 0 && x0 < tw);
                    int ok_x1 = (x0 + 1 >= 0 && x0 + 1 < tw);
                    int ok_y0 = (y0 >= 0 && y0 < th);
                    int ok_y1 = (y0 + 1 >= 0 && y0 + 1 < th);
                    float acc[4] = {0.5f, 0.5f, 0.5f, 0.5f};
                    if (ok_y0) {
                        const uint8_t *row0 = datos + (size_t)y0 * (size_t)tpaso;
                        if (ok_x0) {
                            const uint8_t *p00 = row0 + (size_t)x0 * 4;
                            for (int c = 0; c < 4; c++) acc[c] += (float)p00[c] * w00;
                        }
                        if (ok_x1) {
                            const uint8_t *p10 = row0 + (size_t)(x0 + 1) * 4;
                            for (int c = 0; c < 4; c++) acc[c] += (float)p10[c] * w10;
                        }
                    }
                    if (ok_y1) {
                        const uint8_t *row1 = datos + (size_t)(y0 + 1) * (size_t)tpaso;
                        if (ok_x0) {
                            const uint8_t *p01 = row1 + (size_t)x0 * 4;
                            for (int c = 0; c < 4; c++) acc[c] += (float)p01[c] * w01;
                        }
                        if (ok_x1) {
                            const uint8_t *p11 = row1 + (size_t)(x0 + 1) * 4;
                            for (int c = 0; c < 4; c++) acc[c] += (float)p11[c] * w11;
                        }
                    }
                    for (int c = 0; c < 4; c++) out[c] = (uint8_t)acc[c];
                }
            }
        }
    }
    EntrePaso paso;
    memset(&paso, 0, sizeof paso);
    paso.lienzo = (LienzoTrans){w, h, (ptrdiff_t)w * 4, tmp};
    paso.modo = modo;
    paso.alfa = alfa;
    paso.mascara = mascara;
    paso.aislado = 1;
    trans_componer(&destino, &paso, dx0, dy0);
}

// ------------------------------------------------------------------ pila de grupos

static int grupo_empujar(DispositivoAnacleto *d, const GrupoTrans *g) {
    if (d->n_grupos == d->cap_grupos) {
        size_t nc = d->cap_grupos ? d->cap_grupos * 2 : GRUPOS_INICIAL;
        GrupoTrans *p = a_realloc(d->grupos, nc * sizeof *p);
        if (!p) return 0;
        d->grupos = p;
        d->cap_grupos = nc;
    }
    d->grupos[d->n_grupos++] = *g;
    return 1;
}

// ------------------------------------------------------------------ recortes

// Extensión del lienzo actual en espacio de dispositivo.
static Rect rect_destino(const DispositivoAnacleto *d) {
    if (!d->destino) return rect_vacio();
    return rect_trasladar(rect_lienzo(d->destino), d->origen.x, d->origen.y);
}

// Matriz que lleva del espacio de usuario al del lienzo de destino: primero la
// CTM del dispositivo (usuario a píxeles de la página) y después la traslación
// del origen del destino (píxeles de la página a píxeles del lienzo).
static Matriz matriz_lienzo(const DispositivoAnacleto *d, const Estado *e) {
    return matriz_mul(e->ctm, traslacion(-d->origen.x, -d->origen.y));
}

// Recorte de una operación, en espacio de dispositivo de página: el del
// estado, el del lienzo y el que trae el intérprete.
static Rect recorte_operacion(DispositivoAnacleto *d, Estado *e, const Clip *clip) {
    Rect r = rect_interseca(e->clip, rect_destino(d));
    if (clip && rect_finito(clip->caja)) {
        r = rect_interseca(r, caja_transformada(clip->caja, e->ctm));
    }
    return r;
}

// ------------------------------------------------------------------ caminos

// Copia un camino del intérprete (segmentos en coordenadas de página) al
// formato del rasterizador.
static Ruta *ruta_raster_de(const RutaContenido *rc) {
    Ruta *r = ruta_nueva();
    if (!r || !rc) return r;
    if (rc->n > 64 && rc->n <= (size_t)INT_MAX)
        ruta_reservar(r, (int)rc->n);
    for (size_t i = 0; i < rc->n; i++) {
        const Segmento *s = &rc->seg[i];
        switch (s->tipo) {
            case SEG_MOVER:
                ruta_mover(r, s->p0.x, s->p0.y);
                break;
            case SEG_LINEA:
                ruta_linea(r, s->p0.x, s->p0.y);
                break;
            case SEG_CURVA:
                ruta_curva(r, s->p0.x, s->p0.y, s->p1.x, s->p1.y, s->p2.x, s->p2.y);
                break;
            case SEG_CERRAR:
                ruta_cerrar(r);
                break;
        }
    }
    return r;
}

// ------------------------------------------------------------------ bandas

static Rect banda_de(const TareaBanda *t, int i) {
    double ini = t->recorte.y0 + (double)i * t->alto_banda;
    double fin = ini + t->alto_banda;
    if (fin > t->recorte.y1) fin = t->recorte.y1;
    // Fronteras enteras y contiguas: el rasterizador trabaja con
    // [floor(ini), ceil(fin)) y, si las bandas compartieran la fila del borde,
    // la pintarían dos veces (y dos hilos escribirían a la vez).
    int y0 = (int)floor(ini);
    int y1 = fin >= t->recorte.y1 ? (int)ceil(t->recorte.y1) : (int)floor(fin);
    if (y1 < y0) y1 = y0;
    return (Rect){t->recorte.x0, y0, t->recorte.x1, y1};
}

static Pintor *banda_pintor_de(const TareaBanda *t, int i, int *propio) {
    if (t->dev && i >= 0 && i < BANDAS_MAX) {
        if (t->dev->pintores_banda[i] && t->dev->pintores_banda_lienzo[i] == t->lienzo) {
            *propio = 0;
            return t->dev->pintores_banda[i];
        }
        if (t->dev->pintores_banda[i]) pintor_libre(t->dev->pintores_banda[i]);
        Pintor *p = pintor_nuevo(t->lienzo);
        t->dev->pintores_banda[i] = p;
        t->dev->pintores_banda_lienzo[i] = p ? t->lienzo : NULL;
        *propio = 0;
        return p;
    }
    *propio = 1;
    return pintor_nuevo(t->lienzo);
}

static void banda_rellenar(void *ctx, int i, int n) {
    (void)n;
    const TareaBanda *t = (const TareaBanda *)ctx;
    int propio = 0;
    Pintor *p = banda_pintor_de(t, i, &propio);
    if (!p) return;
    Rect b = banda_de(t, i);
    pintor_matriz(p, t->m);
    pintor_color_relleno(p, t->color);
    pintor_color_trazo(p, t->color);
    pintor_clip_reiniciar(p);
    pintor_clip_rect(p, b);
    pintor_rellenar_rango(p, t->ruta, (ReglaRelleno)t->regla, (int)floor(b.y0), (int)ceil(b.y1));
    if (propio) pintor_libre(p);
}

static void banda_trazar(void *ctx, int i, int n) {
    (void)n;
    const TareaBanda *t = (const TareaBanda *)ctx;
    int propio = 0;
    Pintor *p = banda_pintor_de(t, i, &propio);
    if (!p) return;
    Rect b = banda_de(t, i);
    pintor_matriz(p, t->m);
    pintor_color_relleno(p, t->color);
    pintor_color_trazo(p, t->color);
    pintor_grosor(p, t->grosor);
    pintor_guion(p, t->guion, t->nguion, t->fase);
    pintor_extremo(p, (TipoExtremo)t->extremo);
    pintor_union(p, (TipoUnion)t->union_);
    pintor_limite_miter(p, t->inglete);
    pintor_clip_reiniciar(p);
    pintor_clip_rect(p, b);
    pintor_trazar_rango(p, t->ruta, (int)floor(b.y0), (int)ceil(b.y1));
    if (propio) pintor_libre(p);
}

// Bandas en que se parte una forma: usa bandas finas cuando hay muchos segmentos
// para repartir también las formas medianas entre los núcleos.
static int bandas_para(const DispositivoAnacleto *d, Rect area, size_t n_seg) {
    if (!d->pool) return 1;
    double alto = area.y1 - area.y0;
    double min_filas = n_seg >= 24 ? 16.0 : (double)FILAS_POR_BANDA;
    if (alto < min_filas) return 1;
    int nucleos = pool_nucleos(d->pool);
    if (nucleos < 2) return 1;
    int n = (int)(alto / min_filas);
    if (n > nucleos) n = nucleos;
    if (n > BANDAS_MAX) n = BANDAS_MAX;
    return n < 1 ? 1 : n;
}

// ------------------------------------------------------------------ pintado

// Prepara el pintor del destino con un recorte en coordenadas del lienzo.
static double grosor_hairline_tex(const DispositivoAnacleto *d, double grosor, Matriz m) {
    if (grosor <= 0.0 && d->escala_tex > 1.0) {
        double esc = matriz_escala(m);
        if (esc > 1e-12 && isfinite(esc)) return d->escala_tex / esc;
    }
    return grosor;
}

static Pintor *pincel_preparar(DispositivoAnacleto *d, Matriz m, Color color, double grosor,
                               const double *guion, int nguion, double fase, Rect recorte) {
    Pintor *p = pincel_de(d);
    if (!p) return NULL;
    grosor = grosor_hairline_tex(d, grosor, m);
    pintor_matriz(p, m);
    pintor_color_relleno(p, color);
    pintor_color_trazo(p, color);
    pintor_grosor(p, grosor);
    pintor_guion(p, guion, nguion, fase);
    pintor_clip_reiniciar(p);
    pintor_clip_rect(p, recorte);
    return p;
}

// ------------------------------------------------------------------ recortes circulares

// Detecta si un camino transformado por `m` representa un círculo (4..16 arcos
// Bézier cúbicos en cualquier sentido y con cualquier vértice inicial).
static int ruta_es_circulo(const RutaContenido *r, Matriz m,
                           double *ocx, double *ocy, double *orad) {
    if (!r || r->n < 5 || r->n > 18) return 0;
    if (r->seg[0].tipo != SEG_MOVER) return 0;
    size_t k = r->n - 1;
    if (r->seg[k].tipo == SEG_CERRAR) k--;
    if (k < 4 || k > 16) return 0;
    Punto pts[17];
    pts[0] = matriz_aplica(m, r->seg[0].p0);
    if (!isfinite(pts[0].x) || !isfinite(pts[0].y)) return 0;
    double sx = 0.0, sy = 0.0;
    for (size_t i = 1; i <= k; i++) {
        if (r->seg[i].tipo != SEG_CURVA) return 0;
        Punto p = matriz_aplica(m, r->seg[i].p2);
        if (!isfinite(p.x) || !isfinite(p.y)) return 0;
        pts[i] = p;
        sx += p.x;
        sy += p.y;
    }
    // El punto final debe cerrar sobre el inicial (distancia al cuadrado: sin hypot).
    double dx0 = pts[k].x - pts[0].x, dy0 = pts[k].y - pts[0].y;
    double cx = sx / (double)k, cy = sy / (double)k;
    double r2 = (pts[0].x - cx) * (pts[0].x - cx) + (pts[0].y - cy) * (pts[0].y - cy);
    if (!(r2 >= 0.25) || !isfinite(r2)) return 0;
    double rad = sqrt(r2);
    double tol = rad * 0.004;
    if (tol < 0.25) tol = 0.25;
    double rmin = rad - tol, rmax = rad + tol;
    double rmin2 = rmin > 0.0 ? rmin * rmin : 0.0;
    double rmax2 = rmax * rmax;
    if (dx0 * dx0 + dy0 * dy0 > tol * tol) return 0;
    for (size_t i = 0; i < k; i++) {
        double ex = pts[i].x - cx, ey = pts[i].y - cy;
        double d2 = ex * ex + ey * ey;
        if (d2 < rmin2 || d2 > rmax2) return 0;
        // Comprueba el punto medio t=0.5 de cada curva Bézier cúbica.
        Punto c0 = matriz_aplica(m, r->seg[i + 1].p0);
        Punto c1 = matriz_aplica(m, r->seg[i + 1].p1);
        double mx = 0.125 * pts[i].x + 0.375 * c0.x + 0.375 * c1.x + 0.125 * pts[i + 1].x - cx;
        double my = 0.125 * pts[i].y + 0.375 * c0.y + 0.375 * c1.y + 0.125 * pts[i + 1].y - cy;
        double m2 = mx * mx + my * my;
        if (m2 < rmin2 || m2 > rmax2) return 0;
    }
    *ocx = cx;
    *ocy = cy;
    *orad = rad;
    return 1;
}

static inline uint32_t color_a_rgba8(Color c) {
    float r = c.r < 0.0f ? 0.0f : (c.r > 1.0f ? 1.0f : c.r);
    float g = c.g < 0.0f ? 0.0f : (c.g > 1.0f ? 1.0f : c.g);
    float b = c.b < 0.0f ? 0.0f : (c.b > 1.0f ? 1.0f : c.b);
    unsigned rb = (unsigned)(r * 255.0f + 0.5f);
    unsigned gb = (unsigned)(g * 255.0f + 0.5f);
    unsigned bb = (unsigned)(b * 255.0f + 0.5f);
    return (UINT32_C(255) << 24) | (bb << 16) | (gb << 8) | rb;
}

static void circ_acumular_tramo(float *acc_row, int w, float x0, float x1,
                                float sr, float sg, float sb) {
    if (x0 < 0.0f) x0 = 0.0f;
    if (x1 > (float)w) x1 = (float)w;
    if (!(x1 > x0)) return;
    int i0 = (int)x0;
    int i1 = (int)x1;
    if (i0 < 0) i0 = 0;
    if (i0 >= w) return;
    if (i1 > w) i1 = w;
    if (i0 == i1) {
        float ws = (x1 - x0) * 0.25f;
        float *p = acc_row + (size_t)i0 * 4u;
        p[0] += ws * sr;
        p[1] += ws * sg;
        p[2] += ws * sb;
        p[3] += ws * 255.0f;
        return;
    }
    int ini = i0;
    if (x0 > (float)i0) {
        float ws = ((float)(i0 + 1) - x0) * 0.25f;
        float *p = acc_row + (size_t)i0 * 4u;
        p[0] += ws * sr;
        p[1] += ws * sg;
        p[2] += ws * sb;
        p[3] += ws * 255.0f;
        ini = i0 + 1;
    }
    int fin = i1 < w ? i1 : w;
    float fr = sr * 0.25f;
    float fg = sg * 0.25f;
    float fb = sb * 0.25f;
    float fa = 255.0f * 0.25f;
    for (int x = ini; x < fin; x++) {
        float *p = acc_row + (size_t)x * 4u;
        p[0] += fr;
        p[1] += fg;
        p[2] += fb;
        p[3] += fa;
    }
    if (i1 < w && x1 > (float)i1) {
        float ws = (x1 - (float)i1) * 0.25f;
        float *p = acc_row + (size_t)i1 * 4u;
        p[0] += ws * sr;
        p[1] += ws * sg;
        p[2] += ws * sb;
        p[3] += ws * 255.0f;
    }
}

static int clip_todo_rect_alineado(const Clip *clip, Matriz m);
static int subcamino_es_rect_alineado(const Segmento *seg, size_t n, Matriz m,
                                      Rect *out);
static int camino_es_rect_alineado(const RutaContenido *r, Matriz m);
static int rellenar_rect_alineado_u8(DispositivoAnacleto *d, Estado *e,
                                     const RutaContenido *r, Color c, Rect area,
                                     const Clip *clip);

// ------------------------------------------------------------------ máscara de recorte y knockout

static void clip_mascara_unref(ClipMascara *cm) {
    if (!cm) return;
    if (--cm->refs > 0) return;
    free(cm->alfa);
    free(cm->reglas);
    free(cm->counts);
    free(cm->segs);
    free(cm);
}

static int matriz_exacta_igual(Matriz a, Matriz b) {
    return bits_double(a.a) == bits_double(b.a) &&
           bits_double(a.b) == bits_double(b.b) &&
           bits_double(a.c) == bits_double(b.c) &&
           bits_double(a.d) == bits_double(b.d) &&
           bits_double(a.e) == bits_double(b.e) &&
           bits_double(a.f) == bits_double(b.f);
}

static int clip_mascara_coincide(const ClipMascara *cm, const Clip *clip, Matriz m_dev) {
    if (!cm || !cm->cacheable || !clip || !clip->recortes) return 0;
    if (cm->n_recortes != (int)clip->n) return 0;
    if (!matriz_exacta_igual(cm->m_dev, m_dev)) return 0;
    size_t off = 0;
    for (size_t i = 0; i < clip->n; i++) {
        int reg = clip->recortes[i].regla ? 1 : 0;
        const RutaContenido *r = clip->recortes[i].ruta;
        size_t rn = r ? r->n : 0;
        if (cm->reglas[i] != reg || cm->counts[i] != rn) return 0;
        if (rn > 0) {
            if (!r->seg || off + rn > cm->total_seg) return 0;
            if (memcmp(cm->segs + off, r->seg, rn * sizeof(Segmento)) != 0) return 0;
            off += rn;
        }
    }
    return off == cm->total_seg;
}

// 1 si el recorte es un cuadrilátero convexo de 4 vértices que contiene
// estrictamente toda la caja [x0, x1] x [y0, y1] (con >0.5 px de margen).
static int clip_cuad_contiene_caja(const RutaContenido *cr, Matriz m,
                                   double x0, double y0, double x1, double y1) {
    if (!cr || !cr->seg || (cr->n != 4 && cr->n != 5)) return 0;
    if (cr->seg[0].tipo != SEG_MOVER || cr->seg[1].tipo != SEG_LINEA ||
        cr->seg[2].tipo != SEG_LINEA || cr->seg[3].tipo != SEG_LINEA)
        return 0;
    if (cr->n == 5) {
        if (cr->seg[4].tipo == SEG_LINEA) {
            double esc0 = fmax(1.0, fmax(fabs(cr->seg[0].p0.x), fabs(cr->seg[0].p0.y)));
            if (fabs(cr->seg[4].p0.x - cr->seg[0].p0.x) > 1e-6 * esc0 ||
                fabs(cr->seg[4].p0.y - cr->seg[0].p0.y) > 1e-6 * esc0)
                return 0;
        } else if (cr->seg[4].tipo != SEG_CERRAR) {
            return 0;
        }
    }
    Punto p[4];
    for (int i = 0; i < 4; i++) {
        p[i] = matriz_aplica(m, cr->seg[i].p0);
        if (!isfinite(p[i].x) || !isfinite(p[i].y)) return 0;
    }
    int dir = 0;
    const Punto esq[4] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
    for (int i = 0; i < 4; i++) {
        Punto a = p[i], b = p[(i + 1) & 3];
        double ex = b.x - a.x, ey = b.y - a.y;
        double elen = hypot(ex, ey);
        if (!(elen > 0.0) || !isfinite(elen)) return 0;
        double c2 = ex * (p[(i + 2) & 3].y - a.y) - ey * (p[(i + 2) & 3].x - a.x);
        double c3 = ex * (p[(i + 3) & 3].y - a.y) - ey * (p[(i + 3) & 3].x - a.x);
        if (fabs(c2) <= 1e-9 * elen || fabs(c3) <= 1e-9 * elen) return 0;
        int s = c2 > 0.0 ? 1 : -1;
        if ((c3 > 0.0 ? 1 : -1) != s) return 0;
        if (dir == 0) dir = s;
        else if (s != dir) return 0;
        double inv = (double)dir / elen;
        for (int k = 0; k < 4; k++) {
            double dist = (ex * (esq[k].y - a.y) - ey * (esq[k].x - a.x)) * inv;
            if (!(dist > 0.5)) return 0;
        }
    }
    return 1;
}

typedef struct {
    uint64_t k0, k1, k2, k3;
    double ax, ay, bx, by;
    int64_t mult;
    uint8_t usado;
} ClipDedupEdge;

static int clip_dedup_agregar(ClipDedupEdge *tab, size_t mask, int *n_uniq,
                              double ax, double ay, double bx, double by) {
    if (!isfinite(ax) || !isfinite(ay) || !isfinite(bx) || !isfinite(by)) return 1;
    if (ay == by) return 1;
    int64_t dir = 1;
    if (by < ay) {
        double tx = ax; ax = bx; bx = tx;
        double ty = ay; ay = by; by = ty;
        dir = -1;
    }
    if (ax == 0.0) ax = 0.0;
    if (ay == 0.0) ay = 0.0;
    if (bx == 0.0) bx = 0.0;
    if (by == 0.0) by = 0.0;
    uint64_t k0 = bits_double(ax), k1 = bits_double(ay);
    uint64_t k2 = bits_double(bx), k3 = bits_double(by);
    uint64_t h = UINT64_C(1469598103934665603);
    h = clave_mezcla(h, k0);
    h = clave_mezcla(h, k1);
    h = clave_mezcla(h, k2);
    h = clave_mezcla(h, k3);
    size_t idx = (size_t)h & mask;
    for (;;) {
        ClipDedupEdge *e = &tab[idx];
        if (!e->usado) {
            if (*n_uniq >= 65536) return 0;
            e->k0 = k0; e->k1 = k1; e->k2 = k2; e->k3 = k3;
            e->ax = ax; e->ay = ay; e->bx = bx; e->by = by;
            e->mult = dir;
            e->usado = 1;
            (*n_uniq)++;
            return 1;
        }
        if (e->k0 == k0 && e->k1 == k1 && e->k2 == k2 && e->k3 == k3) {
            e->mult += dir;
            return 1;
        }
        idx = (idx + 1u) & mask;
    }
}

// Rasterizador exacto por líneas de barrido para recortes poligonales muy
// grandes con aristas repetidas (evita duplicar decenas de millones de
// segmentos en la memoria de raster.c).
static int clip_rellenar_dedup(const RutaContenido *cr, Matriz m_clip,
                               ReglaRelleno reg, int mw, int mh,
                               int rx0, int ry0, int rx1, int ry1,
                               uint8_t *alfa) {
    if (!cr || !cr->seg || !alfa || mw <= 0 || mh <= 0) return 0;
    if (rx0 < 0) rx0 = 0;
    if (ry0 < 0) ry0 = 0;
    if (rx1 > mw) rx1 = mw;
    if (ry1 > mh) ry1 = mh;
    if (rx0 >= rx1 || ry0 >= ry1) {
        memset(alfa, 0, (size_t)mw * (size_t)mh);
        return 1;
    }
    if ((size_t)mh > SIZE_MAX / (size_t)(mw + 1) ||
        (size_t)mh * (size_t)(mw + 1) > 16777216u)
        return 0;
    const size_t cap = 131072u;
    const size_t mask = cap - 1u;
    ClipDedupEdge *tab = a_calloc(cap, sizeof *tab);
    if (!tab) return 0;
    int n_uniq = 0;
    int en_sub = 0;
    Punto ini = {0, 0}, prev = {0, 0};
    for (size_t i = 0; i < cr->n; i++) {
        const Segmento *s = &cr->seg[i];
        switch (s->tipo) {
            case SEG_MOVER:
                if (en_sub && (prev.x != ini.x || prev.y != ini.y)) {
                    if (!clip_dedup_agregar(tab, mask, &n_uniq, prev.x, prev.y, ini.x, ini.y)) {
                        free(tab);
                        return 0;
                    }
                }
                ini = matriz_aplica(m_clip, s->p0);
                prev = ini;
                en_sub = 1;
                break;
            case SEG_LINEA: {
                if (!en_sub) {
                    ini = matriz_aplica(m_clip, s->p0);
                    prev = ini;
                    en_sub = 1;
                    break;
                }
                Punto p = matriz_aplica(m_clip, s->p0);
                if (!clip_dedup_agregar(tab, mask, &n_uniq, prev.x, prev.y, p.x, p.y)) {
                    free(tab);
                    return 0;
                }
                prev = p;
                break;
            }
            case SEG_CERRAR:
                if (en_sub && (prev.x != ini.x || prev.y != ini.y)) {
                    if (!clip_dedup_agregar(tab, mask, &n_uniq, prev.x, prev.y, ini.x, ini.y)) {
                        free(tab);
                        return 0;
                    }
                }
                prev = ini;
                en_sub = 0;
                break;
            case SEG_CURVA:
                free(tab);
                return 0;
        }
    }
    if (en_sub && (prev.x != ini.x || prev.y != ini.y)) {
        if (!clip_dedup_agregar(tab, mask, &n_uniq, prev.x, prev.y, ini.x, ini.y)) {
            free(tab);
            return 0;
        }
    }
    size_t row_stride = (size_t)mw + 1u;
    int64_t *diff = a_calloc((size_t)mh * row_stride, sizeof *diff);
    if (!diff) {
        free(tab);
        return 0;
    }
    for (size_t i = 0; i < cap; i++) {
        const ClipDedupEdge *e = &tab[i];
        if (!e->usado || e->mult == 0) continue;
        if (e->by <= (double)ry0 || e->ay >= (double)ry1) continue;
        double dpy0 = ceil(e->ay - 0.5);
        double dpy1 = floor(e->by - 0.5);
        if (dpy0 < (double)ry0) dpy0 = (double)ry0;
        if (dpy1 > (double)(ry1 - 1)) dpy1 = (double)(ry1 - 1);
        if (dpy0 > dpy1) continue;
        int py0 = (int)dpy0;
        int py1 = (int)dpy1;
        while (py0 <= py1 && (double)py0 + 0.5 < e->ay) py0++;
        while (py1 >= py0 && (double)py1 + 0.5 >= e->by) py1--;
        if (py0 > py1) continue;
        double dx_dy = (e->bx - e->ax) / (e->by - e->ay);
        for (int py = py0; py <= py1; py++) {
            double dxc = e->ax + ((double)py + 0.5 - e->ay) * dx_dy;
            if (!isfinite(dxc) || dxc >= (double)rx1 + 0.5) continue;
            int ix = dxc <= 0.5 ? 0 : (dxc >= (double)mw + 0.5 ? mw : (int)ceil(dxc - 0.5));
            if (ix < 0) ix = 0;
            if (ix < mw) diff[(size_t)py * row_stride + (size_t)ix] += e->mult;
        }
    }
    free(tab);
    int par = (reg == REGLA_PAR_IMPAR);
    memset(alfa, 0, (size_t)mw * (size_t)mh);
    for (int py = ry0; py < ry1; py++) {
        const int64_t *dr = diff + (size_t)py * row_stride;
        uint8_t *ar = alfa + (size_t)py * (size_t)mw;
        int64_t w = 0;
        for (int px = 0; px < rx1; px++) {
            w += dr[px];
            if (px >= rx0) {
                int dentro = par ? ((w & 1) != 0) : (w != 0);
                ar[px] = dentro ? 255u : 0u;
            }
        }
    }
    free(diff);
    return 1;
}

static ClipMascara *clip_mascara_construir(DispositivoAnacleto *d, const Clip *clip,
                                           Matriz m_dev, int mx0, int my0, int mw, int mh,
                                           int guardar_cache, int ultimo_acierto) {
    if (!clip || !clip->recortes || mw <= 0 || mh <= 0) return NULL;
    if ((int64_t)mw * (int64_t)mh > CLIP_TILE_MAX_PX) return NULL;
    size_t total_seg = 0;
    int vacio = 0;
    int n_no_rect = 0;
    size_t unico_nr_idx = 0;
    double tx0 = (double)mx0, ty0 = (double)my0;
    double tx1 = (double)(mx0 + mw), ty1 = (double)(my0 + mh);
    for (size_t i = 0; i < clip->n; i++) {
        const RutaContenido *cr = clip->recortes[i].ruta;
        if (!cr) continue;
        if (cr->n == 0 || !cr->seg) {
            vacio = 1;
            break;
        }
        if (total_seg > SIZE_MAX - cr->n) return NULL;
        total_seg += cr->n;
        if (!subcamino_es_rect_alineado(cr->seg, cr->n, m_dev, NULL) &&
            !clip_cuad_contiene_caja(cr, m_dev, tx0, ty0, tx1, ty1)) {
            unico_nr_idx = i;
            n_no_rect++;
        }
    }
    int cacheable = guardar_cache && clip->n <= (size_t)INT_MAX &&
                    total_seg <= CLIP_CACHE_MAX_SEG &&
                    (int64_t)mw * (int64_t)mh <= CLIP_TILE_MAX_PX;
    ClipMascara *cm = a_calloc(1, sizeof *cm);
    if (!cm) return NULL;
    cm->x0 = mx0;
    cm->y0 = my0;
    cm->w = mw;
    cm->h = mh;
    cm->m_dev = m_dev;
    cm->n_recortes = (int)clip->n;
    cm->total_seg = total_seg;
    cm->vacio = vacio;
    cm->cacheable = cacheable;
    cm->ultimo_acierto = ultimo_acierto;
    cm->refs = 1;
    if (cacheable) {
        cm->reglas = a_malloc(clip->n * sizeof *cm->reglas);
        cm->counts = a_malloc(clip->n * sizeof *cm->counts);
        cm->segs = total_seg ? a_malloc(total_seg * sizeof *cm->segs) : NULL;
        if (!cm->reglas || !cm->counts || (total_seg && !cm->segs)) {
            cacheable = 0;
            cm->cacheable = 0;
            free(cm->reglas);
            free(cm->counts);
            free(cm->segs);
            cm->reglas = NULL;
            cm->counts = NULL;
            cm->segs = NULL;
        } else {
            size_t off = 0;
            for (size_t i = 0; i < clip->n; i++) {
                const RutaContenido *cr = clip->recortes[i].ruta;
                size_t rn = cr ? cr->n : 0;
                cm->reglas[i] = clip->recortes[i].regla ? 1 : 0;
                cm->counts[i] = rn;
                if (rn > 0 && cr->seg) {
                    memcpy(cm->segs + off, cr->seg, rn * sizeof(Segmento));
                    off += rn;
                }
            }
            cm->total_seg = off;
        }
    }
    if (!vacio) {
        size_t nbytes = (size_t)mw * (size_t)mh;
        uint8_t *alfa = a_malloc(nbytes);
        if (!alfa) {
            clip_mascara_unref(cm);
            return NULL;
        }
        Matriz m_clip = matriz_mul(m_dev, traslacion(-(double)mx0, -(double)my0));
        // Camino rápido O(N) con deduplicación exacta de aristas para recortes
        // poligonales enormes (p. ej. recorte_millones con 20M de vértices).
        if (n_no_rect == 1) {
            const RutaContenido *cr_nr = clip->recortes[unico_nr_idx].ruta;
            if (cr_nr && cr_nr->n > 65536u) {
                int rx0 = 0, ry0 = 0, rx1 = mw, ry1 = mh;
                for (size_t i = 0; i < clip->n; i++) {
                    const RutaContenido *cr = clip->recortes[i].ruta;
                    Rect rc;
                    if (cr && subcamino_es_rect_alineado(cr->seg, cr->n, m_dev, &rc)) {
                        int c0 = (int)floor(rc.x0 - (double)mx0);
                        int r0 = (int)floor(rc.y0 - (double)my0);
                        int c1 = (int)ceil(rc.x1 - (double)mx0);
                        int r1 = (int)ceil(rc.y1 - (double)my0);
                        if (c0 > rx0) rx0 = c0;
                        if (r0 > ry0) ry0 = r0;
                        if (c1 < rx1) rx1 = c1;
                        if (r1 < ry1) ry1 = r1;
                    }
                }
                ReglaRelleno reg_nr =
                    clip->recortes[unico_nr_idx].regla ? REGLA_PAR_IMPAR : REGLA_NO_NULA;
                if (clip_rellenar_dedup(cr_nr, m_clip, reg_nr, mw, mh,
                                        rx0, ry0, rx1, ry1, alfa)) {
                    cm->alfa = alfa;
                    if (cacheable) {
                        clip_mascara_unref(d->clip_mask);
                        d->clip_mask = cm;
                        cm->refs++;
                    }
                    return cm;
                }
            }
        }
        Lienzo *ml = lienzo_nuevo(mw, mh);
        Pintor *mp = ml ? pintor_nuevo(ml) : NULL;
        if (!ml || !mp) {
            free(alfa);
            pintor_libre(mp);
            lienzo_libre(ml);
            clip_mascara_unref(cm);
            return NULL;
        }
        // Primer pase: recortes rectangulares alineados en O(1).
        for (size_t i = 0; i < clip->n; i++) {
            const RutaContenido *cr = clip->recortes[i].ruta;
            Rect rc;
            if (cr && subcamino_es_rect_alineado(cr->seg, cr->n, m_dev, &rc))
                pintor_clip_rect(mp, rect_trasladar(rc, -(double)mx0, -(double)my0));
        }
        int ok = 1;
        int idx_nr = 0;
        for (size_t i = 0; i < clip->n && ok; i++) {
            const RutaContenido *cr = clip->recortes[i].ruta;
            if (!cr || subcamino_es_rect_alineado(cr->seg, cr->n, m_dev, NULL) ||
                clip_cuad_contiene_caja(cr, m_dev, tx0, ty0, tx1, ty1))
                continue;
            Ruta *rr = ruta_raster_de(cr);
            if (!rr) {
                ok = 0;
                break;
            }
            ReglaRelleno reg = clip->recortes[i].regla ? REGLA_PAR_IMPAR : REGLA_NO_NULA;
            pintor_matriz(mp, m_clip);
            if (idx_nr + 1 < n_no_rect) {
                if (!pintor_clip_ruta(mp, rr, reg)) ok = 0;
            } else {
                pintor_color_relleno(mp, (Color){1, 1, 1, 1});
                pintor_rellenar(mp, rr, reg);
            }
            ruta_libre(rr);
            idx_nr++;
        }
        if (ok && n_no_rect == 0) {
            pintor_matriz(mp, matriz_identidad());
            pintor_color_relleno(mp, (Color){1, 1, 1, 1});
            Ruta *cuadro = ruta_nueva();
            if (cuadro) {
                ruta_rect(cuadro, 0, 0, (double)mw, (double)mh);
                pintor_rellenar(mp, cuadro, REGLA_NO_NULA);
                ruta_libre(cuadro);
            } else {
                ok = 0;
            }
        }
        if (!ok) {
            free(alfa);
            pintor_libre(mp);
            lienzo_libre(ml);
            clip_mascara_unref(cm);
            return NULL;
        }
        const uint8_t *md = lienzo_datos_const(ml);
        int mpaso = lienzo_paso(ml);
        for (int yy = 0; yy < mh; yy++) {
            const uint8_t *fila = md + (size_t)yy * (size_t)mpaso;
            uint8_t *dst = alfa + (size_t)yy * (size_t)mw;
            for (int xx = 0; xx < mw; xx++) dst[xx] = fila[xx * 4 + 3];
        }
        pintor_libre(mp);
        lienzo_libre(ml);
        cm->alfa = alfa;
    }
    if (cacheable) {
        clip_mascara_unref(d->clip_mask);
        d->clip_mask = cm;
        cm->refs++;
    }
    return cm;
}

static ClipMascara *clip_mascara_obtener(DispositivoAnacleto *d, const Estado *e,
                                         const Clip *clip, Rect dst_area,
                                         int *out_vacio) {
    *out_vacio = 0;
    if (!d || !d->destino || !clip || !clip->recortes) return NULL;
    int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
    int tx0 = (int)floor(dst_area.x0), ty0 = (int)floor(dst_area.y0);
    int tx1 = (int)ceil(dst_area.x1), ty1 = (int)ceil(dst_area.y1);
    if (tx0 < 0) tx0 = 0;
    if (ty0 < 0) ty0 = 0;
    if (tx1 > lw) tx1 = lw;
    if (ty1 > lh) ty1 = lh;
    if (tx0 >= tx1 || ty0 >= ty1) {
        *out_vacio = 1;
        return NULL;
    }
    Matriz m_dev = matriz_lienzo(d, e);
    int expandir = 0;
    if (clip_mascara_coincide(d->clip_mask, clip, m_dev)) {
        ClipMascara *cm = d->clip_mask;
        if (cm->vacio) {
            *out_vacio = 1;
            return NULL;
        }
        if (tx0 >= cm->x0 && ty0 >= cm->y0 &&
            tx1 <= cm->x0 + cm->w && ty1 <= cm->y0 + cm->h) {
            cm->ultimo_acierto = 1;
            cm->refs++;
            return cm;
        }
        // Segundo uso del mismo recorte fuera de la caja previa: expandir a
        // la caja completa visible del recorte si cabe en CLIP_TILE_MAX_PX.
        expandir = 1;
    }
    int mx0 = tx0, my0 = ty0, mw = tx1 - tx0, mh = ty1 - ty0;
    if (expandir) {
        Rect cr = rect_pixeles(rect_interseca(
            rect_trasladar(recorte_operacion(d, (Estado *)e, clip), -d->origen.x, -d->origen.y),
            rect_lienzo(d->destino)));
        if (!rect_vacio_p(cr)) {
            int cx0 = (int)floor(cr.x0), cy0 = (int)floor(cr.y0);
            int cx1 = (int)ceil(cr.x1), cy1 = (int)ceil(cr.y1);
            if (cx0 < 0) cx0 = 0;
            if (cy0 < 0) cy0 = 0;
            if (cx1 > lw) cx1 = lw;
            if (cy1 > lh) cy1 = lh;
            if (cx0 < cx1 && cy0 < cy1 &&
                (int64_t)(cx1 - cx0) * (int64_t)(cy1 - cy0) <= CLIP_TILE_MAX_PX) {
                mx0 = cx0;
                my0 = cy0;
                mw = cx1 - cx0;
                mh = cy1 - cy0;
            }
        }
    }
    ClipMascara *cm = clip_mascara_construir(d, clip, m_dev, mx0, my0, mw, mh, 1, expandir);
    if (cm && cm->vacio) {
        *out_vacio = 1;
        clip_mascara_unref(cm);
        return NULL;
    }
    return cm;
}

static const GrupoTrans *grupo_destino_c(const DispositivoAnacleto *d) {
    if (!d) return NULL;
    for (size_t i = d->n_grupos; i > 0; i--) {
        const GrupoTrans *g = &d->grupos[i - 1];
        if (g->lienzo == d->destino) return g;
        if (g->lienzo != NULL) return NULL;
    }
    return NULL;
}

static GrupoTrans *grupo_destino(DispositivoAnacleto *d) {
    return (GrupoTrans *)grupo_destino_c(d);
}

static int ko_activo(const DispositivoAnacleto *d) {
    const GrupoTrans *gd = grupo_destino_c(d);
    return gd && gd->knockout && d->destino && lienzo_formato(d->destino) == LIENZO_U8;
}

static int rastreo_activo(const DispositivoAnacleto *d) {
    const GrupoTrans *gd = grupo_destino_c(d);
    return gd && !gd->knockout && gd->alfa_g != NULL && d->destino &&
           lienzo_formato(d->destino) == LIENZO_U8;
}

static inline unsigned rastreo_div255(unsigned x) {
    return (x + 127u) / 255u;
}

static void rastreo_acumular(GrupoTrans *gd, const LienzoTrans *src,
                             const uint8_t *forma_src, int forma_stride,
                             int px, int py, float op, const MascaraSuave *ms) {
    if (!gd || !gd->alfa_g || !src || !src->datos) return;
    int gw = gd->b0_w, gh = gd->b0_h;
    int x0 = px < 0 ? 0 : px;
    int y0 = py < 0 ? 0 : py;
    int x1 = px + src->ancho > gw ? gw : px + src->ancho;
    int y1 = py + src->alto > gh ? gh : py + src->alto;
    if (x0 >= x1 || y0 >= y1) return;
    if (!(op >= 0.0f)) op = 0.0f;
    if (op > 1.0f) op = 1.0f;
    unsigned op255 = (unsigned)(op * 255.0f + 0.5f);
    for (int fy = y0; fy < y1; fy++) {
        int sy = fy - py;
        const uint8_t *sr = src->datos + (ptrdiff_t)sy * src->zancada;
        const uint8_t *fr = (forma_src && gd->forma_g)
                                ? forma_src + (ptrdiff_t)sy * (ptrdiff_t)forma_stride
                                : NULL;
        const uint8_t *mr = (ms && ms->datos && sy >= 0 && sy < ms->alto)
                                ? ms->datos + (ptrdiff_t)sy * ms->zancada
                                : NULL;
        uint8_t *ar = gd->alfa_g + (size_t)fy * (size_t)gw;
        uint8_t *fgr = gd->forma_g ? gd->forma_g + (size_t)fy * (size_t)gw : NULL;
        for (int fx = x0; fx < x1; fx++) {
            int sx = fx - px;
            unsigned mv = (mr && sx >= 0 && sx < ms->ancho) ? (unsigned)mr[sx] : 255u;
            if (mv == 0u) continue;
            unsigned sa = sr[(size_t)sx * 4u + 3u];
            if (fgr) {
                unsigned sf = fr ? (unsigned)fr[sx] : sa;
                if (mv < 255u) sf = rastreo_div255(sf * mv);
                if (sf > 0u) {
                    unsigned u = fgr[fx];
                    fgr[fx] = (uint8_t)(u + sf - rastreo_div255(u * sf));
                }
            }
            if (sa > 0u && op255 > 0u) {
                unsigned ae = op255 < 255u ? rastreo_div255(sa * op255) : sa;
                if (mv < 255u) ae = rastreo_div255(ae * mv);
                if (ae > 0u) {
                    unsigned u = ar[fx];
                    ar[fx] = (uint8_t)(u + ae - rastreo_div255(u * ae));
                }
            }
        }
    }
}

typedef void (*OpDibujoFn)(DispositivoAnacleto *d, void *ctx);

static void operar_con_mascara_o_ko_forma(DispositivoAnacleto *d, Estado *e,
                                          const Clip *clip, Rect area,
                                          int usar_clip_mask, int usar_ko,
                                          float elem_op,
                                          const RutaContenido *forma_ruta,
                                          int forma_regla,
                                          OpDibujoFn fn, void *ctx) {
    (void)e;
    if (!d || !d->destino || rect_vacio_p(area)) return;
    if (lienzo_formato(d->destino) != LIENZO_U8) {
        fn(d, ctx);
        return;
    }
    Rect dst_area = rect_pixeles(rect_interseca(
        rect_trasladar(area, -d->origen.x, -d->origen.y), rect_lienzo(d->destino)));
    if (rect_vacio_p(dst_area)) return;
    int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
    int ax0 = (int)floor(dst_area.x0), ay0 = (int)floor(dst_area.y0);
    int ax1 = (int)ceil(dst_area.x1), ay1 = (int)ceil(dst_area.y1);
    if (ax0 < 0) ax0 = 0;
    if (ay0 < 0) ay0 = 0;
    if (ax1 > lw) ax1 = lw;
    if (ay1 > lh) ay1 = lh;
    if (ax0 >= ax1 || ay0 >= ay1) return;

    int tw_max = ax1 - ax0;
    if (tw_max > CLIP_TILE_MAX_PX) tw_max = CLIP_TILE_MAX_PX;
    int th_max = (int)(CLIP_TILE_MAX_PX / (int64_t)tw_max);
    if (th_max < 1) th_max = 1;

    Lienzo *dest_ant = d->destino;
    Punto orig_ant = d->origen;
    Rect sucio_ant = d->sucio;
    Pintor *pincel_ant = d->pincel;
    Lienzo *pl_ant = d->pincel_lienzo;
    Rect clip_ant = estado_actual(d)->clip;
    Matriz ctm_ant = estado_actual(d)->ctm;
    const GrupoTrans *gd_ini = grupo_destino_c(d);
    int rastrear = (!usar_ko && gd_ini && gd_ini->alfa_g != NULL);
    Lienzo *fondo_ko = (usar_ko && gd_ini && !gd_ini->aislado) ? gd_ini->fondo_ko : NULL;
    LienzoTrans dst_t, b0_t;
    if (!lienzo_trans_de(dest_ant, &dst_t)) return;
    const LienzoTrans *b0_ptr = (fondo_ko && lienzo_trans_de(fondo_ko, &b0_t)) ? &b0_t : NULL;

    int toco = 0;
    for (int ty = ay0; ty < ay1; ty += th_max) {
        int th = ay1 - ty < th_max ? ay1 - ty : th_max;
        for (int tx = ax0; tx < ax1; tx += tw_max) {
            int tw = ax1 - tx < tw_max ? ax1 - tx : tw_max;
            Rect tile = {(double)tx, (double)ty, (double)(tx + tw), (double)(ty + th)};
            ClipMascara *cm = NULL;
            if (usar_clip_mask) {
                int vacio = 0;
                cm = clip_mascara_obtener(d, estado_actual(d), clip, tile, &vacio);
                if (vacio) continue;
                if (!cm) continue;
            }
            Pintor *pincel_tmp = NULL;
            Lienzo *tmp = lienzo_tomar(d, tw, th, &pincel_tmp);
            if (!tmp) {
                clip_mascara_unref(cm);
                continue;
            }
            Punto orig_tmp = {orig_ant.x + (double)tx, orig_ant.y + (double)ty};
            d->destino = tmp;
            d->origen = orig_tmp;
            d->sucio = rect_vacio();
            d->pincel = pincel_tmp;
            d->pincel_lienzo = pincel_tmp ? tmp : NULL;
            estado_actual(d)->clip = rect_trasladar((Rect){0, 0, (double)tw, (double)th},
                                                    orig_tmp.x, orig_tmp.y);
            fn(d, ctx);
            circ_flush(d);
            Rect sucio_tmp = d->sucio;
            if (d->pincel_lienzo == tmp) pincel_tmp = d->pincel;
            else if (d->pincel) pintor_libre(d->pincel);
            d->destino = dest_ant;
            d->origen = orig_ant;
            d->sucio = sucio_ant;
            d->pincel = pincel_ant;
            d->pincel_lienzo = pl_ant;
            estado_actual(d)->clip = clip_ant;

            // Re-obtener grupo destino: fn() pudo haber realojado d->grupos.
            GrupoTrans *gd = grupo_destino(d);
            LienzoTrans src_t;
            if (lienzo_trans_de(tmp, &src_t)) {
                src_t.ancho = tw;
                src_t.alto = th;
                MascaraSuave ms = {0, 0, 0, NULL};
                const MascaraSuave *ms_ptr = NULL;
                if (cm && cm->alfa) {
                    ms.ancho = tw;
                    ms.alto = th;
                    ms.zancada = (ptrdiff_t)cm->w;
                    ms.datos = cm->alfa + (ptrdiff_t)(ty - cm->y0) * (ptrdiff_t)cm->w +
                               (ptrdiff_t)(tx - cm->x0);
                    ms_ptr = &ms;
                }
                if (usar_ko) {
                    uint8_t *forma_buf = NULL;
                    MascaraSuave fm = {0, 0, 0, NULL};
                    const MascaraSuave *fm_ptr = NULL;
                    if (forma_ruta) {
                        if (camino_es_rect_alineado(forma_ruta, ctm_ant)) {
                            forma_buf = a_malloc((size_t)tw * (size_t)th);
                            if (forma_buf) {
                                memset(forma_buf, 255, (size_t)tw * (size_t)th);
                                fm.ancho = tw;
                                fm.alto = th;
                                fm.zancada = (ptrdiff_t)tw;
                                fm.datos = forma_buf;
                                fm_ptr = &fm;
                            }
                        } else {
                            Lienzo *fl = lienzo_nuevo(tw, th);
                            Pintor *fp = fl ? pintor_nuevo(fl) : NULL;
                            forma_buf = a_malloc((size_t)tw * (size_t)th);
                            if (fl && fp && forma_buf) {
                                Ruta *fr = ruta_raster_de(forma_ruta);
                                if (fr) {
                                    pintor_matriz(fp, matriz_mul(ctm_ant,
                                                                 traslacion(-orig_tmp.x, -orig_tmp.y)));
                                    pintor_color_relleno(fp, (Color){1, 1, 1, 1});
                                    pintor_rellenar(fp, fr,
                                                    forma_regla ? REGLA_PAR_IMPAR : REGLA_NO_NULA);
                                    ruta_libre(fr);
                                    const uint8_t *fd = lienzo_datos_const(fl);
                                    int fpaso = lienzo_paso(fl);
                                    for (int fy = 0; fy < th; fy++) {
                                        const uint8_t *frow = fd + (size_t)fy * (size_t)fpaso;
                                        uint8_t *drow = forma_buf + (size_t)fy * (size_t)tw;
                                        for (int fx = 0; fx < tw; fx++) drow[fx] = frow[fx * 4 + 3];
                                    }
                                    fm.ancho = tw;
                                    fm.alto = th;
                                    fm.zancada = (ptrdiff_t)tw;
                                    fm.datos = forma_buf;
                                    fm_ptr = &fm;
                                } else {
                                    free(forma_buf);
                                    forma_buf = NULL;
                                }
                            } else {
                                free(forma_buf);
                                forma_buf = NULL;
                            }
                            pintor_libre(fp);
                            lienzo_libre(fl);
                        }
                    }
                    trans_knockout_mezcla(&dst_t, b0_ptr, &src_t, fm_ptr, tx, ty,
                                          TRANS_NORMAL, elem_op, ms_ptr);
                    // Rastrear alfa_g/forma_g del grupo knockout (ISO 32000-1 §11.4.6)
                    // para que al cerrarse dentro de un grupo no aislado transmita su alfa.
                    if (gd && gd->alfa_g) {
                        int gw = gd->ko_w > 0 ? gd->ko_w : gd->b0_w;
                        int gh = gd->ko_h > 0 ? gd->ko_h : gd->b0_h;
                        float op_c = elem_op < 0.0f ? 0.0f : (elem_op > 1.0f ? 1.0f : elem_op);
                        for (int fy = 0; fy < th; fy++) {
                            int dy = ty + fy;
                            if (dy < 0 || dy >= gh) continue;
                            const uint8_t *sr = src_t.datos + (ptrdiff_t)fy * src_t.zancada;
                            const uint8_t *fr = fm_ptr ? fm_ptr->datos + (ptrdiff_t)fy * fm_ptr->zancada
                                                       : NULL;
                            const uint8_t *mr = (ms_ptr && fy < ms_ptr->alto)
                                                    ? ms_ptr->datos + (ptrdiff_t)fy * ms_ptr->zancada
                                                    : NULL;
                            uint8_t *ar = gd->alfa_g + (size_t)dy * (size_t)gw;
                            uint8_t *fgr = gd->forma_g ? gd->forma_g + (size_t)dy * (size_t)gw : NULL;
                            for (int fx = 0; fx < tw; fx++) {
                                int dx = tx + fx;
                                if (dx < 0 || dx >= gw) continue;
                                unsigned sa = sr[(size_t)fx * 4u + 3u];
                                unsigned fb = fr ? (unsigned)fr[fx] : sa;
                                if (mr && fx < ms_ptr->ancho) fb = rastreo_div255(fb * (unsigned)mr[fx]);
                                if (fb == 0u) continue;
                                float q_px = op_c;
                                if (fr) {
                                    if (fr[fx] > 0u) {
                                        float r_sf = (float)sa / (float)fr[fx];
                                        if (r_sf > 1.0f) r_sf = 1.0f;
                                        q_px = op_c * r_sf;
                                    } else {
                                        q_px = 0.0f;
                                    }
                                }
                                float f = (float)fb * (1.0f / 255.0f);
                                float ag_old = (float)ar[dx] * (1.0f / 255.0f);
                                float ag_new = (1.0f - f) * ag_old + f * q_px;
                                ar[dx] = (uint8_t)(ag_new * 255.0f + 0.5f);
                                if (fgr) {
                                    unsigned u = fgr[dx];
                                    fgr[dx] = (uint8_t)(u + fb - rastreo_div255(u * fb));
                                }
                            }
                        }
                    }
                    free(forma_buf);
                    toco = 1;
                } else if (!rect_vacio_p(sucio_tmp)) {
                    EntrePaso paso;
                    memset(&paso, 0, sizeof paso);
                    paso.lienzo = src_t;
                    paso.modo = TRANS_NORMAL;
                    paso.alfa = rastrear ? elem_op : 1.0f;
                    paso.mascara = ms_ptr;
                    paso.aislado = 1;
                    trans_componer(&dst_t, &paso, tx, ty);
                    if (rastrear && gd && gd->alfa_g)
                        rastreo_acumular(gd, &src_t, NULL, 0, tx, ty, elem_op, ms_ptr);
                    toco = 1;
                }
            }
            clip_mascara_unref(cm);
            lienzo_devolver(d, tmp, sucio_tmp, pincel_tmp);
        }
    }
    if (toco) marcar_sucio(d, area);
}

static void operar_con_mascara_o_ko(DispositivoAnacleto *d, Estado *e,
                                    const Clip *clip, Rect area,
                                    int usar_clip_mask, int usar_ko,
                                    float elem_op, OpDibujoFn fn, void *ctx) {
    operar_con_mascara_o_ko_forma(d, e, clip, area, usar_clip_mask, usar_ko,
                                  elem_op, NULL, 0, fn, ctx);
}

static void guion_flush(DispositivoAnacleto *d) {
    if (!d || !d->guion_activo) return;
    int w = d->guion_w, h = d->guion_h;
    Lienzo *l = d->guion_destino;
    ClipMascara *cm = d->guion_clip_mask;
    if (d->guion_acc && w > 0 && h > 0 &&
        d->guion_y0 >= 0 && d->guion_y1 < h && d->guion_y0 <= d->guion_y1) {
        int puede_pintar = (l && lienzo_formato(l) == LIENZO_U8 &&
                            lienzo_ancho(l) == w && lienzo_alto(l) == h);
        if (puede_pintar) {
            float sr = d->guion_color.r * 255.0f;
            float sg = d->guion_color.g * 255.0f;
            float sb = d->guion_color.b * 255.0f;
            uint8_t *base = lienzo_datos(l);
            int paso = lienzo_paso(l);
            for (int y = d->guion_y0; y <= d->guion_y1; y++) {
                float *acc_row = d->guion_acc + (size_t)y * (size_t)w;
                uint8_t *dst_row = base + (size_t)y * (size_t)paso;
                const uint8_t *m_row = NULL;
                if (cm && cm->alfa && y >= cm->y0 && y < cm->y0 + cm->h)
                    m_row = cm->alfa + (size_t)(y - cm->y0) * (size_t)cm->w;
                for (int x = 0; x < w; x++) {
                    float a = acc_row[x];
                    if (a > 0.0f) {
                        if (a > 1.0f) a = 1.0f;
                        if (cm && cm->alfa) {
                            if (!m_row || x < cm->x0 || x >= cm->x0 + cm->w) continue;
                            uint8_t mv = m_row[x - cm->x0];
                            if (!mv) continue;
                            if (mv < 255u) a *= (float)mv * (1.0f / 255.0f);
                        }
                        uint8_t *px = dst_row + (size_t)x * 4u;
                        if (a >= 0.999f) {
                            px[0] = (uint8_t)(sr + 0.5f);
                            px[1] = (uint8_t)(sg + 0.5f);
                            px[2] = (uint8_t)(sb + 0.5f);
                            px[3] = 255u;
                        } else {
                            float ic = 1.0f - a;
                            float ro = a * sr + ic * (float)px[0] + 0.5f;
                            float go = a * sg + ic * (float)px[1] + 0.5f;
                            float bo = a * sb + ic * (float)px[2] + 0.5f;
                            float ao = a * 255.0f + ic * (float)px[3] + 0.5f;
                            px[0] = (uint8_t)(ro > 255.0f ? 255.0f : ro);
                            px[1] = (uint8_t)(go > 255.0f ? 255.0f : go);
                            px[2] = (uint8_t)(bo > 255.0f ? 255.0f : bo);
                            px[3] = (uint8_t)(ao > 255.0f ? 255.0f : ao);
                        }
                    }
                }
                memset(acc_row, 0, (size_t)w * sizeof(float));
            }
        } else {
            for (int y = d->guion_y0; y <= d->guion_y1; y++)
                memset(d->guion_acc + (size_t)y * (size_t)w, 0, (size_t)w * sizeof(float));
        }
    }
    clip_mascara_unref(d->guion_clip_mask);
    d->guion_clip_mask = NULL;
    d->guion_activo = 0;
    d->guion_destino = NULL;
    d->guion_y0 = 0;
    d->guion_y1 = -1;
}

static inline Punto punto_lienzo(Matriz ml, Punto p);
static int clip_anteriores_rect_alineado(const Clip *clip, Matriz m);

typedef struct {
    double ymin, ymax, x_lo, dx_dy;
    int dir;
} PolyEdge;

static inline int curva_es_recta(Punto prev, Punto c0, Punto c1, Punto p2) {
    // Una Bézier cúbica con ambos puntos de control sobre el segmento
    // prev -> p2 (como las degeneradas c/v/y) es geométricamente una recta.
    double dx = p2.x - prev.x, dy = p2.y - prev.y;
    double l2 = dx * dx + dy * dy;
    if (l2 <= 1e-18) {
        return fabs(c0.x - prev.x) <= 1e-4 && fabs(c0.y - prev.y) <= 1e-4 &&
               fabs(c1.x - prev.x) <= 1e-4 && fabs(c1.y - prev.y) <= 1e-4;
    }
    double tol2 = 1e-6 * l2;
    if (tol2 < 1e-8) tol2 = 1e-8;
    double t0 = ((c0.x - prev.x) * dx + (c0.y - prev.y) * dy) / l2;
    double t1 = ((c1.x - prev.x) * dx + (c1.y - prev.y) * dy) / l2;
    if (t0 < -1e-4 || t0 > 1.0 + 1e-4 || t1 < -1e-4 || t1 > 1.0 + 1e-4) return 0;
    double e0x = c0.x - (prev.x + t0 * dx), e0y = c0.y - (prev.y + t0 * dy);
    double e1x = c1.x - (prev.x + t1 * dx), e1y = c1.y - (prev.y + t1 * dy);
    return (e0x * e0x + e0y * e0y <= tol2) && (e1x * e1x + e1y * e1y <= tol2);
}

static int ruta_a_poligono(const RutaContenido *r, Matriz ml, Punto out[POLY_MAX_VERT]) {
    if (!r || !r->seg || r->n < 3 || r->n > POLY_MAX_VERT + 1) return 0;
    if (r->seg[0].tipo != SEG_MOVER) return 0;
    int nv = 0;
    out[nv++] = punto_lienzo(ml, r->seg[0].p0);
    if (!isfinite(out[0].x) || !isfinite(out[0].y)) return 0;
    Punto prev_u = r->seg[0].p0;
    for (size_t i = 1; i < r->n; i++) {
        const Segmento *s = &r->seg[i];
        if (s->tipo == SEG_LINEA) {
            Punto p = punto_lienzo(ml, s->p0);
            if (!isfinite(p.x) || !isfinite(p.y)) return 0;
            prev_u = s->p0;
            if (p.x == out[nv - 1].x && p.y == out[nv - 1].y) continue;
            if (nv >= POLY_MAX_VERT) return 0;
            out[nv++] = p;
        } else if (s->tipo == SEG_CURVA) {
            if (!curva_es_recta(prev_u, s->p0, s->p1, s->p2)) return 0;
            Punto p = punto_lienzo(ml, s->p2);
            if (!isfinite(p.x) || !isfinite(p.y)) return 0;
            prev_u = s->p2;
            if (p.x == out[nv - 1].x && p.y == out[nv - 1].y) continue;
            if (nv >= POLY_MAX_VERT) return 0;
            out[nv++] = p;
        } else if (s->tipo == SEG_CERRAR) {
            if (i + 1 != r->n) return 0;  // solo un subcamino
        } else {
            return 0;  // varios subcaminos
        }
    }
    if (nv >= 2 && out[nv - 1].x == out[0].x && out[nv - 1].y == out[0].y) nv--;
    return nv >= 3 ? nv : 0;
}

static int poly_asegurar_buffers(DispositivoAnacleto *d, int lw, int lh, int con_poly) {
    size_t need_lr = (size_t)lh * 4u;
    size_t need_px = (size_t)lw * (size_t)lh;
    if (need_lr > (size_t)INT_MAX || need_lr > SIZE_MAX / sizeof(float) ||
        need_px > SIZE_MAX / (4u * sizeof(float)))
        return 0;
    size_t need_acc = need_px * 4u;
    if ((size_t)d->circ_lr_cap < need_lr) {
        float *nl_p = a_realloc(d->circ_l, need_lr * sizeof(float));
        if (nl_p) d->circ_l = nl_p;
        float *nr_p = a_realloc(d->circ_r, need_lr * sizeof(float));
        if (nr_p) d->circ_r = nr_p;
        if (!nl_p || !nr_p) return 0;
        d->circ_lr_cap = (int)need_lr;
    }
    if (d->circ_acc_cap < need_acc) {
        float *na = a_calloc(need_acc, sizeof(float));
        if (!na) return 0;
        free(d->circ_acc);
        d->circ_acc = na;
        d->circ_acc_cap = need_acc;
    }
    if (con_poly) {
        if ((size_t)d->poly_lr_cap < need_lr) {
            if (need_lr > SIZE_MAX / (POLY_MAX_SPANS * sizeof(float))) return 0;
            uint8_t *nn = a_realloc(d->poly_n, need_lr);
            if (nn) d->poly_n = nn;
            float *nx0 = a_realloc(d->poly_x0, need_lr * POLY_MAX_SPANS * sizeof(float));
            if (nx0) d->poly_x0 = nx0;
            float *nx1 = a_realloc(d->poly_x1, need_lr * POLY_MAX_SPANS * sizeof(float));
            if (nx1) d->poly_x1 = nx1;
            if (!nn || !nx0 || !nx1) return 0;
            d->poly_lr_cap = (int)need_lr;
        }
        if ((size_t)d->poly_ws_cap < need_lr) {
            if (need_lr > SIZE_MAX / (POLY_MAX_CROSS * sizeof(float))) return 0;
            uint8_t *cn = a_realloc(d->poly_cn, need_lr);
            if (cn) d->poly_cn = cn;
            float *cx = a_realloc(d->poly_cx, need_lr * POLY_MAX_CROSS * sizeof(float));
            if (cx) d->poly_cx = cx;
            int8_t *cd = a_realloc(d->poly_cd, need_lr * POLY_MAX_CROSS);
            if (cd) d->poly_cd = cd;
            if (!cn || !cx || !cd) return 0;
            d->poly_ws_cap = (int)need_lr;
        }
    }
    return 1;
}

static void poly_promover_de_circ(DispositivoAnacleto *d) {
    int y0 = d->circ_y0, y1 = d->circ_y1;
    int s_lo = 0, s_hi = d->circ_h * 4;
    memset(d->poly_n + s_lo, 0, (size_t)(s_hi - s_lo));
    for (int y = y0; y <= y1; y++) {
        int base_idx = y * 4;
        for (int s = 0; s < 4; s++) {
            int si = base_idx + s;
            float wl = d->circ_l[si], wr = d->circ_r[si];
            if (wr > wl) {
                d->poly_n[si] = 1;
                d->poly_x0[(size_t)si * POLY_MAX_SPANS] = wl;
                d->poly_x1[(size_t)si * POLY_MAX_SPANS] = wr;
            }
        }
    }
    d->circ_es_poly = 1;
}

static int poly_cruces_a_tramos(float *cx, int8_t *cd, int cn, int regla,
                                float lw_f, float nx0[POLY_MAX_SPANS],
                                float nx1[POLY_MAX_SPANS]) {
    // Insertion sort by crossing x (cn <= POLY_MAX_CROSS = 32).
    for (int i = 1; i < cn; i++) {
        float vx = cx[i];
        int8_t vd = cd[i];
        int j = i - 1;
        while (j >= 0 && cx[j] > vx) {
            cx[j + 1] = cx[j];
            cd[j + 1] = cd[j];
            j--;
        }
        cx[j + 1] = vx;
        cd[j + 1] = vd;
    }
    int ns = 0;
    if (regla == REGLA_PAR) {
        for (int i = 0; i + 1 < cn && ns < POLY_MAX_SPANS; i += 2) {
            float a = cx[i] < 0.0f ? 0.0f : (cx[i] > lw_f ? lw_f : cx[i]);
            float b = cx[i + 1] < 0.0f ? 0.0f : (cx[i + 1] > lw_f ? lw_f : cx[i + 1]);
            if (b > a) {
                if (ns > 0 && a <= nx1[ns - 1]) {
                    if (b > nx1[ns - 1]) nx1[ns - 1] = b;
                } else {
                    nx0[ns] = a;
                    nx1[ns] = b;
                    ns++;
                }
            }
        }
    } else {
        int wind = 0;
        float ini = 0.0f;
        for (int i = 0; i < cn && ns < POLY_MAX_SPANS; i++) {
            int prev = wind;
            wind += cd[i];
            if (prev == 0 && wind != 0) {
                ini = cx[i];
            } else if (prev != 0 && wind == 0) {
                float a = ini < 0.0f ? 0.0f : (ini > lw_f ? lw_f : ini);
                float b = cx[i] < 0.0f ? 0.0f : (cx[i] > lw_f ? lw_f : cx[i]);
                if (b > a) {
                    if (ns > 0 && a <= nx1[ns - 1]) {
                        if (b > nx1[ns - 1]) nx1[ns - 1] = b;
                    } else {
                        nx0[ns] = a;
                        nx1[ns] = b;
                        ns++;
                    }
                }
            }
        }
    }
    return ns;
}

static void poly_intersecar_sublinea(float *acc_row, int lw,
                                     float *ox0, float *ox1, uint8_t *on_p,
                                     const float *nx0, const float *nx1, int nn,
                                     float sr, float sg, float sb) {
    int on = (int)*on_p;
    if (on == 0) return;
    if (nn == 0) {
        for (int i = 0; i < on; i++)
            if (ox1[i] > ox0[i]) circ_acumular_tramo(acc_row, lw, ox0[i], ox1[i], sr, sg, sb);
        *on_p = 0;
        return;
    }
    float out0[POLY_MAX_SPANS], out1[POLY_MAX_SPANS];
    int out_n = 0;
    int j = 0;
    for (int i = 0; i < on; i++) {
        float a = ox0[i], b = ox1[i];
        float cur = a;
        while (j < nn && nx1[j] <= cur) j++;
        while (j < nn && nx0[j] < b) {
            if (nx0[j] > cur) circ_acumular_tramo(acc_row, lw, cur, nx0[j], sr, sg, sb);
            float ia = nx0[j] > cur ? nx0[j] : cur;
            float ib = nx1[j] < b ? nx1[j] : b;
            if (ib > ia && out_n < POLY_MAX_SPANS) {
                out0[out_n] = ia;
                out1[out_n] = ib;
                out_n++;
            }
            cur = ib;
            if (nx1[j] <= b) j++;
            else break;
        }
        if (b > cur) circ_acumular_tramo(acc_row, lw, cur, b, sr, sg, sb);
    }
    *on_p = (uint8_t)out_n;
    for (int i = 0; i < out_n; i++) {
        ox0[i] = out0[i];
        ox1[i] = out1[i];
    }
}

static int poly_raster_cruces(DispositivoAnacleto *d, const Punto *pts, int nv,
                              int s_lo, int s_hi, int solo_activas) {
    if (s_lo > s_hi) return 1;
    memset(d->poly_cn + s_lo, 0, (size_t)(s_hi - s_lo + 1));
    PolyEdge edges[POLY_MAX_VERT];
    int ne = 0;
    for (int i = 0; i < nv; i++) {
        Punto p0 = pts[i], p1 = pts[i + 1 < nv ? i + 1 : 0];
        double dy = p1.y - p0.y;
        if (fabs(dy) < 1e-12) continue;
        PolyEdge e;
        if (dy > 0.0) {
            e.ymin = p0.y; e.ymax = p1.y; e.x_lo = p0.x;
            e.dx_dy = (p1.x - p0.x) / dy; e.dir = 1;
        } else {
            e.ymin = p1.y; e.ymax = p0.y; e.x_lo = p1.x;
            e.dx_dy = (p0.x - p1.x) / (-dy); e.dir = -1;
        }
        edges[ne++] = e;
    }
    double ys_min = (double)s_lo * 0.25 + 0.125;
    double ys_max = (double)s_hi * 0.25 + 0.125;
    for (int ei = 0; ei < ne; ei++) {
        const PolyEdge *e = &edges[ei];
        if (e->ymax <= ys_min || e->ymin > ys_max) continue;
        int se0 = (int)ceil((e->ymin - 0.125) * 4.0);
        int se1 = (int)floor((e->ymax - 0.125) * 4.0);
        if (se0 < s_lo) se0 = s_lo;
        if (se1 > s_hi) se1 = s_hi;
        while (se0 <= se1 && (double)se0 * 0.25 + 0.125 < e->ymin) se0++;
        while (se1 >= se0 && (double)se1 * 0.25 + 0.125 >= e->ymax) se1--;
        if (se0 > se1) continue;
        double x = e->x_lo + (((double)se0 * 0.25 + 0.125) - e->ymin) * e->dx_dy;
        double step = e->dx_dy * 0.25;
        for (int si = se0; si <= se1; si++, x += step) {
            if (solo_activas && d->poly_n[si] == 0) continue;
            uint8_t k = d->poly_cn[si];
            if (k >= POLY_MAX_CROSS) return 0;
            size_t off = (size_t)si * POLY_MAX_CROSS + (size_t)k;
            d->poly_cx[off] = (float)x;
            d->poly_cd[off] = (int8_t)e->dir;
            d->poly_cn[si] = (uint8_t)(k + 1);
        }
    }
    return 1;
}

static void punto_flush(DispositivoAnacleto *d) {
    if (!d || !d->punto_activo) return;
    int w = d->punto_w, h = d->punto_h;
    Lienzo *l = d->punto_destino;
    ClipMascara *cm = d->punto_clip_mask;
    if (d->punto_mask && w > 0 && h > 0 &&
        d->punto_y0 >= 0 && d->punto_y1 < h && d->punto_y0 <= d->punto_y1) {
        int puede_pintar = (l && lienzo_formato(l) == LIENZO_U8 &&
                            lienzo_ancho(l) == w && lienzo_alto(l) == h);
        if (puede_pintar) {
            uint32_t rgba = d->punto_rgba;
            float sr = (float)(rgba & 255u);
            float sg = (float)((rgba >> 8) & 255u);
            float sb = (float)((rgba >> 16) & 255u);
            uint8_t *base = lienzo_datos(l);
            int paso = lienzo_paso(l);
            for (int y = d->punto_y0; y <= d->punto_y1; y++) {
                uint16_t *row = d->punto_mask + (size_t)y * (size_t)w;
                uint8_t *dst_row = base + (size_t)y * (size_t)paso;
                const uint8_t *m_row = NULL;
                if (cm && cm->alfa && y >= cm->y0 && y < cm->y0 + cm->h)
                    m_row = cm->alfa + (size_t)(y - cm->y0) * (size_t)cm->w;
                for (int x = 0; x < w; x++) {
                    uint16_t m = row[x];
                    if (!m) continue;
                    row[x] = 0;
                    float ca = 1.0f;
                    if (cm && cm->alfa) {
                        if (!m_row || x < cm->x0 || x >= cm->x0 + cm->w) continue;
                        uint8_t ma = m_row[x - cm->x0];
                        if (!ma) continue;
                        ca = (float)ma * (1.0f / 255.0f);
                    }
                    uint8_t *px = dst_row + (size_t)x * 4u;
                    if (m == 0xFFFFu && ca >= 1.0f) {
                        memcpy(px, &rgba, 4);
                    } else {
                        float a = (float)__builtin_popcount((unsigned)m) * (1.0f / 16.0f) * ca;
                        float ic = 1.0f - a;
                        float ro = a * sr + ic * (float)px[0] + 0.5f;
                        float go = a * sg + ic * (float)px[1] + 0.5f;
                        float bo = a * sb + ic * (float)px[2] + 0.5f;
                        float ao = a * 255.0f + ic * (float)px[3] + 0.5f;
                        px[0] = (uint8_t)(ro > 255.0f ? 255.0f : ro);
                        px[1] = (uint8_t)(go > 255.0f ? 255.0f : go);
                        px[2] = (uint8_t)(bo > 255.0f ? 255.0f : bo);
                        px[3] = (uint8_t)(ao > 255.0f ? 255.0f : ao);
                    }
                }
            }
            if (d->destino == l)
                marcar_sucio(d, (Rect){d->punto_clip.x0, (double)d->punto_y0,
                                       d->punto_clip.x1, (double)(d->punto_y1 + 1)});
        } else {
            for (int y = d->punto_y0; y <= d->punto_y1; y++)
                memset(d->punto_mask + (size_t)y * (size_t)w, 0, (size_t)w * sizeof(uint16_t));
        }
    }
    clip_mascara_unref(d->punto_clip_mask);
    d->punto_clip_mask = NULL;
    d->punto_activo = 0;
    d->punto_destino = NULL;
    d->punto_y0 = 0;
    d->punto_y1 = -1;
}

static void trazar_simple_emitir(DispositivoAnacleto *d, const RutaContenido *r,
                                 Matriz ctm, Rect clip_box, Rect area,
                                 Color c, double grosor, int extremo);

static void trazo_rep_flush(DispositivoAnacleto *d) {
    if (!d || !d->trazo_rep_activo) return;
    d->trazo_rep_activo = 0;
    Lienzo *l = d->trazo_rep_destino;
    if (!l || l != d->destino) return;
    double alpha = 1.0 - d->trazo_rep_uno_menos_a;
    if (alpha < 0.0) alpha = 0.0;
    if (alpha > 1.0) alpha = 1.0;
    if (alpha <= 0.0) return;
    Color c = color_con_alfa(d->trazo_rep_color, alpha);
    Segmento segs[2] = {
        {SEG_MOVER, d->trazo_rep_p0, d->trazo_rep_p0, d->trazo_rep_p0},
        {SEG_LINEA, d->trazo_rep_p1, d->trazo_rep_p1, d->trazo_rep_p1},
    };
    Rect rbox = {
        fmin(d->trazo_rep_p0.x, d->trazo_rep_p1.x),
        fmin(d->trazo_rep_p0.y, d->trazo_rep_p1.y),
        fmax(d->trazo_rep_p0.x, d->trazo_rep_p1.x),
        fmax(d->trazo_rep_p0.y, d->trazo_rep_p1.y),
    };
    RutaContenido rc = {segs, 2, 2, rbox};
    trazar_simple_emitir(d, &rc, d->trazo_rep_ctm, d->trazo_rep_clip,
                         d->trazo_rep_area, c, d->trazo_rep_grosor,
                         d->trazo_rep_extremo);
}

static void im_sub_flush(DispositivoAnacleto *d) {
    if (!d || !d->im_sub_activo) return;
    d->im_sub_activo = 0;
    int w = d->im_sub_w, h = d->im_sub_h;
    Lienzo *l = d->im_sub_destino;
    if (d->im_sub_acc && w > 0 && h > 0 &&
        d->im_sub_y0 >= 0 && d->im_sub_y1 < h && d->im_sub_y0 <= d->im_sub_y1) {
        int puede_pintar = (l && lienzo_formato(l) == LIENZO_U8 &&
                            lienzo_ancho(l) == w && lienzo_alto(l) == h);
        if (puede_pintar) {
            uint8_t *base = lienzo_datos(l);
            int paso = lienzo_paso(l);
            for (int y = d->im_sub_y0; y <= d->im_sub_y1; y++) {
                float *ar = d->im_sub_acc + (size_t)y * (size_t)w * 4u;
                uint8_t *dr = base + (size_t)y * (size_t)paso;
                for (int x = 0; x < w; x++) {
                    float a = ar[(size_t)x * 4u + 3u];
                    if (a > 0.0f) {
                        float sr = ar[(size_t)x * 4u + 0u];
                        float sg = ar[(size_t)x * 4u + 1u];
                        float sb = ar[(size_t)x * 4u + 2u];
                        if (a >= 0.999f) {
                            float inv = 1.0f / a;
                            float ro = sr * inv + 0.5f;
                            float go = sg * inv + 0.5f;
                            float bo = sb * inv + 0.5f;
                            dr[(size_t)x * 4u + 0u] = (uint8_t)(ro > 255.0f ? 255.0f : ro);
                            dr[(size_t)x * 4u + 1u] = (uint8_t)(go > 255.0f ? 255.0f : go);
                            dr[(size_t)x * 4u + 2u] = (uint8_t)(bo > 255.0f ? 255.0f : bo);
                            dr[(size_t)x * 4u + 3u] = 255u;
                        } else {
                            float ic = 1.0f - a;
                            float ro = sr + ic * (float)dr[(size_t)x * 4u + 0u] + 0.5f;
                            float go = sg + ic * (float)dr[(size_t)x * 4u + 1u] + 0.5f;
                            float bo = sb + ic * (float)dr[(size_t)x * 4u + 2u] + 0.5f;
                            float ao = a * 255.0f + ic * (float)dr[(size_t)x * 4u + 3u] + 0.5f;
                            dr[(size_t)x * 4u + 0u] = (uint8_t)(ro > 255.0f ? 255.0f : ro);
                            dr[(size_t)x * 4u + 1u] = (uint8_t)(go > 255.0f ? 255.0f : go);
                            dr[(size_t)x * 4u + 2u] = (uint8_t)(bo > 255.0f ? 255.0f : bo);
                            dr[(size_t)x * 4u + 3u] = (uint8_t)(ao > 255.0f ? 255.0f : ao);
                        }
                    }
                }
                memset(ar, 0, (size_t)w * 4u * sizeof(float));
            }
        } else {
            for (int y = d->im_sub_y0; y <= d->im_sub_y1; y++)
                memset(d->im_sub_acc + (size_t)y * (size_t)w * 4u, 0,
                       (size_t)w * 4u * sizeof(float));
        }
    }
    d->im_sub_destino = NULL;
    d->im_sub_y0 = 0;
    d->im_sub_y1 = -1;
    d->im_sub_cov_y0 = 0.0;
    d->im_sub_cov_y1 = -1.0;
}

static void glifo_sub_flush(DispositivoAnacleto *d) {
    if (!d || !d->glifo_sub_activo) return;
    d->glifo_sub_activo = 0;
    int w = d->glifo_sub_w, h = d->glifo_sub_h;
    int x0 = d->glifo_sub_x0, y0 = d->glifo_sub_y0;
    int x1 = d->glifo_sub_x1, y1 = d->glifo_sub_y1;
    Lienzo *l = d->glifo_sub_destino;
    if (d->glifo_sub_acc && w > 0 && h > 0 &&
        x0 >= 0 && y0 >= 0 && x1 < w && y1 < h && x0 <= x1 && y0 <= y1) {
        int puede_pintar = (l && lienzo_formato(l) == LIENZO_U8 &&
                            lienzo_ancho(l) == w && lienzo_alto(l) == h);
        size_t span = (size_t)(x1 - x0 + 1) * 4u * sizeof(float);
        if (puede_pintar) {
            uint8_t *base = lienzo_datos(l);
            int paso = lienzo_paso(l);
            for (int y = y0; y <= y1; y++) {
                float *ar = d->glifo_sub_acc + (size_t)y * (size_t)w * 4u;
                uint8_t *dr = base + (size_t)y * (size_t)paso;
                for (int x = x0; x <= x1; x++) {
                    float *acc = ar + (size_t)x * 4u;
                    float a = acc[3];
                    if (a > 0.0f) {
                        if (a > 1.0f) a = 1.0f;
                        float ic = 1.0f - a;
                        uint8_t *px = dr + (size_t)x * 4u;
                        float ro = acc[0] + ic * (float)px[0] + 0.5f;
                        float go = acc[1] + ic * (float)px[1] + 0.5f;
                        float bo = acc[2] + ic * (float)px[2] + 0.5f;
                        float ao = a * 255.0f + ic * (float)px[3] + 0.5f;
                        px[0] = (uint8_t)(ro < 0.0f ? 0.0f : (ro > 255.0f ? 255.0f : ro));
                        px[1] = (uint8_t)(go < 0.0f ? 0.0f : (go > 255.0f ? 255.0f : go));
                        px[2] = (uint8_t)(bo < 0.0f ? 0.0f : (bo > 255.0f ? 255.0f : bo));
                        px[3] = (uint8_t)(ao < 0.0f ? 0.0f : (ao > 255.0f ? 255.0f : ao));
                    }
                }
                memset(ar + (size_t)x0 * 4u, 0, span);
            }
        } else {
            for (int y = y0; y <= y1; y++)
                memset(d->glifo_sub_acc + (size_t)y * (size_t)w * 4u + (size_t)x0 * 4u,
                       0, span);
        }
    }
    d->glifo_sub_destino = NULL;
    d->glifo_sub_x0 = 0;
    d->glifo_sub_y0 = 0;
    d->glifo_sub_x1 = -1;
    d->glifo_sub_y1 = -1;
}

static void circ_flush(DispositivoAnacleto *d) {
    glifo_sub_flush(d);
    trazo_rep_flush(d);
    im_sub_flush(d);
    punto_flush(d);
    guion_flush(d);
    if (!d || !d->circ_activo) return;
    if (d->n_estado > 0) estado_actual(d)->toco_lienzo = 1;
    int w = d->circ_w;
    int h = d->circ_h;
    Lienzo *l = d->circ_destino;
    if (d->circ_acc && w > 0 && h > 0 &&
        d->circ_orig_y0 >= 0 && d->circ_orig_y1 < h &&
        d->circ_orig_y0 <= d->circ_orig_y1) {
        int puede_pintar = (l && lienzo_formato(l) == LIENZO_U8 &&
                            lienzo_ancho(l) == w && lienzo_alto(l) == h);
        if (puede_pintar && d->circ_y0 >= 0 && d->circ_y1 < h &&
            d->circ_y0 <= d->circ_y1) {
            uint32_t rgba = d->circ_color;
            float sr = (float)(rgba & 255u);
            float sg = (float)((rgba >> 8) & 255u);
            float sb = (float)((rgba >> 16) & 255u);
            if (d->circ_es_poly && d->poly_n && d->poly_x0 && d->poly_x1) {
                for (int y = d->circ_y0; y <= d->circ_y1; y++) {
                    float *acc_row = d->circ_acc + (size_t)y * (size_t)w * 4u;
                    int base_idx = y * 4;
                    for (int s = 0; s < 4; s++) {
                        int si = base_idx + s;
                        int sn = (int)d->poly_n[si];
                        if (sn == 0) continue;
                        const float *ox0 = d->poly_x0 + (size_t)si * POLY_MAX_SPANS;
                        const float *ox1 = d->poly_x1 + (size_t)si * POLY_MAX_SPANS;
                        for (int k = 0; k < sn; k++)
                            if (ox1[k] > ox0[k])
                                circ_acumular_tramo(acc_row, w, ox0[k], ox1[k], sr, sg, sb);
                        d->poly_n[si] = 0;
                    }
                }
            } else if (d->circ_l && d->circ_r) {
                for (int y = d->circ_y0; y <= d->circ_y1; y++) {
                    float *acc_row = d->circ_acc + (size_t)y * (size_t)w * 4u;
                    int base_idx = y * 4;
                    for (int s = 0; s < 4; s++) {
                        float wl = d->circ_l[base_idx + s];
                        float wr = d->circ_r[base_idx + s];
                        if (wr > wl) circ_acumular_tramo(acc_row, w, wl, wr, sr, sg, sb);
                    }
                }
            }
        }
        if (puede_pintar) {
            uint8_t *base = lienzo_datos(l);
            int paso = lienzo_paso(l);
            const ClipMascara *cm = d->circ_clip_mask;
            int fx0 = d->circ_x0;
            int fx1 = d->circ_x1;
            if (fx0 < 0) fx0 = 0;
            if (fx1 >= w) fx1 = w - 1;
            if (fx0 > fx1) {
                fx0 = 0;
                fx1 = -1;
            }
            for (int y = d->circ_orig_y0; y <= d->circ_orig_y1; y++) {
                float *acc_row = d->circ_acc + (size_t)y * (size_t)w * 4u;
                uint8_t *dst_row = base + (size_t)y * (size_t)paso;
                const uint8_t *m_row = (cm && cm->alfa && y >= cm->y0 && y < cm->y0 + cm->h)
                                           ? cm->alfa + (size_t)(y - cm->y0) * (size_t)cm->w
                                           : NULL;
                for (int x = fx0; x <= fx1; x++) {
                    float *acc = acc_row + (size_t)x * 4u;
                    float a = acc[3];
                    if (a > 0.0f) {
                        if (a > 255.0f) a = 255.0f;
                        float r = acc[0] < 0.0f ? 0.0f : (acc[0] > 255.0f ? 255.0f : acc[0]);
                        float g = acc[1] < 0.0f ? 0.0f : (acc[1] > 255.0f ? 255.0f : acc[1]);
                        float b = acc[2] < 0.0f ? 0.0f : (acc[2] > 255.0f ? 255.0f : acc[2]);
                        if (cm && cm->alfa) {
                            if (!m_row || x < cm->x0 || x >= cm->x0 + cm->w) continue;
                            uint8_t mv = m_row[x - cm->x0];
                            if (!mv) continue;
                            if (mv < 255u) {
                                float ma = (float)mv * (1.0f / 255.0f);
                                r *= ma;
                                g *= ma;
                                b *= ma;
                                a *= ma;
                            }
                        }
                        uint8_t *px = dst_row + (size_t)x * 4u;
                        if (a >= 254.5f) {
                            px[0] = (uint8_t)(r + 0.5f);
                            px[1] = (uint8_t)(g + 0.5f);
                            px[2] = (uint8_t)(b + 0.5f);
                            px[3] = 255u;
                        } else {
                            float ic = 1.0f - a * (1.0f / 255.0f);
                            float ro = r + ic * (float)px[0] + 0.5f;
                            float go = g + ic * (float)px[1] + 0.5f;
                            float bo = b + ic * (float)px[2] + 0.5f;
                            float ao = a + ic * (float)px[3] + 0.5f;
                            px[0] = (uint8_t)(ro > 255.0f ? 255.0f : ro);
                            px[1] = (uint8_t)(go > 255.0f ? 255.0f : go);
                            px[2] = (uint8_t)(bo > 255.0f ? 255.0f : bo);
                            px[3] = (uint8_t)(ao > 255.0f ? 255.0f : ao);
                        }
                    }
                }
                if (fx0 <= fx1)
                    memset(acc_row + (size_t)fx0 * 4u, 0,
                           (size_t)(fx1 - fx0 + 1) * 4u * sizeof(float));
            }
        } else {
            int fx0 = d->circ_x0;
            int fx1 = d->circ_x1;
            if (fx0 < 0) fx0 = 0;
            if (fx1 >= w) fx1 = w - 1;
            if (fx0 <= fx1) {
                for (int y = d->circ_orig_y0; y <= d->circ_orig_y1; y++) {
                    float *acc_row = d->circ_acc + (size_t)y * (size_t)w * 4u;
                    memset(acc_row + (size_t)fx0 * 4u, 0,
                           (size_t)(fx1 - fx0 + 1) * 4u * sizeof(float));
                }
            }
        }
    }
    clip_mascara_unref(d->circ_clip_mask);
    d->circ_clip_mask = NULL;
    d->circ_activo = 0;
    d->circ_es_poly = 0;
    d->circ_destino = NULL;
    d->circ_n_clips = 0;
    d->circ_orig_y0 = 0;
    d->circ_orig_y1 = -1;
    d->circ_x0 = 0;
    d->circ_x1 = -1;
    d->circ_y0 = 0;
    d->circ_y1 = -1;
    d->circ_prev_valido = 0;
    d->circ_prev_n_clips = 0;
    d->circ_prev_destino = NULL;
}

// ------------------------------------------------------------------ relleno subpíxel

// Aplica ml a un punto: sin giro ni sesgo (transformación diagonal) basta un
// producto por eje y la traslación.
static inline Punto punto_lienzo(Matriz ml, Punto p) {
    if (ml.b == 0.0 && ml.c == 0.0)
        return (Punto){p.x * ml.a + ml.e, p.y * ml.d + ml.f};
    return matriz_aplica(ml, p);
}

// Un `re` con lados alineados con los ejes y ejes subpíxel: la cobertura de
// cada píxel es exactamente su solape con el rectángulo, sin las 16 muestras.
// Devuelve 1 si lo pintó (o si no había nada que pintar) y 0 si la ruta no
// tiene esa forma (entonces manda el camino general).
static int rellenar_rect_subpixel(DispositivoAnacleto *d, const RutaContenido *r, Color c,
                                 Rect area, Matriz ml) {
    if (r->n != 5 || r->seg[0].tipo != SEG_MOVER || r->seg[1].tipo != SEG_LINEA ||
        r->seg[2].tipo != SEG_LINEA || r->seg[3].tipo != SEG_LINEA ||
        r->seg[4].tipo != SEG_CERRAR)
        return 0;
    if (ml.b != 0.0 || ml.c != 0.0) return 0;
    Punto p0 = r->seg[0].p0, p1 = r->seg[1].p0, p2 = r->seg[2].p0, p3 = r->seg[3].p0;
    if (p0.y != p1.y || p1.x != p2.x || p2.y != p3.y || p3.x != p0.x) return 0;
    // punto_lienzo ya aplica la traslación del origen del destino: con dos
    // esquinas opuestas basta.
    Punto q0 = punto_lienzo(ml, p0), q2 = punto_lienzo(ml, p2);
    double lx0 = fmin(q0.x, q2.x), lx1 = fmax(q0.x, q2.x);
    double ly0 = fmin(q0.y, q2.y), ly1 = fmax(q0.y, q2.y);
    if (!isfinite(lx0) || !isfinite(lx1) || !isfinite(ly0) || !isfinite(ly1)) return 0;
    double a_abs = (lx1 - lx0) * (ly1 - ly0);
    if (!(a_abs > 1e-6)) return 1;
    int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
    Rect local = rect_trasladar(area, -d->origen.x, -d->origen.y);
    double bx0 = fmax(lx0, local.x0), bx1 = fmin(lx1, local.x1);
    double by0 = fmax(ly0, local.y0), by1 = fmin(ly1, local.y1);
    if (!(bx1 > bx0) || !(by1 > by0)) return 1;
    int ix0 = (int)floor(bx0), iy0 = (int)floor(by0);
    int ix1 = (int)floor(bx1 - 1e-9), iy1 = (int)floor(by1 - 1e-9);
    if (ix1 < ix0) ix1 = ix0;
    if (iy1 < iy0) iy1 = iy0;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 >= lw) ix1 = lw - 1;
    if (iy1 >= lh) iy1 = lh - 1;
    if (ix0 > ix1 || iy0 > iy1) return 1;
    float ca = c.a < 0.0f ? 0.0f : (c.a > 1.0f ? 1.0f : c.a);
    if (ca <= 0.0f) return 1;
    marcar_sucio(d, area);
    uint8_t *datos = lienzo_datos(d->destino);
    int paso = lienzo_paso(d->destino);
    float cr = c.r < 0.0f ? 0.0f : (c.r > 1.0f ? 1.0f : c.r);
    float cg = c.g < 0.0f ? 0.0f : (c.g > 1.0f ? 1.0f : c.g);
    float cb = c.b < 0.0f ? 0.0f : (c.b > 1.0f ? 1.0f : c.b);

    if (ix0 == ix1 && iy0 == iy1) {
        double cov = a_abs > 1.0 ? 1.0 : a_abs;
        float a = (float)(cov * (double)ca);
        uint8_t *px = datos + (size_t)iy0 * (size_t)paso + (size_t)ix0 * 4u;
        float ic = 1.0f - a;
        px[0] = (uint8_t)(a * cr * 255.0f + ic * px[0] + 0.5f);
        px[1] = (uint8_t)(a * cg * 255.0f + ic * px[1] + 0.5f);
        px[2] = (uint8_t)(a * cb * 255.0f + ic * px[2] + 0.5f);
        px[3] = (uint8_t)(a * 255.0f + ic * px[3] + 0.5f);
        return 1;
    }
    for (int y = iy0; y <= iy1; y++) {
        for (int x = ix0; x <= ix1; x++) {
            double ox = fmin(lx1, (double)x + 1.0) - fmax(lx0, (double)x);
            double oy = fmin(ly1, (double)y + 1.0) - fmax(ly0, (double)y);
            if (!(ox > 0.0) || !(oy > 0.0)) continue;
            double cov = ox * oy;
            if (cov > 1.0) cov = 1.0;
            float a = (float)(cov * (double)ca);
            uint8_t *px = datos + (size_t)y * (size_t)paso + (size_t)x * 4u;
            float ic = 1.0f - a;
            px[0] = (uint8_t)(a * cr * 255.0f + ic * px[0] + 0.5f);
            px[1] = (uint8_t)(a * cg * 255.0f + ic * px[1] + 0.5f);
            px[2] = (uint8_t)(a * cb * 255.0f + ic * px[2] + 0.5f);
            px[3] = (uint8_t)(a * 255.0f + ic * px[3] + 0.5f);
        }
    }
    return 1;
}

static int rellenar_pequeno(DispositivoAnacleto *d, Estado *e, const RutaContenido *r,
                            int regla, Color c, Rect area) {
    if (!d->destino || lienzo_formato(d->destino) != LIENZO_U8) return 0;
    if (!r || r->n < 3 || r->n > 32) return 0;
    double aw = area.x1 - area.x0, ah = area.y1 - area.y0;
    if (!(aw <= 1.5 && ah <= 1.5)) return 0;
    Matriz ml = matriz_lienzo(d, e);
    if (rellenar_rect_subpixel(d, r, c, area, ml)) return 1;
    Punto pts[33];
    int np = 0;
    for (size_t i = 0; i < r->n; i++) {
        uint8_t t = r->seg[i].tipo;
        if (t == SEG_CURVA) return 0;
        if (t == SEG_CERRAR) break;
        if (t == SEG_MOVER && i > 0) return 0;  // múltiples subcaminos -> ruta general
        pts[np++] = punto_lienzo(ml, r->seg[i].p0);
    }
    if (np < 3) return 0;
    // Área con signo (fórmula del cordón) en espacio del lienzo.
    double area2 = 0.0;
    for (int i = 0; i < np; i++) {
        Punto a = pts[i], b = pts[(i + 1) % np];
        area2 += a.x * b.y - b.x * a.y;
    }
    double a_abs = fabs(area2) * 0.5;
    if (!(a_abs > 1e-6)) return 1;
    Rect local = rect_trasladar(area, -d->origen.x, -d->origen.y);
    int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
    int ix0 = (int)floor(local.x0), iy0 = (int)floor(local.y0);
    int ix1 = (int)floor(local.x1 - 1e-9), iy1 = (int)floor(local.y1 - 1e-9);
    if (ix1 < ix0) ix1 = ix0;
    if (iy1 < iy0) iy1 = iy0;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 >= lw) ix1 = lw - 1;
    if (iy1 >= lh) iy1 = lh - 1;
    if (ix0 > ix1 || iy0 > iy1) return 1;
    marcar_sucio(d, area);
    uint8_t *datos = lienzo_datos(d->destino);
    int paso = lienzo_paso(d->destino);
    float cr = c.r < 0.0f ? 0.0f : (c.r > 1.0f ? 1.0f : c.r);
    float cg = c.g < 0.0f ? 0.0f : (c.g > 1.0f ? 1.0f : c.g);
    float cb = c.b < 0.0f ? 0.0f : (c.b > 1.0f ? 1.0f : c.b);
    float ca = c.a < 0.0f ? 0.0f : (c.a > 1.0f ? 1.0f : c.a);
    if (ca <= 0.0f) return 1;

    if (ix0 == ix1 && iy0 == iy1) {
        double cov = a_abs > 1.0 ? 1.0 : a_abs;
        float a = (float)(cov * (double)ca);
        uint8_t *px = datos + (size_t)iy0 * (size_t)paso + (size_t)ix0 * 4u;
        float ic = 1.0f - a;
        px[0] = (uint8_t)(a * cr * 255.0f + ic * px[0] + 0.5f);
        px[1] = (uint8_t)(a * cg * 255.0f + ic * px[1] + 0.5f);
        px[2] = (uint8_t)(a * cb * 255.0f + ic * px[2] + 0.5f);
        px[3] = (uint8_t)(a * 255.0f + ic * px[3] + 0.5f);
        return 1;
    }
    // Straddling dentro de 1 px: el área exacta del cordón repartida por la
    // intersección de la caja del camino con cada píxel ahorra las 16 muestras.
    if (aw <= 1.0 && ah <= 1.0 && (ix1 - ix0) <= 1 && (iy1 - iy0) <= 1) {
        double bx0 = pts[0].x - d->origen.x, bx1 = bx0;
        double by0 = pts[0].y - d->origen.y, by1 = by0;
        for (int i = 1; i < np; i++) {
            double vx = pts[i].x - d->origen.x, vy = pts[i].y - d->origen.y;
            if (vx < bx0) bx0 = vx;
            if (vx > bx1) bx1 = vx;
            if (vy < by0) by0 = vy;
            if (vy > by1) by1 = vy;
        }
        double bw = bx1 - bx0, bh = by1 - by0, barea = bw * bh;
        if (barea > 1e-9 && isfinite(barea)) {
            for (int y = iy0; y <= iy1; y++) {
                for (int x = ix0; x <= ix1; x++) {
                    double ox = fmin(bx1, (double)x + 1.0) - fmax(bx0, (double)x);
                    double oy = fmin(by1, (double)y + 1.0) - fmax(by0, (double)y);
                    if (ox <= 0.0 || oy <= 0.0) continue;
                    double cov = a_abs * ((ox * oy) / barea);
                    if (cov > 1.0) cov = 1.0;
                    float a = (float)(cov * (double)ca);
                    uint8_t *px = datos + (size_t)y * (size_t)paso + (size_t)x * 4u;
                    float ic = 1.0f - a;
                    px[0] = (uint8_t)(a * cr * 255.0f + ic * px[0] + 0.5f);
                    px[1] = (uint8_t)(a * cg * 255.0f + ic * px[1] + 0.5f);
                    px[2] = (uint8_t)(a * cb * 255.0f + ic * px[2] + 0.5f);
                    px[3] = (uint8_t)(a * 255.0f + ic * px[3] + 0.5f);
                }
            }
            return 1;
        }
    }
    // Straddling 2..4 pixels: muestreo exacto 4x4 por píxel.
    for (int y = iy0; y <= iy1; y++) {
        for (int x = ix0; x <= ix1; x++) {
            int hits = 0;
            for (int sy = 0; sy < 4; sy++) {
                double py = (double)y + ((double)sy + 0.5) * 0.25;
                for (int sx = 0; sx < 4; sx++) {
                    double px_s = (double)x + ((double)sx + 0.5) * 0.25;
                    int wind = 0;
                    for (int i = 0; i < np; i++) {
                        Punto p0 = pts[i], p1 = pts[(i + 1) % np];
                        if (p0.y <= py) {
                            if (p1.y > py &&
                                (p1.x - p0.x) * (py - p0.y) - (px_s - p0.x) * (p1.y - p0.y) > 0.0)
                                wind++;
                        } else if (p1.y <= py &&
                                   (p1.x - p0.x) * (py - p0.y) - (px_s - p0.x) * (p1.y - p0.y) < 0.0) {
                            wind--;
                        }
                    }
                    if (regla ? (wind & 1) : (wind != 0)) hits++;
                }
            }
            if (!hits) continue;
            float a = ((float)hits / 16.0f) * ca;
            uint8_t *px = datos + (size_t)y * (size_t)paso + (size_t)x * 4u;
            float ic = 1.0f - a;
            px[0] = (uint8_t)(a * cr * 255.0f + ic * px[0] + 0.5f);
            px[1] = (uint8_t)(a * cg * 255.0f + ic * px[1] + 0.5f);
            px[2] = (uint8_t)(a * cb * 255.0f + ic * px[2] + 0.5f);
            px[3] = (uint8_t)(a * 255.0f + ic * px[3] + 0.5f);
        }
    }
    return 1;
}

// La ruta es exactamente un rectángulo alineado con los ejes (en cualquier
// orden, sentido o esquina inicial): cubre tanto `re` como su expansión
// `m l l l [h]` generada por Pluma.
static int ruta_es_rectangulo(const RutaContenido *r) {
    if (!r || !r->seg) return 0;
    if (r->n != 4 && r->n != 5) return 0;
    if (!rect_finito(r->caja)) return 0;
    if (r->seg[0].tipo != SEG_MOVER || r->seg[1].tipo != SEG_LINEA ||
        r->seg[2].tipo != SEG_LINEA || r->seg[3].tipo != SEG_LINEA)
        return 0;
    if (r->n == 5 && r->seg[4].tipo != SEG_CERRAR) return 0;
    double x0 = r->caja.x0, y0 = r->caja.y0;
    double x1 = r->caja.x1, y1 = r->caja.y1;
    if (!(x1 > x0 && y1 > y0)) return 0;
    const Punto esq[4] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
    unsigned mask = 0;
    for (int i = 0; i < 4; i++) {
        Punto p = r->seg[i].p0;
        int hallado = -1;
        for (int k = 0; k < 4 && hallado < 0; k++) {
            if (fabs(p.x - esq[k].x) <= 1e-3 && fabs(p.y - esq[k].y) <= 1e-3)
                hallado = k;
        }
        if (hallado < 0) return 0;
        mask |= 1u << (unsigned)hallado;
    }
    return mask == 0xFu;
}

// Camino formado por miles de triángulos sueltos (como las agujas de ovillo):
// raster.c ya paraleliza tanto la construcción como las franjas, así que no
// conviene partirlo antes en bandas (evita hilos anidados y trabajo repetido).
static inline int es_camino_agujas(const RutaContenido *r) {
    return r && r->seg && r->n >= 49152 &&
           r->seg[0].tipo == SEG_MOVER && r->seg[1].tipo == SEG_LINEA &&
           r->seg[2].tipo == SEG_LINEA &&
           (r->seg[3].tipo == SEG_MOVER || r->seg[3].tipo == SEG_CERRAR);
}

typedef struct {
    const RutaContenido *r;
    int regla;
    Color color;
    double opacidad;
} OpRellenarCtx;

static void rellenar(void *base, const RutaContenido *r, int regla, Color color,
                     double opacidad, const Clip *clip);

static void op_rellenar_cb(DispositivoAnacleto *d, void *ctx) {
    const OpRellenarCtx *o = (const OpRellenarCtx *)ctx;
    rellenar(d, o->r, o->regla, o->color, o->opacidad, NULL);
}

static int punto_asegurar(DispositivoAnacleto *d, Estado *e, const Clip *clip,
                          int lw, int lh, uint32_t rgba, Rect cbox, int clip_rect) {
    if (d->circ_activo) {
        int pa = d->punto_activo;
        d->punto_activo = 0;
        circ_flush(d);
        d->punto_activo = pa;
    } else if (d->guion_activo) {
        guion_flush(d);
    }
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;

    int mismo_clip = 0;
    if (d->punto_activo && d->punto_destino == d->destino &&
        d->punto_rgba == rgba && d->punto_w == lw && d->punto_h == lh &&
        d->punto_clip.x0 == cbox.x0 && d->punto_clip.y0 == cbox.y0 &&
        d->punto_clip.x1 == cbox.x1 && d->punto_clip.y1 == cbox.y1) {
        if (clip_rect && !d->punto_clip_mask) {
            mismo_clip = 1;
        } else if (!clip_rect && d->punto_clip_mask &&
                   clip_mascara_coincide(d->punto_clip_mask, clip, matriz_lienzo(d, e))) {
            mismo_clip = 1;
        }
    }
    if (mismo_clip) return 1;

    punto_flush(d);
    ClipMascara *cm = NULL;
    if (!clip_rect) {
        int vacio = 0;
        cm = clip_mascara_obtener(d, e, clip, cbox, &vacio);
        if (vacio) return -1;
        if (!cm) return 0;
    }
    size_t need = (size_t)lw * (size_t)lh;
    if (d->punto_mask_cap < need) {
        uint16_t *nm = a_calloc(need, sizeof(uint16_t));
        if (!nm) {
            clip_mascara_unref(cm);
            return 0;
        }
        free(d->punto_mask);
        d->punto_mask = nm;
        d->punto_mask_cap = need;
    }
    d->punto_activo = 1;
    d->punto_destino = d->destino;
    d->punto_rgba = rgba;
    d->punto_clip = cbox;
    d->punto_clip_mask = cm;
    d->punto_w = lw;
    d->punto_h = lh;
    d->punto_y0 = lh;
    d->punto_y1 = -1;
    return 1;
}

static int rellenar_pequeno_punto(DispositivoAnacleto *d, Estado *e,
                                  const RutaContenido *r, Color c,
                                  const Clip *clip) {
    if (c.a < 0.999f || !r || !r->seg || r->n < 4 || r->n > 5) return 0;
    if (d->origen.x != 0.0 || d->origen.y != 0.0 ||
        lienzo_formato(d->destino) != LIENZO_U8)
        return 0;
    int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
    if (lw <= 0 || lh <= 0 || lw > 4096 || lh > 4096) return 0;
    if (r->seg[0].tipo != SEG_MOVER) return 0;
    Punto pts[4];
    int nv = 0;
    pts[nv++] = punto_lienzo(e->ctm, r->seg[0].p0);
    for (size_t i = 1; i < r->n; i++) {
        if (r->seg[i].tipo == SEG_LINEA) {
            if (nv >= 4) return 0;
            pts[nv++] = punto_lienzo(e->ctm, r->seg[i].p0);
        } else if (r->seg[i].tipo == SEG_CERRAR) {
            if (i + 1 != r->n) return 0;
        } else {
            return 0;
        }
    }
    if (nv != 4) return 0;
    double lx0 = pts[0].x, lx1 = pts[0].x, ly0 = pts[0].y, ly1 = pts[0].y;
    for (int i = 1; i < 4; i++) {
        if (!isfinite(pts[i].x) || !isfinite(pts[i].y)) return 0;
        if (pts[i].x < lx0) lx0 = pts[i].x;
        if (pts[i].x > lx1) lx1 = pts[i].x;
        if (pts[i].y < ly0) ly0 = pts[i].y;
        if (pts[i].y > ly1) ly1 = pts[i].y;
    }
    if (!isfinite(lx0) || !isfinite(ly0) || lx1 - lx0 > 2.0 || ly1 - ly0 > 2.0)
        return 0;
    if (!(lx1 > lx0) || !(ly1 > ly0)) return 1;
    Rect cbox = rect_interseca(recorte_operacion(d, e, clip), rect_lienzo(d->destino));
    if (rect_vacio_p(cbox)) return 1;
    if (lx1 <= cbox.x0 || lx0 >= cbox.x1 || ly1 <= cbox.y0 || ly0 >= cbox.y1) return 1;
    int clip_rect = clip_todo_rect_alineado(clip, e->ctm);
    uint32_t rgba = color_a_rgba8(c);
    int st = punto_asegurar(d, e, clip, lw, lh, rgba, cbox, clip_rect);
    if (st < 0) return 1;
    if (st == 0) return 0;

    int es_aabb = (fabs(pts[0].y - pts[1].y) <= 1e-6 && fabs(pts[1].x - pts[2].x) <= 1e-6 &&
                   fabs(pts[2].y - pts[3].y) <= 1e-6 && fabs(pts[3].x - pts[0].x) <= 1e-6) ||
                  (fabs(pts[0].x - pts[1].x) <= 1e-6 && fabs(pts[1].y - pts[2].y) <= 1e-6 &&
                   fabs(pts[2].x - pts[3].x) <= 1e-6 && fabs(pts[3].y - pts[0].y) <= 1e-6);

    int ix0 = (int)floor(fmax(lx0, cbox.x0));
    int ix1 = (int)floor(fmin(lx1, cbox.x1));
    int iy0 = (int)floor(fmax(ly0, cbox.y0));
    int iy1 = (int)floor(fmin(ly1, cbox.y1));
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 >= lw) ix1 = lw - 1;
    if (iy1 >= lh) iy1 = lh - 1;
    for (int iy = iy0; iy <= iy1; iy++) {
        uint16_t *row = d->punto_mask + (size_t)iy * (size_t)lw;
        int y_hit = 0;
        for (int ix = ix0; ix <= ix1; ix++) {
            uint16_t m = 0;
            for (int j = 0; j < 4; j++) {
                double sy = (double)iy + ((double)j + 0.5) * 0.25;
                if (sy < ly0 || sy > ly1 || sy < cbox.y0 || sy > cbox.y1) continue;
                for (int k = 0; k < 4; k++) {
                    double sx = (double)ix + ((double)k + 0.5) * 0.25;
                    if (sx < lx0 || sx > lx1 || sx < cbox.x0 || sx > cbox.x1) continue;
                    int dentro = 1;
                    if (!es_aabb) {
                        dentro = 0;
                        for (int a = 0, b = 3; a < 4; b = a++) {
                            if ((pts[a].y > sy) != (pts[b].y > sy)) {
                                double xi = pts[a].x + (sy - pts[a].y) *
                                                           (pts[b].x - pts[a].x) /
                                                           (pts[b].y - pts[a].y);
                                if (sx < xi) dentro = !dentro;
                            }
                        }
                    }
                    if (dentro) m |= (uint16_t)(1u << (j * 4 + k));
                }
            }
            if (m) {
                row[ix] |= m;
                y_hit = 1;
            }
        }
        if (y_hit) {
            if (iy < d->punto_y0) d->punto_y0 = iy;
            if (iy > d->punto_y1) d->punto_y1 = iy;
        }
    }
    return 1;
}

static void rellenar(void *base, const RutaContenido *r, int regla, Color color,
                     double opacidad, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->saltar) return;  // contenido de una textura ya dibujada
    Estado *e = estado_actual(d);
    if (!d->destino || !r) return;
    if (!d->en_cmyk_op && d->n_grupos > 0 &&
        d->grupos[d->n_grupos - 1].es_cmyk && d->grupos[d->n_grupos - 1].cmyka) {
        int cw = d->grupos[d->n_grupos - 1].cmyk_w;
        int ch = d->grupos[d->n_grupos - 1].cmyk_h;
        Lienzo *orig_dst = d->destino;
        Pintor *orig_p = d->pincel;
        Lienzo *orig_pl = d->pincel_lienzo;
        Rect orig_sucio = d->sucio;
        Pintor *tmp_p = NULL;
        Lienzo *tmp = lienzo_tomar(d, cw, ch, &tmp_p);
        if (tmp) {
            circ_flush(d);
            d->destino = tmp;
            d->pincel = tmp_p;
            d->pincel_lienzo = tmp_p ? tmp : NULL;
            d->sucio = rect_vacio();
            d->en_cmyk_op = 1;
            rellenar(base, r, regla, color, opacidad, clip);
            circ_flush(d);
            d->en_cmyk_op = 0;
            Rect s_tmp = d->sucio;
            LienzoTrans tmp_t;
            if (lienzo_trans_de(tmp, &tmp_t)) {
                GrupoTrans *pg = &d->grupos[d->n_grupos - 1];
                if (pg->es_cmyk && pg->cmyka) {
                    tmp_t.ancho = cw;
                    tmp_t.alto = ch;
                    trans_componer_cmyk(pg->cmyka, cw, ch, &tmp_t, 0, 0,
                                        TRANS_NORMAL, 1.0f, NULL);
                }
            }
            Pintor *tmp_p_fin = d->pincel;
            d->destino = orig_dst;
            d->pincel = orig_p;
            d->pincel_lienzo = orig_pl;
            d->sucio = rect_union(orig_sucio, s_tmp);
            lienzo_devolver(d, tmp, s_tmp, tmp_p_fin);
            return;
        }
    }
    if (d->celda.sin_color_activo) color = d->celda.color_base;
    int en_ko = ko_activo(d);
    int en_ras = rastreo_activo(d);
    int aislar_el = en_ko || en_ras;
    if (!aislar_el && !d->ult_circ_valido && !d->ult_poly_valido && r->n >= 4 && r->n <= 5) {
        Color cc = color_con_alfa(color, opacidad);
        if (rellenar_pequeno_punto(d, e, r, cc, clip)) return;
    }
    if (r->n == 5 && !aislar_el && !d->circ_activo && !d->guion_activo && !d->punto_activo &&
        !d->ult_circ_valido && !d->ult_poly_valido &&
        d->origen.x == 0.0 && d->origen.y == 0.0 &&
        lienzo_formato(d->destino) == LIENZO_U8 &&
        e->ctm.b == 0.0 && e->ctm.c == 0.0 &&
        (!clip || clip->n == 0) &&
        r->seg[0].tipo == SEG_MOVER && r->seg[1].tipo == SEG_LINEA &&
        r->seg[2].tipo == SEG_LINEA && r->seg[3].tipo == SEG_LINEA &&
        r->seg[4].tipo == SEG_CERRAR) {
        Punto p0 = r->seg[0].p0, p1 = r->seg[1].p0, p2 = r->seg[2].p0, p3 = r->seg[3].p0;
        if (p0.y == p1.y && p1.x == p2.x && p2.y == p3.y && p3.x == p0.x) {
            double q0x = p0.x * e->ctm.a + e->ctm.e, q0y = p0.y * e->ctm.d + e->ctm.f;
            double q2x = p2.x * e->ctm.a + e->ctm.e, q2y = p2.y * e->ctm.d + e->ctm.f;
            double lx0 = q0x < q2x ? q0x : q2x, lx1 = q0x > q2x ? q0x : q2x;
            double ly0 = q0y < q2y ? q0y : q2y, ly1 = q0y > q2y ? q0y : q2y;
            if (isfinite(lx0) && isfinite(lx1) && isfinite(ly0) && isfinite(ly1) &&
                lx1 - lx0 <= 1.5 && ly1 - ly0 <= 1.5) {
                double a_abs = (lx1 - lx0) * (ly1 - ly0);
                if (!(a_abs > 1e-6)) return;
                if (rect_vacio_p(e->clip)) return;
                int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
                double bx0 = fmax(lx0, fmax(e->clip.x0, 0.0));
                double bx1 = fmin(lx1, fmin(e->clip.x1, (double)lw));
                double by0 = fmax(ly0, fmax(e->clip.y0, 0.0));
                double by1 = fmin(ly1, fmin(e->clip.y1, (double)lh));
                if (!(bx1 > bx0) || !(by1 > by0)) return;
                int ix0 = (int)floor(bx0), iy0 = (int)floor(by0);
                int ix1 = (int)floor(bx1 - 1e-9), iy1 = (int)floor(by1 - 1e-9);
                if (ix1 < ix0) ix1 = ix0;
                if (iy1 < iy0) iy1 = iy0;
                if (ix0 < 0) ix0 = 0;
                if (iy0 < 0) iy0 = 0;
                if (ix1 >= lw) ix1 = lw - 1;
                if (iy1 >= lh) iy1 = lh - 1;
                if (ix0 > ix1 || iy0 > iy1) return;
                Color c = color_con_alfa(color, opacidad);
                float ca = c.a < 0.0f ? 0.0f : (c.a > 1.0f ? 1.0f : c.a);
                if (ca <= 0.0f) return;
                marcar_sucio(d, (Rect){bx0, by0, bx1, by1});
                uint8_t *datos = lienzo_datos(d->destino);
                int paso = lienzo_paso(d->destino);
                float cr = c.r < 0.0f ? 0.0f : (c.r > 1.0f ? 1.0f : c.r);
                float cg = c.g < 0.0f ? 0.0f : (c.g > 1.0f ? 1.0f : c.g);
                float cb = c.b < 0.0f ? 0.0f : (c.b > 1.0f ? 1.0f : c.b);
                if (ix0 == ix1 && iy0 == iy1) {
                    double cov = a_abs > 1.0 ? 1.0 : a_abs;
                    float a = (float)(cov * (double)ca);
                    uint8_t *px = datos + (size_t)iy0 * (size_t)paso + (size_t)ix0 * 4u;
                    float ic = 1.0f - a;
                    px[0] = (uint8_t)(a * cr * 255.0f + ic * px[0] + 0.5f);
                    px[1] = (uint8_t)(a * cg * 255.0f + ic * px[1] + 0.5f);
                    px[2] = (uint8_t)(a * cb * 255.0f + ic * px[2] + 0.5f);
                    px[3] = (uint8_t)(a * 255.0f + ic * px[3] + 0.5f);
                    return;
                }
                for (int y = iy0; y <= iy1; y++) {
                    for (int x = ix0; x <= ix1; x++) {
                        double ox = fmin(lx1, (double)x + 1.0) - fmax(lx0, (double)x);
                        double oy = fmin(ly1, (double)y + 1.0) - fmax(ly0, (double)y);
                        if (!(ox > 0.0) || !(oy > 0.0)) continue;
                        double cov = ox * oy;
                        if (cov > 1.0) cov = 1.0;
                        float a = (float)(cov * (double)ca);
                        uint8_t *px = datos + (size_t)y * (size_t)paso + (size_t)x * 4u;
                        float ic = 1.0f - a;
                        px[0] = (uint8_t)(a * cr * 255.0f + ic * px[0] + 0.5f);
                        px[1] = (uint8_t)(a * cg * 255.0f + ic * px[1] + 0.5f);
                        px[2] = (uint8_t)(a * cb * 255.0f + ic * px[2] + 0.5f);
                        px[3] = (uint8_t)(a * 255.0f + ic * px[3] + 0.5f);
                    }
                }
                return;
            }
        }
    }
    Rect area = rect_interseca(caja_transformada(r->caja, e->ctm),
                               recorte_operacion(d, e, clip));
    if (rect_vacio_p(area)) return;
    Color c = color_con_alfa(color, opacidad);
    // Ruta rápida incremental para recortes circulares o poligonales simples
    // (incluidas estrellas no convexas) seguidos de rellenos opacos que cubren
    // el recorte activo.
    if (!aislar_el && c.a >= 0.999f && clip && clip->n > 0 &&
        (d->ult_circ_valido || d->ult_poly_valido) &&
        lienzo_formato(d->destino) == LIENZO_U8 && d->origen.x == 0 && d->origen.y == 0) {
        int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
        Rect rbox = caja_transformada(r->caja, e->ctm);
        int cubre = ruta_es_rectangulo(r) &&
                    rbox.x0 <= area.x0 + 0.01 && rbox.y0 <= area.y0 + 0.01 &&
                    rbox.x1 >= area.x1 - 0.01 && rbox.y1 >= area.y1 - 0.01;
        if (cubre && lw > 0 && lh > 0 && lw <= 4096 && lh <= 4096) {
            uint32_t rgba = color_a_rgba8(c);
            if (d->ult_poly_valido) {
                int nv = d->ult_poly_n;
                int p_regla = d->ult_poly_regla;
                const Punto *ppts = d->ult_poly_pts;
                double pymin = ppts[0].y, pymax = ppts[0].y;
                for (int i = 1; i < nv; i++) {
                    if (ppts[i].y < pymin) pymin = ppts[i].y;
                    if (ppts[i].y > pymax) pymax = ppts[i].y;
                }
                if (d->circ_activo && d->circ_destino == d->destino &&
                    clip->n == d->circ_n_clips + 1 && d->circ_w == lw && d->circ_h == lh &&
                    poly_asegurar_buffers(d, lw, lh, 1)) {
                    if (!d->circ_es_poly) poly_promover_de_circ(d);
                    uint32_t prev_c = d->circ_color;
                    float sr = (float)(prev_c & 255u);
                    float sg = (float)((prev_c >> 8) & 255u);
                    float sb = (float)((prev_c >> 16) & 255u);
                    int ny0 = d->circ_y1 + 1, ny1 = -1;
                    if (d->circ_y0 >= 0 && d->circ_y1 < lh && d->circ_y0 <= d->circ_y1) {
                        int y_lo = (int)floor(pymin);
                        int y_hi = (int)floor(pymax);
                        if (y_lo < d->circ_y0) y_lo = d->circ_y0;
                        if (y_hi > d->circ_y1) y_hi = d->circ_y1;
                        // Flush rows strictly outside new polygon bbox.
                        for (int y = d->circ_y0; y < y_lo && y <= d->circ_y1; y++) {
                            float *acc_row = d->circ_acc + (size_t)y * (size_t)lw * 4u;
                            int base_idx = y * 4;
                            for (int s = 0; s < 4; s++) {
                                int si = base_idx + s;
                                int sn = (int)d->poly_n[si];
                                if (!sn) continue;
                                const float *ox0 = d->poly_x0 + (size_t)si * POLY_MAX_SPANS;
                                const float *ox1 = d->poly_x1 + (size_t)si * POLY_MAX_SPANS;
                                for (int k = 0; k < sn; k++)
                                    circ_acumular_tramo(acc_row, lw, ox0[k], ox1[k], sr, sg, sb);
                                d->poly_n[si] = 0;
                            }
                        }
                        int y3 = y_hi + 1;
                        if (y3 < d->circ_y0) y3 = d->circ_y0;
                        for (int y = y3; y <= d->circ_y1; y++) {
                            float *acc_row = d->circ_acc + (size_t)y * (size_t)lw * 4u;
                            int base_idx = y * 4;
                            for (int s = 0; s < 4; s++) {
                                int si = base_idx + s;
                                int sn = (int)d->poly_n[si];
                                if (!sn) continue;
                                const float *ox0 = d->poly_x0 + (size_t)si * POLY_MAX_SPANS;
                                const float *ox1 = d->poly_x1 + (size_t)si * POLY_MAX_SPANS;
                                for (int k = 0; k < sn; k++)
                                    circ_acumular_tramo(acc_row, lw, ox0[k], ox1[k], sr, sg, sb);
                                d->poly_n[si] = 0;
                            }
                        }
                        if (y_lo <= y_hi) {
                            if (!poly_raster_cruces(d, ppts, nv, y_lo * 4, y_hi * 4 + 3, 1))
                                goto circ_caer_normal;
                            float lw_f = (float)lw;
                            for (int y = y_lo; y <= y_hi; y++) {
                                float *acc_row = d->circ_acc + (size_t)y * (size_t)lw * 4u;
                                int base_idx = y * 4;
                                int row_active = 0;
                                for (int s = 0; s < 4; s++) {
                                    int si = base_idx + s;
                                    if (!d->poly_n[si]) continue;
                                    float *ox0 = d->poly_x0 + (size_t)si * POLY_MAX_SPANS;
                                    float *ox1 = d->poly_x1 + (size_t)si * POLY_MAX_SPANS;
                                    int cn = (int)d->poly_cn[si];
                                    float nx0[POLY_MAX_SPANS], nx1[POLY_MAX_SPANS];
                                    int nn = cn >= 2 ? poly_cruces_a_tramos(
                                                           d->poly_cx + (size_t)si * POLY_MAX_CROSS,
                                                           d->poly_cd + (size_t)si * POLY_MAX_CROSS,
                                                           cn, p_regla, lw_f, nx0, nx1)
                                                     : 0;
                                    poly_intersecar_sublinea(acc_row, lw, ox0, ox1, &d->poly_n[si],
                                                             nx0, nx1, nn, sr, sg, sb);
                                    if (d->poly_n[si]) row_active = 1;
                                }
                                if (row_active) {
                                    if (y < ny0) ny0 = y;
                                    ny1 = y;
                                }
                            }
                        }
                    }
                    d->circ_y0 = ny0;
                    d->circ_y1 = ny1;
                    d->circ_color = rgba;
                    d->circ_n_clips = clip->n;
                    d->ult_poly_valido = 0;
                    return;
                }
                if (!d->circ_activo &&
                    (clip->n >= 2 ||
                     (d->circ_prev_valido &&
                      d->circ_prev_destino == d->destino &&
                      clip->n == d->circ_prev_n_clips + 1)) &&
                    poly_asegurar_buffers(d, lw, lh, 1)) {
                    ClipMascara *outer_cm = NULL;
                    if (!clip_anteriores_rect_alineado(clip, e->ctm)) {
                        Clip outer = {clip->recortes, clip->n - 1, clip->caja};
                        int vacio = 0;
                        outer_cm = clip_mascara_obtener(d, e, &outer, area, &vacio);
                        if (vacio) {
                            d->ult_poly_valido = 0;
                            return;
                        }
                        if (!outer_cm) goto circ_caer_normal;
                    }
                    int y_lo = (int)floor(fmax(pymin, area.y0));
                    int y_hi = (int)floor(fmin(pymax, area.y1));
                    if (y_lo < 0) y_lo = 0;
                    if (y_hi >= lh) y_hi = lh - 1;
                    memset(d->poly_n, 0, (size_t)lh * 4u);
                    int ny0 = lh, ny1 = -1;
                    if (y_lo <= y_hi &&
                        poly_raster_cruces(d, ppts, nv, y_lo * 4, y_hi * 4 + 3, 0)) {
                        float ax0_f = (float)fmax(0.0, area.x0);
                        float ax1_f = (float)fmin((double)lw, area.x1);
                        for (int y = y_lo; y <= y_hi; y++) {
                            int base_idx = y * 4;
                            int row_active = 0;
                            for (int s = 0; s < 4; s++) {
                                int si = base_idx + s;
                                int cn = (int)d->poly_cn[si];
                                if (cn < 2) continue;
                                float nx0[POLY_MAX_SPANS], nx1[POLY_MAX_SPANS];
                                int nn = poly_cruces_a_tramos(
                                    d->poly_cx + (size_t)si * POLY_MAX_CROSS,
                                    d->poly_cd + (size_t)si * POLY_MAX_CROSS,
                                    cn, p_regla, ax1_f, nx0, nx1);
                                float *ox0 = d->poly_x0 + (size_t)si * POLY_MAX_SPANS;
                                float *ox1 = d->poly_x1 + (size_t)si * POLY_MAX_SPANS;
                                int out_n = 0;
                                for (int k = 0; k < nn; k++) {
                                    float a = nx0[k] < ax0_f ? ax0_f : nx0[k];
                                    float b = nx1[k] > ax1_f ? ax1_f : nx1[k];
                                    if (b > a) {
                                        ox0[out_n] = a;
                                        ox1[out_n] = b;
                                        out_n++;
                                    }
                                }
                                d->poly_n[si] = (uint8_t)out_n;
                                if (out_n) row_active = 1;
                            }
                            if (row_active) {
                                if (y < ny0) ny0 = y;
                                ny1 = y;
                            }
                        }
                        d->circ_activo = 1;
                        d->circ_es_poly = 1;
                        d->circ_w = lw;
                        d->circ_h = lh;
                        d->circ_orig_y0 = ny0;
                        d->circ_orig_y1 = ny1;
                        d->circ_x0 = (int)floor(fmax(0.0, area.x0));
                        d->circ_x1 = (int)ceil(fmin((double)lw - 1.0, area.x1));
                        d->circ_y0 = ny0;
                        d->circ_y1 = ny1;
                        d->circ_color = rgba;
                        d->circ_n_clips = clip->n;
                        d->circ_destino = d->destino;
                        d->circ_clip_mask = outer_cm;
                        d->ult_poly_valido = 0;
                        d->circ_prev_valido = 0;
                        marcar_sucio(d, area);
                        return;
                    }
                    clip_mascara_unref(outer_cm);
                }
                if (!d->circ_activo) {
                    d->circ_prev_valido = 1;
                    d->circ_prev_n_clips = clip->n;
                    d->circ_prev_destino = d->destino;
                }
                goto circ_caer_normal;
            }
            double cx = d->ult_circ_cx, cy = d->ult_circ_cy;
            double rad = d->ult_circ_r, r2 = rad * rad;
            if (d->circ_activo && d->circ_destino == d->destino &&
                clip->n == d->circ_n_clips + 1 && d->circ_w == lw && d->circ_h == lh &&
                d->circ_es_poly && d->poly_n && d->poly_x0 && d->poly_x1 && d->circ_acc) {
                uint32_t prev_c = d->circ_color;
                float sr = (float)(prev_c & 255u);
                float sg = (float)((prev_c >> 8) & 255u);
                float sb = (float)((prev_c >> 16) & 255u);
                int ny0 = d->circ_y1 + 1, ny1 = -1;
                if (d->circ_y0 >= 0 && d->circ_y1 < lh && d->circ_y0 <= d->circ_y1) {
                    int y_lo = (int)floor(cy - rad) - 1;
                    int y_hi = (int)ceil(cy + rad) + 1;
                    if (y_lo < d->circ_y0) y_lo = d->circ_y0;
                    if (y_hi > d->circ_y1) y_hi = d->circ_y1;
                    for (int y = d->circ_y0; y < y_lo && y <= d->circ_y1; y++) {
                        float *acc_row = d->circ_acc + (size_t)y * (size_t)lw * 4u;
                        int base_idx = y * 4;
                        for (int s = 0; s < 4; s++) {
                            int si = base_idx + s;
                            int sn = (int)d->poly_n[si];
                            if (!sn) continue;
                            const float *ox0 = d->poly_x0 + (size_t)si * POLY_MAX_SPANS;
                            const float *ox1 = d->poly_x1 + (size_t)si * POLY_MAX_SPANS;
                            for (int k = 0; k < sn; k++)
                                circ_acumular_tramo(acc_row, lw, ox0[k], ox1[k], sr, sg, sb);
                            d->poly_n[si] = 0;
                        }
                    }
                    double lw_d = (double)lw;
                    for (int y = y_lo; y <= y_hi; y++) {
                        float *acc_row = d->circ_acc + (size_t)y * (size_t)lw * 4u;
                        int base_idx = y * 4;
                        int row_active = 0;
                        for (int s = 0; s < 4; s++) {
                            int si = base_idx + s;
                            if (!d->poly_n[si]) continue;
                            double ys = (double)y + (0.125 + 0.25 * (double)s);
                            double dy = ys - cy, dy2 = dy * dy;
                            float *ox0 = d->poly_x0 + (size_t)si * POLY_MAX_SPANS;
                            float *ox1 = d->poly_x1 + (size_t)si * POLY_MAX_SPANS;
                            if (dy2 >= r2) {
                                int sn = (int)d->poly_n[si];
                                for (int k = 0; k < sn; k++)
                                    circ_acumular_tramo(acc_row, lw, ox0[k], ox1[k], sr, sg, sb);
                                d->poly_n[si] = 0;
                                continue;
                            }
                            double dx = sqrt(r2 - dy2);
                            double nl_d = cx - dx, nr_d = cx + dx;
                            if (nl_d < 0.0) nl_d = 0.0;
                            else if (nl_d > lw_d) nl_d = lw_d;
                            if (nr_d < 0.0) nr_d = 0.0;
                            else if (nr_d > lw_d) nr_d = lw_d;
                            float nx0 = (float)nl_d, nx1 = (float)nr_d;
                            poly_intersecar_sublinea(acc_row, lw, ox0, ox1, &d->poly_n[si],
                                                     &nx0, &nx1, nx1 > nx0 ? 1 : 0, sr, sg, sb);
                            if (d->poly_n[si]) row_active = 1;
                        }
                        if (row_active) {
                            if (y < ny0) ny0 = y;
                            ny1 = y;
                        }
                    }
                    int y3 = y_hi + 1;
                    if (y3 < d->circ_y0) y3 = d->circ_y0;
                    for (int y = y3; y <= d->circ_y1; y++) {
                        float *acc_row = d->circ_acc + (size_t)y * (size_t)lw * 4u;
                        int base_idx = y * 4;
                        for (int s = 0; s < 4; s++) {
                            int si = base_idx + s;
                            int sn = (int)d->poly_n[si];
                            if (!sn) continue;
                            const float *ox0 = d->poly_x0 + (size_t)si * POLY_MAX_SPANS;
                            const float *ox1 = d->poly_x1 + (size_t)si * POLY_MAX_SPANS;
                            for (int k = 0; k < sn; k++)
                                circ_acumular_tramo(acc_row, lw, ox0[k], ox1[k], sr, sg, sb);
                            d->poly_n[si] = 0;
                        }
                    }
                }
                d->circ_y0 = ny0;
                d->circ_y1 = ny1;
                d->circ_color = rgba;
                d->circ_n_clips = clip->n;
                d->ult_circ_valido = 0;
                return;
            }
            if (d->circ_activo && d->circ_destino == d->destino &&
                clip->n == d->circ_n_clips + 1 && d->circ_w == lw && d->circ_h == lh &&
                !d->circ_es_poly && d->circ_acc && d->circ_l && d->circ_r) {
                uint32_t prev_c = d->circ_color;
                float sr = (float)(prev_c & 255u);
                float sg = (float)((prev_c >> 8) & 255u);
                float sb = (float)((prev_c >> 16) & 255u);
                int ny0 = d->circ_y1 + 1, ny1 = -1;
                if (d->circ_y0 >= 0 && d->circ_y1 < lh && d->circ_y0 <= d->circ_y1) {
                    double y_lo_d = floor(cy - rad) - 1.0;
                    double y_hi_d = ceil(cy + rad) + 1.0;
                    int y_lo = d->circ_y0;
                    if (y_lo_d > (double)d->circ_y0)
                        y_lo = y_lo_d > (double)d->circ_y1 + 1.0 ? d->circ_y1 + 1 : (int)y_lo_d;
                    int y_hi = d->circ_y1;
                    if (y_hi_d < (double)d->circ_y1)
                        y_hi = y_hi_d < (double)d->circ_y0 - 1.0 ? d->circ_y0 - 1 : (int)y_hi_d;
                    double lw_d = (double)lw;
                    for (int y = d->circ_y0; y < y_lo; y++) {
                        float *acc_row = d->circ_acc + (size_t)y * (size_t)lw * 4u;
                        int base_idx = y * 4;
                        for (int s = 0; s < 4; s++) {
                            float wl = d->circ_l[base_idx + s];
                            float wr = d->circ_r[base_idx + s];
                            if (wr > wl) {
                                circ_acumular_tramo(acc_row, lw, wl, wr, sr, sg, sb);
                                d->circ_l[base_idx + s] = d->circ_r[base_idx + s] = 0.0f;
                            }
                        }
                    }
                    if (y_lo <= y_hi) {
                        double r2_safe = r2 * (1.0 - 1e-6) - 1e-6;
                        for (int y = y_lo; y <= y_hi; y++) {
                            float *acc_row = d->circ_acc + (size_t)y * (size_t)lw * 4u;
                            int base_idx = y * 4;
                            int any = 0;
                            float min_wl = 0.0f, max_wr = 0.0f;
                            for (int s = 0; s < 4; s++) {
                                float wl = d->circ_l[base_idx + s];
                                float wr = d->circ_r[base_idx + s];
                                if (wr > wl) {
                                    if (!any) {
                                        min_wl = wl;
                                        max_wr = wr;
                                        any = 1;
                                    } else {
                                        if (wl < min_wl) min_wl = wl;
                                        if (wr > max_wr) max_wr = wr;
                                    }
                                }
                            }
                            if (!any) continue;
                            double dy_t = (double)y + 0.125 - cy, dy_b = (double)y + 0.875 - cy;
                            double dy2_max = fmax(dy_t * dy_t, dy_b * dy_b);
                            double dl_r = (double)min_wl - cx, dr_r = (double)max_wr - cx;
                            double dx2_max = fmax(dl_r * dl_r, dr_r * dr_r);
                            if (dx2_max + dy2_max <= r2_safe) {
                                if (y < ny0) ny0 = y;
                                ny1 = y;
                                continue;
                            }
                            int row_active = 0;
                            for (int s = 0; s < 4; s++) {
                                float wl = d->circ_l[base_idx + s];
                                float wr = d->circ_r[base_idx + s];
                                if (wr <= wl) continue;
                                double ys = (double)y + (0.125 + 0.25 * (double)s);
                                double dy = ys - cy;
                                double dy2 = dy * dy;
                                if (dy2 >= r2) {
                                    circ_acumular_tramo(acc_row, lw, wl, wr, sr, sg, sb);
                                    d->circ_l[base_idx + s] = d->circ_r[base_idx + s] = 0.0f;
                                    continue;
                                }
                                double dl = (double)wl - cx, dr = (double)wr - cx;
                                if (dl * dl + dy2 <= r2_safe && dr * dr + dy2 <= r2_safe) {
                                    row_active = 1;
                                    continue;
                                }
                                double dx = sqrt(r2 - dy2);
                                double nl_d = cx - dx, nr_d = cx + dx;
                                if (nl_d < 0.0) nl_d = 0.0;
                                else if (nl_d > lw_d) nl_d = lw_d;
                                if (nr_d < 0.0) nr_d = 0.0;
                                else if (nr_d > lw_d) nr_d = lw_d;
                                float nl = (float)nl_d, nr = (float)nr_d;
                                if (nl <= wl && nr >= wr) {
                                    row_active = 1;
                                    continue;
                                }
                                if (nl > wl) {
                                    float fin = nl < wr ? nl : wr;
                                    circ_acumular_tramo(acc_row, lw, wl, fin, sr, sg, sb);
                                    wl = fin;
                                }
                                if (nr < wr) {
                                    float ini = nr > wl ? nr : wl;
                                    circ_acumular_tramo(acc_row, lw, ini, wr, sr, sg, sb);
                                    wr = ini;
                                }
                                d->circ_l[base_idx + s] = wl;
                                d->circ_r[base_idx + s] = wr;
                                if (wr > wl) row_active = 1;
                            }
                            if (row_active) {
                                if (y < ny0) ny0 = y;
                                ny1 = y;
                            }
                        }
                    }
                    int y3 = y_hi + 1;
                    if (y3 < y_lo) y3 = y_lo;
                    for (int y = y3; y <= d->circ_y1; y++) {
                        float *acc_row = d->circ_acc + (size_t)y * (size_t)lw * 4u;
                        int base_idx = y * 4;
                        for (int s = 0; s < 4; s++) {
                            float wl = d->circ_l[base_idx + s];
                            float wr = d->circ_r[base_idx + s];
                            if (wr > wl) {
                                circ_acumular_tramo(acc_row, lw, wl, wr, sr, sg, sb);
                                d->circ_l[base_idx + s] = d->circ_r[base_idx + s] = 0.0f;
                            }
                        }
                    }
                }
                d->circ_y0 = ny0;
                d->circ_y1 = ny1;
                d->circ_color = rgba;
                d->circ_n_clips = clip->n;
                d->ult_circ_valido = 0;
                return;
            }
            if (!d->circ_activo &&
                (clip->n >= 2 ||
                 (d->circ_prev_valido &&
                  d->circ_prev_destino == d->destino &&
                  clip->n == d->circ_prev_n_clips + 1))) {
                ClipMascara *outer_cm = NULL;
                if (!clip_anteriores_rect_alineado(clip, e->ctm)) {
                    Clip outer = {clip->recortes, clip->n - 1, clip->caja};
                    int vacio = 0;
                    outer_cm = clip_mascara_obtener(d, e, &outer, area, &vacio);
                    if (vacio) {
                        d->ult_circ_valido = 0;
                        return;
                    }
                    if (!outer_cm) goto circ_caer_normal;
                }
                size_t need_lr = (size_t)lh * 4u;
                size_t need_px = (size_t)lw * (size_t)lh;
                int ok = (need_lr <= (size_t)INT_MAX &&
                          need_lr <= SIZE_MAX / sizeof(float) &&
                          need_px <= SIZE_MAX / (4u * sizeof(float)));
                if (ok) {
                    size_t need_acc = need_px * 4u;
                    if ((size_t)d->circ_lr_cap < need_lr) {
                        float *nl_p = a_realloc(d->circ_l, need_lr * sizeof(float));
                        if (nl_p) d->circ_l = nl_p;
                        float *nr_p = a_realloc(d->circ_r, need_lr * sizeof(float));
                        if (nr_p) d->circ_r = nr_p;
                        if (nl_p && nr_p) d->circ_lr_cap = (int)need_lr;
                        else ok = 0;
                    }
                    if (ok && d->circ_acc_cap < need_acc) {
                        free(d->circ_acc);
                        d->circ_acc = a_calloc(need_acc, sizeof(float));
                        d->circ_acc_cap = d->circ_acc ? need_acc : 0;
                        if (!d->circ_acc) ok = 0;
                    }
                }
                if (ok && d->circ_l && d->circ_r && d->circ_acc) {
                    int ny0 = lh, ny1 = -1;
                    double ax0_d = fmax(0.0, area.x0);
                    double ax1_d = fmin((double)lw, area.x1);
                    for (int y = 0; y < lh; y++) {
                        int base_idx = y * 4;
                        int row_active = 0;
                        for (int s = 0; s < 4; s++) {
                            double ys = (double)y + (0.125 + 0.25 * (double)s);
                            if (ys < area.y0 || ys > area.y1) {
                                d->circ_l[base_idx + s] = d->circ_r[base_idx + s] = 0.0f;
                                continue;
                            }
                            double dy = ys - cy;
                            double dy2 = dy * dy;
                            if (dy2 >= r2) {
                                d->circ_l[base_idx + s] = d->circ_r[base_idx + s] = 0.0f;
                                continue;
                            }
                            double dx = sqrt(r2 - dy2);
                            double wl_d = cx - dx, wr_d = cx + dx;
                            if (wl_d < ax0_d) wl_d = ax0_d;
                            if (wr_d > ax1_d) wr_d = ax1_d;
                            if (wr_d > wl_d) {
                                d->circ_l[base_idx + s] = (float)wl_d;
                                d->circ_r[base_idx + s] = (float)wr_d;
                                row_active = 1;
                            } else {
                                d->circ_l[base_idx + s] = d->circ_r[base_idx + s] = 0.0f;
                            }
                        }
                        if (row_active) {
                            if (y < ny0) ny0 = y;
                            ny1 = y;
                        }
                    }
                    d->circ_activo = 1;
                    d->circ_es_poly = 0;
                    d->circ_w = lw;
                    d->circ_h = lh;
                    d->circ_orig_y0 = ny0;
                    d->circ_orig_y1 = ny1;
                    d->circ_x0 = (int)floor(fmax(0.0, area.x0));
                    d->circ_x1 = (int)ceil(fmin((double)lw - 1.0, area.x1));
                    d->circ_y0 = ny0;
                    d->circ_y1 = ny1;
                    d->circ_color = rgba;
                    d->circ_n_clips = clip->n;
                    d->circ_destino = d->destino;
                    d->circ_clip_mask = outer_cm;
                    d->ult_circ_valido = 0;
                    d->circ_prev_valido = 0;
                    marcar_sucio(d, area);
                    return;
                }
                clip_mascara_unref(outer_cm);
            } else if (!d->circ_activo) {
                d->circ_prev_valido = 1;
                d->circ_prev_n_clips = clip->n;
                d->circ_prev_destino = d->destino;
            }
        }
    }
circ_caer_normal:
    e->toco_lienzo = 1;
    if (!d->circ_activo && (!clip || clip->n == 0 || !d->circ_prev_valido))
        d->circ_prev_valido = 0;
    // circ_flush vacía también el acumulador de guiones y puntos.
    // si ninguno de los dos está activo.
    if (d->circ_activo || d->guion_activo || d->punto_activo ||
        d->trazo_rep_activo || d->im_sub_activo)
        circ_flush(d);
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;
    int clip_rect = clip_todo_rect_alineado(clip, e->ctm);
    if (!clip_rect || aislar_el) {
        float elem_op = c.a < 0.0f ? 0.0f : (c.a > 1.0f ? 1.0f : c.a);
        OpRellenarCtx o = {
            r, regla,
            aislar_el ? (Color){color.r, color.g, color.b, 1.0f} : color,
            aislar_el ? 1.0 : opacidad,
        };
        operar_con_mascara_o_ko(d, e, clip, area, !clip_rect, en_ko, elem_op,
                                op_rellenar_cb, &o);
        return;
    }
    if (rellenar_pequeno(d, e, r, regla, c, area)) return;
    if (rellenar_rect_alineado_u8(d, e, r, c, area, clip)) return;
    Ruta *ruta = ruta_raster_de(r);
    if (!ruta) return;
    marcar_sucio(d, area);
    int n = (r->n <= 16 || es_camino_agujas(r)) ? 1 : bandas_para(d, area, r->n);
    double t0 = perfil_ahora();
    if (n <= 1) {
        Pintor *p = pincel_preparar(d, matriz_lienzo(d, e), c, e->grosor, e->guion,
                                   e->nguion, e->fase,
                                   rect_trasladar(area, -d->origen.x, -d->origen.y));
        if (p) pintor_rellenar(p, ruta, (ReglaRelleno)regla);
    } else {
        TareaBanda t;
        memset(&t, 0, sizeof t);
        t.lienzo = d->destino;
        t.ruta = ruta;
        t.regla = regla;
        t.color = c;
        t.m = matriz_lienzo(d, e);
        t.recorte = rect_trasladar(area, -d->origen.x, -d->origen.y);
        t.alto_banda = (area.y1 - area.y0) / (double)n;
        t.grosor = e->grosor;
        t.guion = e->guion;
        t.nguion = e->nguion;
        t.fase = e->fase;
        t.dev = d;
        pool_paralelo(d->pool, banda_rellenar, &t, n);
    }
    PERFIL(PERFIL_RASTERIZAR, perfil_ns_desde(t0));
    ruta_libre(ruta);
}

// Cobertura exacta de una banda (rectángulo de un segmento) sobre la rejilla de
// píxeles [x0, x0+w) × [y0, y0+h), acumulada en `cov`.
static void acumula_banda(float *cov, int w, int h, int x0, int y0,
                          double rx0, double ry0, double rx1, double ry1) {
    if (!(rx1 > rx0) || !(ry1 > ry0)) return;
    double bx0 = (double)x0, by0 = (double)y0;
    double bx1 = (double)x0 + (double)w, by1 = (double)y0 + (double)h;
    if (rx0 < bx0) rx0 = bx0;
    if (ry0 < by0) ry0 = by0;
    if (rx1 > bx1) rx1 = bx1;
    if (ry1 > by1) ry1 = by1;
    if (!(rx1 > rx0) || !(ry1 > ry0)) return;
    int px0 = (int)floor(rx0), px1 = (int)ceil(rx1);
    int py0 = (int)floor(ry0), py1 = (int)ceil(ry1);
    if (px0 < x0) px0 = x0;
    if (py0 < y0) py0 = y0;
    if (px1 > x0 + w) px1 = x0 + w;
    if (py1 > y0 + h) py1 = y0 + h;
    // Una sola fila (el caso normal de un trazo horizontal fino): la cobertura
    // vertical es la misma en toda la fila y los píxeles interiores valen 1.
    if (py1 - py0 == 1) {
        double dy = fmin(ry1, (double)py0 + 1) - fmax(ry0, (double)py0);
        if (!(dy > 0)) return;
        float *fila = cov + (size_t)(py0 - y0) * (size_t)w;
        float fdy = (float)dy;
        for (int px = px0; px < px1; px++) {
            if (px > px0 && px < px1 - 1) {
                fila[px - x0] += fdy;
                continue;
            }
            double dx = fmin(rx1, (double)px + 1) - fmax(rx0, (double)px);
            if (dx > 0) fila[px - x0] += (float)(dx * dy);
        }
        return;
    }
    // Una sola columna (trazo vertical fino): igual, con dx fijo.
    if (px1 - px0 == 1) {
        int px = px0;
        double dx = fmin(rx1, (double)px + 1) - fmax(rx0, (double)px);
        if (!(dx > 0)) return;
        float fdx = (float)dx;
        for (int py = py0; py < py1; py++) {
            float *celda = cov + (size_t)(py - y0) * (size_t)w + (size_t)(px - x0);
            if (py > py0 && py < py1 - 1) {
                *celda += fdx;
                continue;
            }
            double dy = fmin(ry1, (double)py + 1) - fmax(ry0, (double)py);
            if (dy > 0) *celda += (float)(dx * dy);
        }
        return;
    }
    for (int py = py0; py < py1; py++) {
        double dy = fmin(ry1, (double)py + 1) - fmax(ry0, (double)py);
        if (!(dy > 0)) continue;
        float *fila = cov + (size_t)(py - y0) * (size_t)w;
        for (int px = px0; px < px1; px++) {
            double dx = fmin(rx1, (double)px + 1) - fmax(rx0, (double)px);
            if (dx > 0) fila[px - x0] += (float)(dx * dy);
        }
    }
}

static void acumula_segmento_delgado(float *cov, int w, int h, int x0, int y0,
                                     double ax, double ay, double bx, double by,
                                     double mitad) {
    if (fabs(ay - by) <= 1e-4) {
        acumula_banda(cov, w, h, x0, y0, fmin(ax, bx), ay - mitad,
                      fmax(ax, bx), ay + mitad);
        return;
    }
    if (fabs(ax - bx) <= 1e-4) {
        acumula_banda(cov, w, h, x0, y0, ax - mitad, fmin(ay, by),
                      ax + mitad, fmax(ay, by));
        return;
    }
    double dx = bx - ax, dy = by - ay;
    double len = hypot(dx, dy);
    if (!(len > 0.0) || !isfinite(len)) return;
    double grosor = 2.0 * mitad;
    if (len <= 1.0 && grosor <= 1.0) {
        double mx = 0.5 * (ax + bx), my = 0.5 * (ay + by);
        int px = (int)floor(mx), py = (int)floor(my);
        if (px >= x0 && px < x0 + w && py >= y0 && py < y0 + h)
            cov[(size_t)(py - y0) * (size_t)w + (size_t)(px - x0)] += (float)(len * grosor);
        return;
    }
    double ux = dx / len, uy = dy / len;
    double nx = -uy, ny = ux;
    double pad = mitad + 0.5;
    double c_xmin = (double)x0 - pad, c_xmax = (double)(x0 + w) + pad;
    double c_ymin = (double)y0 - pad, c_ymax = (double)(y0 + h) + pad;
    double bx0 = fmin(ax, bx) - pad, bx1 = fmax(ax, bx) + pad;
    double by0 = fmin(ay, by) - pad, by1 = fmax(ay, by) + pad;
    if (bx1 <= c_xmin || bx0 >= c_xmax || by1 <= c_ymin || by0 >= c_ymax)
        return;
    // Recorte Liang-Barsky contra la ventana destino antes de recorrer el
    // segmento: evita millones de pasos en trazos lejanos (p. ej. trazo_lejano).
    {
        double t0 = 0.0, t1 = 1.0;
        double lp[4] = {-dx, dx, -dy, dy};
        double lq[4] = {ax - c_xmin, c_xmax - ax, ay - c_ymin, c_ymax - ay};
        for (int li = 0; li < 4; li++) {
            if (lp[li] == 0.0) {
                if (lq[li] < 0.0) return;
            } else {
                double rt = lq[li] / lp[li];
                if (lp[li] < 0.0) {
                    if (rt > t1) return;
                    if (rt > t0) t0 = rt;
                } else {
                    if (rt < t0) return;
                    if (rt < t1) t1 = rt;
                }
            }
        }
        if (t0 > t1) return;
        if (t0 > 0.0 || t1 < 1.0) {
            double nax = ax + t0 * dx, nay = ay + t0 * dy;
            double nbx = ax + t1 * dx, nby = ay + t1 * dy;
            ax = nax; ay = nay; bx = nbx; by = nby;
            dx = bx - ax; dy = by - ay;
            len = hypot(dx, dy);
            if (!(len > 0.0) || !isfinite(len)) return;
            ux = dx / len; uy = dy / len;
            nx = -uy; ny = ux;
            bx0 = fmin(ax, bx) - pad; bx1 = fmax(ax, bx) + pad;
            by0 = fmin(ay, by) - pad; by1 = fmax(ay, by) + pad;
        }
    }
    // Fast step walk for long thin rotated segments (len > 4 px).
    if (len > 4.0 && grosor <= 1.0) {
        double step = 0.75;
        int nst = (int)ceil(len / step);
        if (nst < 1) nst = 1;
        double sl = len / (double)nst;
        float add = (float)(grosor * sl);
        for (int s = 0; s < nst; s++) {
            double t = ((double)s + 0.5) / (double)nst;
            double sx = ax + dx * t, sy = ay + dy * t;
            int px = (int)floor(sx), py = (int)floor(sy);
            if (px >= x0 && px < x0 + w && py >= y0 && py < y0 + h)
                cov[(size_t)(py - y0) * (size_t)w + (size_t)(px - x0)] += add;
        }
        return;
    }
    int px0 = (int)floor(bx0); if (px0 < x0) px0 = x0;
    int px1 = (int)ceil(bx1);  if (px1 > x0 + w) px1 = x0 + w;
    int py0 = (int)floor(by0); if (py0 < y0) py0 = y0;
    int py1 = (int)ceil(by1);  if (py1 > y0 + h) py1 = y0 + h;
    for (int py = py0; py < py1; py++) {
        double cy = (double)py + 0.5 - ay;
        float *fila = cov + (size_t)(py - y0) * (size_t)w;
        for (int px = px0; px < px1; px++) {
            double cx = (double)px + 0.5 - ax;
            double u = cx * ux + cy * uy;
            if (u < -0.5 || u > len + 0.5) continue;
            double v = fabs(cx * nx + cy * ny);
            double mv = mitad + 0.5 - v;
            if (mv <= 0.0) continue;
            double cov_n = mv >= 1.0 ? 1.0 : mv;
            double mu = fmin(u + 0.5, len + 0.5 - u);
            double cov_u = mu >= 1.0 ? 1.0 : mu;
            fila[px - x0] += (float)(cov_n * cov_u);
        }
    }
}

typedef struct {
    const RutaContenido *r;
    Matriz ml;
    atomic_int *valido;
} TrazoValidacion;

static inline Punto seg_fin(const Segmento *s) {
    return s->tipo == SEG_CURVA ? s->p2 : s->p0;
}

// Valida una franja [lo, hi) de segmentos rectos (incluidas Bézier colineales).
static void trazo_validar_franja(void *ctx, int i, int n) {
    TrazoValidacion *t = (TrazoValidacion *)ctx;
    size_t lo = (size_t)i * t->r->n / (size_t)n;
    size_t hi = (size_t)(i + 1) * t->r->n / (size_t)n;
    for (size_t k = lo; k < hi; k++) {
        const Segmento *s = &t->r->seg[k];
        if (s->tipo == SEG_CURVA) {
            Punto prev = k == 0 ? t->r->seg[0].p0 : seg_fin(&t->r->seg[k - 1]);
            if (!curva_es_recta(prev, s->p0, s->p1, s->p2)) {
                atomic_store_explicit(t->valido, 0, memory_order_relaxed);
                return;
            }
        }
    }
}

typedef struct {
    float *cov;
    uint8_t *dest;
    int paso;
    int w, h, x0, y0;
    const RutaContenido *r;
    Matriz ml;
    double mitad;
    float cr, cg, cb, ca;
    const ClipMascara *cm;
} TrazoBanda;

// Acumula y compone una franja de filas: cada franja escribe filas distintas de
// cov y del destino, así que los hilos nunca comparten píxel.
static void trazo_banda(void *ctx, int i, int n) {
    TrazoBanda *t = (TrazoBanda *)ctx;
    int ry0 = (int)(((long)i * t->h) / n);
    int ry1 = (int)(((long)(i + 1) * t->h) / n);
    int sh = ry1 - ry0;
    if (sh <= 0) return;
    double ylo = (double)(t->y0 + ry0), yhi = (double)(t->y0 + ry1);
    float *cv = t->cov + (size_t)ry0 * (size_t)t->w;
    double pad = t->mitad + 0.5;
    for (size_t k = 0; k < t->r->n; k++) {
        const Segmento *s = &t->r->seg[k];
        if (s->tipo == SEG_MOVER) continue;
        Punto prev = k == 0 ? t->r->seg[0].p0 : seg_fin(&t->r->seg[k - 1]);
        Punto a = punto_lienzo(t->ml, prev);
        Punto b = punto_lienzo(t->ml, seg_fin(s));
        double vy0 = fmin(a.y, b.y) - pad;
        double vy1 = fmax(a.y, b.y) + pad;
        if (!(vy0 < yhi) || !(vy1 > ylo)) continue;
        acumula_segmento_delgado(cv, t->w, sh, t->x0, t->y0 + ry0,
                                 a.x, a.y, b.x, b.y, t->mitad);
    }
    if (!(t->ca > 0.0f)) return;
    const ClipMascara *cm = t->cm;
    for (int py = ry0; py < ry1; py++) {
        const float *fila = t->cov + (size_t)py * (size_t)t->w;
        uint8_t *df = t->dest + (size_t)(t->y0 + py) * (size_t)t->paso + (size_t)t->x0 * 4u;
        int dy_abs = t->y0 + py;
        const uint8_t *m_row = (cm && cm->alfa && dy_abs >= cm->y0 && dy_abs < cm->y0 + cm->h)
                                   ? cm->alfa + (size_t)(dy_abs - cm->y0) * (size_t)cm->w
                                   : NULL;
        for (int px = 0; px < t->w; px++) {
            float cvv = fila[px];
            if (!(cvv > 0.0f)) continue;
            float ma = 1.0f;
            if (cm && cm->alfa) {
                int dx_abs = t->x0 + px;
                if (!m_row || dx_abs < cm->x0 || dx_abs >= cm->x0 + cm->w) continue;
                uint8_t mv = m_row[dx_abs - cm->x0];
                if (!mv) continue;
                ma = (float)mv * (1.0f / 255.0f);
            }
            float a = (cvv > 1.0f ? 1.0f : cvv) * t->ca * ma;
            if (a > 1.0f) a = 1.0f;
            float ic = 1.0f - a;
            uint8_t *q = df + (size_t)px * 4u;
            q[0] = (uint8_t)(a * t->cr * 255.0f + ic * q[0] + 0.5f);
            q[1] = (uint8_t)(a * t->cg * 255.0f + ic * q[1] + 0.5f);
            q[2] = (uint8_t)(a * t->cb * 255.0f + ic * q[2] + 0.5f);
            q[3] = (uint8_t)(a * 255.0f + ic * q[3] + 0.5f);
        }
    }
}

typedef struct {
    float *covs;
    size_t npix;
    int w, h, x0, y0;
    const RutaContenido *r;
    Matriz ml;
    double mitad;
    atomic_int *valido;
} TrazoAcum;

// Acumula y valida a la vez una franja de segmentos en su propio búfer de
// cobertura: cada hilo escribe solo su trozo de covs, así que no comparten
// píxel. Admite segmentos alineados y rotados.
static void trazo_acum_franja(void *ctx, int i, int n) {
    TrazoAcum *t = (TrazoAcum *)ctx;
    size_t lo = (size_t)i * t->r->n / (size_t)n;
    size_t hi = (size_t)(i + 1) * t->r->n / (size_t)n;
    float *cv = t->covs + (size_t)i * t->npix;
    for (size_t k = lo; k < hi; k++) {
        // Si otro hilo ya tumbó la validación, esta franja deja de acumular.
        if (((k - lo) & 1023u) == 0u &&
            !atomic_load_explicit(t->valido, memory_order_relaxed))
            return;
        const Segmento *s = &t->r->seg[k];
        if (s->tipo == SEG_CURVA) {
            Punto prev = k == 0 ? t->r->seg[0].p0 : seg_fin(&t->r->seg[k - 1]);
            if (!curva_es_recta(prev, s->p0, s->p1, s->p2)) {
                atomic_store_explicit(t->valido, 0, memory_order_relaxed);
                return;
            }
        }
        if (s->tipo == SEG_MOVER) continue;
        Punto prev = k == 0 ? t->r->seg[0].p0 : seg_fin(&t->r->seg[k - 1]);
        Punto a = punto_lienzo(t->ml, prev);
        Punto b = punto_lienzo(t->ml, seg_fin(s));
        acumula_segmento_delgado(cv, t->w, t->h, t->x0, t->y0,
                                 a.x, a.y, b.x, b.y, t->mitad);
    }
}

typedef struct {
    const float *covs;
    size_t npix;
    int n_h;
    uint8_t *dest;
    int paso, w, h, x0, y0;
    float cr, cg, cb, ca;
    const ClipMascara *cm;
} TrazoMezclar;

// Suma los búferes de la primera pasada y compone su franja de filas: cada hilo
// escribe filas distintas del destino, así que no comparten píxel.
static void trazo_mezclar_banda(void *ctx, int i, int n) {
    TrazoMezclar *t = (TrazoMezclar *)ctx;
    int ry0 = (int)(((long)i * t->h) / n);
    int ry1 = (int)(((long)(i + 1) * t->h) / n);
    const ClipMascara *cm = t->cm;
    for (int py = ry0; py < ry1; py++) {
        uint8_t *df = t->dest + (size_t)(t->y0 + py) * (size_t)t->paso + (size_t)t->x0 * 4u;
        size_t base = (size_t)py * (size_t)t->w;
        int dy_abs = t->y0 + py;
        const uint8_t *m_row = (cm && cm->alfa && dy_abs >= cm->y0 && dy_abs < cm->y0 + cm->h)
                                   ? cm->alfa + (size_t)(dy_abs - cm->y0) * (size_t)cm->w
                                   : NULL;
        for (int px = 0; px < t->w; px++) {
            float cvv = 0.0f;
            for (int q = 0; q < t->n_h; q++)
                cvv += t->covs[(size_t)q * t->npix + base + (size_t)px];
            if (!(cvv > 0.0f)) continue;
            float ma = 1.0f;
            if (cm && cm->alfa) {
                int dx_abs = t->x0 + px;
                if (!m_row || dx_abs < cm->x0 || dx_abs >= cm->x0 + cm->w) continue;
                uint8_t mv = m_row[dx_abs - cm->x0];
                if (!mv) continue;
                ma = (float)mv * (1.0f / 255.0f);
            }
            float a = (cvv > 1.0f ? 1.0f : cvv) * t->ca * ma;
            if (a > 1.0f) a = 1.0f;
            float ic = 1.0f - a;
            uint8_t *px8 = df + (size_t)px * 4u;
            px8[0] = (uint8_t)(a * t->cr * 255.0f + ic * px8[0] + 0.5f);
            px8[1] = (uint8_t)(a * t->cg * 255.0f + ic * px8[1] + 0.5f);
            px8[2] = (uint8_t)(a * t->cb * 255.0f + ic * px8[2] + 0.5f);
            px8[3] = (uint8_t)(a * 255.0f + ic * px8[3] + 0.5f);
        }
    }
}

static inline double norm_cero(double v) {
    return v == 0.0 ? 0.0 : v;
}

typedef struct {
    uint64_t k[4];
    uint8_t ocupado;
} SegDedupSlot;

static uint64_t seg_dedup_hash(const uint64_t k[4]) {
    uint64_t h = 0xcbf29ce484222325ull;
    for (int i = 0; i < 4; i++) {
        h ^= k[i];
        h *= 0x100000001b3ull;
    }
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ull;
    h ^= h >> 27;
    h *= 0x94d049bb133111ebull;
    h ^= h >> 31;
    return h;
}

static int trazar_delgado_recto(DispositivoAnacleto *d, Estado *e,
                               const RutaContenido *r, Color c, double grosor,
                               Rect area, const Clip *clip) {
    if (!d->destino || lienzo_formato(d->destino) != LIENZO_U8) return 0;
    if (r->n < 64) return 0;
    int clip_rect = clip_todo_rect_alineado(clip, e->ctm);
    double w_px = grosor * matriz_escala(e->ctm);
    if (!(w_px > 0.0) || w_px > 2.5) return 0;
    Matriz ml = matriz_lienzo(d, e);
    Rect dst_area = rect_pixeles(rect_interseca(
        rect_trasladar(area, -d->origen.x, -d->origen.y), rect_lienzo(d->destino)));
    if (rect_vacio_p(dst_area)) return 0;
    int x0 = (int)dst_area.x0, y0 = (int)dst_area.y0;
    int w = pixeles_de(dst_area.x1 - dst_area.x0);
    int h = pixeles_de(dst_area.y1 - dst_area.y0);
    if (w <= 0 || h <= 0 || (int64_t)w * h > 16777216) return 0;
    // Deduplicación de segmentos rectos idénticos (p. ej. trazo_repasado):
    // canoniza cada par no ordenado (p0, p1) usando bits exactos de double.
    Segmento *dedup_segs = NULL;
    RutaContenido r_dedup;
    const RutaContenido *r_uso = r;
    if (r->n <= (size_t)1048576u) {
        size_t ht_cap = 128u;
        while (ht_cap < r->n * 2u) ht_cap <<= 1;
        SegDedupSlot *ht = (SegDedupSlot *)a_calloc(ht_cap, sizeof *ht);
        Segmento *tmp_segs = (Segmento *)a_malloc(r->n * 2u * sizeof *tmp_segs);
        if (ht && tmp_segs) {
            size_t dn = 0;
            int tiene_dup = 0;
            int tiene_curva = 0;
            Punto prev_d = r->seg[0].p0;
            for (size_t i = 0; i < r->n; i++) {
                const Segmento *s = &r->seg[i];
                if (s->tipo == SEG_MOVER) {
                    prev_d = s->p0;
                    continue;
                }
                if (s->tipo == SEG_CURVA && !curva_es_recta(prev_d, s->p0, s->p1, s->p2)) {
                    tiene_curva = 1;
                    break;
                }
                Punto fin_d = seg_fin(s);
                Punto a = prev_d, b = fin_d;
                a.x = norm_cero(a.x);
                a.y = norm_cero(a.y);
                b.x = norm_cero(b.x);
                b.y = norm_cero(b.y);
                if (b.x < a.x || (b.x == a.x && b.y < a.y)) {
                    Punto t = a;
                    a = b;
                    b = t;
                }
                uint64_t key[4] = {bits_double(a.x), bits_double(a.y),
                                   bits_double(b.x), bits_double(b.y)};
                size_t idx = (size_t)(seg_dedup_hash(key) & (ht_cap - 1u));
                int dup = 0;
                for (;;) {
                    if (!ht[idx].ocupado) {
                        ht[idx].ocupado = 1;
                        memcpy(ht[idx].k, key, sizeof key);
                        break;
                    }
                    if (memcmp(ht[idx].k, key, sizeof key) == 0) {
                        dup = 1;
                        break;
                    }
                    idx = (idx + 1u) & (ht_cap - 1u);
                }
                if (dup) {
                    tiene_dup = 1;
                } else {
                    tmp_segs[dn++] = (Segmento){SEG_MOVER, prev_d, {0, 0}, {0, 0}};
                    tmp_segs[dn++] = (Segmento){SEG_LINEA, fin_d, {0, 0}, {0, 0}};
                }
                prev_d = fin_d;
            }
            free(ht);
            if (tiene_curva) {
                free(tmp_segs);
                return 0;
            }
            if (tiene_dup && dn > 0) {
                dedup_segs = tmp_segs;
                r_dedup = (RutaContenido){dedup_segs, dn, dn, r->caja};
                r_uso = &r_dedup;
            } else {
                free(tmp_segs);
                if (tiene_dup && dn == 0) return 1;
            }
        } else {
            free(ht);
            free(tmp_segs);
        }
    }
    int paralelo = r_uso->n >= 4096 && d->pool && pool_nucleos(d->pool) >= 2;
    ClipMascara *cm = NULL;
    if (!clip_rect) {
        int vacio = 0;
        cm = clip_mascara_obtener(d, e, clip, dst_area, &vacio);
        if (vacio) {
            free(dedup_segs);
            return 1;
        }
        if (!cm) {
            free(dedup_segs);
            return 0;
        }
    }
    float cr = c.r < 0.0f ? 0.0f : (c.r > 1.0f ? 1.0f : c.r);
    float cg = c.g < 0.0f ? 0.0f : (c.g > 1.0f ? 1.0f : c.g);
    float cb = c.b < 0.0f ? 0.0f : (c.b > 1.0f ? 1.0f : c.b);
    float ca = c.a < 0.0f ? 0.0f : (c.a > 1.0f ? 1.0f : c.a);
    uint8_t *dest = lienzo_datos(d->destino);
    int paso = lienzo_paso(d->destino);
    double mitad = w_px * 0.5;
    // Pase único: cada hilo valida y acumula su franja de segmentos en un búfer
    // propio y luego se suman y se componen por filas.
    if (paralelo && (size_t)w * (size_t)h <= 2097152u) {
        size_t npix = (size_t)w * (size_t)h;
        int n_h = pool_nucleos(d->pool);
        if (n_h > 16) n_h = 16;
        size_t max_h = (64u << 20) / (npix * sizeof(float));
        if ((size_t)n_h > max_h) n_h = (int)max_h;
        if (n_h >= 2 && (size_t)n_h <= SIZE_MAX / npix &&
            (size_t)n_h * npix <= SIZE_MAX / sizeof(float)) {
            float *covs = (float *)a_calloc((size_t)n_h * npix, sizeof *covs);
            if (covs) {
                atomic_int valido;
                atomic_init(&valido, 1);
                TrazoAcum ta = {covs, npix, w, h, x0, y0, r_uso, ml, mitad, &valido};
                pool_paralelo(d->pool, trazo_acum_franja, &ta, n_h);
                if (!atomic_load_explicit(&valido, memory_order_relaxed)) {
                    free(covs);
                    clip_mascara_unref(cm);
                    free(dedup_segs);
                    return 0;
                }
                if (ca > 0.0f) {
                    TrazoMezclar tm = {covs, npix, n_h, dest, paso, w, h,
                                       x0,   y0,   cr,  cg,   cb,   ca, cm};
                    int n_b = n_h < h ? n_h : h;
                    pool_paralelo(d->pool, trazo_mezclar_banda, &tm, n_b);
                }
                free(covs);
                clip_mascara_unref(cm);
                free(dedup_segs);
                marcar_sucio(d, area);
                return 1;
            }
        }
    }
    // Primer pase: solo segmentos rectos (sin curvas).
    if (paralelo) {
        atomic_int valido;
        atomic_init(&valido, 1);
        TrazoValidacion tv = {r_uso, ml, &valido};
        int n_h = pool_nucleos(d->pool);
        if (n_h > 16) n_h = 16;
        pool_paralelo(d->pool, trazo_validar_franja, &tv, n_h);
        if (!atomic_load_explicit(&valido, memory_order_relaxed)) {
            clip_mascara_unref(cm);
            free(dedup_segs);
            return 0;
        }
    } else if (!dedup_segs) {
        Punto prev = r_uso->seg[0].p0;
        for (size_t i = 0; i < r_uso->n; i++) {
            const Segmento *s = &r_uso->seg[i];
            if (s->tipo == SEG_CURVA && !curva_es_recta(prev, s->p0, s->p1, s->p2)) {
                clip_mascara_unref(cm);
                return 0;
            }
            prev = seg_fin(s);
        }
    }
    // Segundo pase: cada segmento es una banda de grosor w_px centrada en él.
    if (paralelo && h >= 64) {
        float *cov = (float *)a_calloc((size_t)w * (size_t)h, sizeof *cov);
        if (!cov) {
            clip_mascara_unref(cm);
            free(dedup_segs);
            return 0;
        }
        TrazoBanda tb = {cov, dest, paso, w, h, x0, y0, r_uso, ml, mitad, cr, cg, cb, ca, cm};
        int n_b = pool_nucleos(d->pool);
        if (n_b > 16) n_b = 16;
        if (n_b > h) n_b = h;
        pool_paralelo(d->pool, trazo_banda, &tb, n_b);
        free(cov);
        clip_mascara_unref(cm);
        free(dedup_segs);
        marcar_sucio(d, area);
        return 1;
    }
    float *cov = (float *)a_calloc((size_t)w * (size_t)h, sizeof *cov);
    if (!cov) {
        clip_mascara_unref(cm);
        free(dedup_segs);
        return 0;
    }
    Punto prev = r_uso->seg[0].p0;
    for (size_t i = 0; i < r_uso->n; i++) {
        const Segmento *s = &r_uso->seg[i];
        if (s->tipo == SEG_MOVER) {
            prev = s->p0;
            continue;
        }
        Punto a = punto_lienzo(ml, prev);
        Punto fin = seg_fin(s);
        Punto b = punto_lienzo(ml, fin);
        acumula_segmento_delgado(cov, w, h, x0, y0, a.x, a.y, b.x, b.y, mitad);
        prev = fin;
    }
    if (ca > 0.0f) {
        for (int py = 0; py < h; py++) {
            const float *fila = cov + (size_t)py * (size_t)w;
            uint8_t *df = dest + (size_t)(y0 + py) * (size_t)paso + (size_t)x0 * 4u;
            int dy_abs = y0 + py;
            const uint8_t *m_row = (cm && cm->alfa && dy_abs >= cm->y0 && dy_abs < cm->y0 + cm->h)
                                       ? cm->alfa + (size_t)(dy_abs - cm->y0) * (size_t)cm->w
                                       : NULL;
            for (int px = 0; px < w; px++) {
                float cv = fila[px];
                if (!(cv > 0.0f)) continue;
                float ma = 1.0f;
                if (cm && cm->alfa) {
                    int dx_abs = x0 + px;
                    if (!m_row || dx_abs < cm->x0 || dx_abs >= cm->x0 + cm->w) continue;
                    uint8_t mv = m_row[dx_abs - cm->x0];
                    if (!mv) continue;
                    ma = (float)mv * (1.0f / 255.0f);
                }
                float a = (cv > 1.0f ? 1.0f : cv) * ca * ma;
                if (a > 1.0f) a = 1.0f;
                float ic = 1.0f - a;
                uint8_t *q = df + (size_t)px * 4u;
                q[0] = (uint8_t)(a * cr * 255.0f + ic * q[0] + 0.5f);
                q[1] = (uint8_t)(a * cg * 255.0f + ic * q[1] + 0.5f);
                q[2] = (uint8_t)(a * cb * 255.0f + ic * q[2] + 0.5f);
                q[3] = (uint8_t)(a * 255.0f + ic * q[3] + 0.5f);
            }
        }
    }
    free(cov);
    clip_mascara_unref(cm);
    free(dedup_segs);
    marcar_sucio(d, area);
    return 1;
}

static int trazar_guion_micro(DispositivoAnacleto *d, Estado *e, const RutaContenido *r,
                              Color c, double grosor, int extremo, const double *guion,
                              int n_guion, Rect area, const Clip *clip, int clip_rect) {
    if (n_guion <= 0 || !r || r->n != 2 ||
        r->seg[0].tipo != SEG_MOVER || r->seg[1].tipo != SEG_LINEA ||
        extremo != EXTREMO_RECTO ||
        !d->destino || lienzo_formato(d->destino) != LIENZO_U8)
        return 0;

    double esc = matriz_escala(e->ctm);
    if (!isfinite(esc) || !(esc > 0.0)) return 0;
    double total = 0.0, encendido = 0.0;
    for (int i = 0; i < n_guion; i++) {
        double v = guion[i];
        if (!isfinite(v) || v < 0.0) return 0;
        total += v;
        if ((i & 1) == 0) encendido += v;
    }
    // ISO 32000-1 §8.4.3.6: un patrón de longitud impar se repite dos veces
    // ([a b c a b c]), por lo que su periodo real es 2*total y su proporción
    // pintada es siempre 0.5. Umbral estricto (< 0.25 px) para no emborronar
    // guiones visibles.
    double periodo_px = ((n_guion & 1) ? 2.0 * total : total) * esc;
    if (!(periodo_px > 0.0 && periodo_px < 0.25)) return 0;
    double duty = (n_guion & 1) ? 0.5 : (encendido / total);
    if (duty > 1.0) duty = 1.0;
    if (duty < 0.0) duty = 0.0;
    float eff_op = c.a * (float)duty;
    if (eff_op <= 0.0f) return 1;
    if (eff_op > 1.0f) eff_op = 1.0f;

    Matriz ml = matriz_lienzo(d, e);
    Punto p0 = punto_lienzo(ml, r->seg[0].p0);
    Punto p1 = punto_lienzo(ml, r->seg[1].p0);
    if (!isfinite(p0.x) || !isfinite(p0.y) || !isfinite(p1.x) || !isfinite(p1.y))
        return 0;
    double dx = p1.x - p0.x, dy = p1.y - p0.y;
    double len = hypot(dx, dy);
    if (!(len > 0.0) || !isfinite(len)) return 0;
    if (len < 4.0 * periodo_px) return 0;
    double ux = dx / len, uy = dy / len;
    if (uy < -1e-9 || (fabs(uy) <= 1e-9 && ux < 0.0)) {
        Punto tmp = p0;
        p0 = p1;
        p1 = tmp;
        ux = -ux;
        uy = -uy;
    }
    double nx = -uy, ny = ux;
    double mitad = (grosor > 0.0 ? grosor : 1.0) * esc * 0.5;
    if (!(mitad > 0.0) || !isfinite(mitad)) return 0;
    double s_center = nx * p0.x + ny * p0.y;
    double w_band = 2.0 * mitad;

    int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
    if (lw <= 0 || lh <= 0 || (size_t)lw * (size_t)lh > 16777216u) return 0;

    Rect local = rect_interseca(rect_trasladar(area, -d->origen.x, -d->origen.y),
                                rect_lienzo(d->destino));
    if (rect_vacio_p(local)) return 1;

    // Si hay recorte arbitrario (W/W*, p. ej. agujero en figuras.py), obtener
    // o reutilizar su máscara alfa de 8 bits para aplicarla al volcar.
    ClipMascara *cm_nuevo = NULL;
    int clip_ok_mismo = 0;
    if (clip_rect) {
        clip_ok_mismo = (d->guion_clip_mask == NULL);
    } else {
        if (d->guion_activo && d->guion_clip_mask &&
            clip_mascara_coincide(d->guion_clip_mask, clip, ml)) {
            int lx0 = (int)floor(local.x0), ly0 = (int)floor(local.y0);
            int lx1 = (int)ceil(local.x1), ly1 = (int)ceil(local.y1);
            if (lx0 >= d->guion_clip_mask->x0 && ly0 >= d->guion_clip_mask->y0 &&
                lx1 <= d->guion_clip_mask->x0 + d->guion_clip_mask->w &&
                ly1 <= d->guion_clip_mask->y0 + d->guion_clip_mask->h) {
                clip_ok_mismo = 1;
            }
        }
        if (!clip_ok_mismo) {
            Rect clip_area = rect_pixeles(rect_interseca(
                rect_trasladar(recorte_operacion(d, e, clip), -d->origen.x, -d->origen.y),
                rect_lienzo(d->destino)));
            if (rect_vacio_p(clip_area)) return 1;
            int vacio = 0;
            cm_nuevo = clip_mascara_obtener(d, e, clip, clip_area, &vacio);
            if (vacio) return 1;
            if (!cm_nuevo) return 0;
        }
    }

    int slot = 0;
    int coincide = clip_ok_mismo && d->guion_activo && d->guion_destino == d->destino &&
                   d->guion_w == lw && d->guion_h == lh &&
                   fabsf(d->guion_color.r - c.r) < 1e-6f &&
                   fabsf(d->guion_color.g - c.g) < 1e-6f &&
                   fabsf(d->guion_color.b - c.b) < 1e-6f &&
                   fabs(ux - d->guion_ux) < 1e-5 && fabs(uy - d->guion_uy) < 1e-5 &&
                   fabs(mitad - d->guion_mitad) < 1e-3 * mitad;
    if (coincide) {
        double fslot = (s_center - d->guion_sbase) / w_band;
        if (!isfinite(fslot) || fabs(fslot) > 2048.0) {
            coincide = 0;
        } else {
            slot = (int)llround(fslot);
            if (fabs(fslot - (double)slot) >= 1e-3 || slot < -2048 || slot >= 2048) {
                coincide = 0;
            } else {
                unsigned bit = (unsigned)(slot + 2048);
                if (d->guion_bits[bit >> 6] & (UINT64_C(1) << (bit & 63u)))
                    coincide = 0;
            }
        }
    }
    if (!coincide) {
        if (!clip_rect && !cm_nuevo) {
            // Reutilizar la máscara ya en d->guion_clip_mask antes de vaciar.
            cm_nuevo = d->guion_clip_mask;
            if (cm_nuevo) cm_nuevo->refs++;
        }
        guion_flush(d);
        size_t need = (size_t)lw * (size_t)lh;
        if (d->guion_acc_cap < need) {
            float *na = a_calloc(need, sizeof(float));
            if (!na) {
                clip_mascara_unref(cm_nuevo);
                return 0;
            }
            free(d->guion_acc);
            d->guion_acc = na;
            d->guion_acc_cap = need;
        }
        d->guion_activo = 1;
        d->guion_destino = d->destino;
        d->guion_clip_mask = cm_nuevo;
        cm_nuevo = NULL;
        d->guion_color = c;
        d->guion_ux = ux;
        d->guion_uy = uy;
        d->guion_nx = nx;
        d->guion_ny = ny;
        d->guion_mitad = mitad;
        d->guion_sbase = s_center;
        d->guion_w = lw;
        d->guion_h = lh;
        d->guion_y0 = lh;
        d->guion_y1 = -1;
        memset(d->guion_bits, 0, sizeof d->guion_bits);
        slot = 0;
    } else if (cm_nuevo) {
        clip_mascara_unref(cm_nuevo);
        cm_nuevo = NULL;
    }
    {
        unsigned bit = (unsigned)(slot + 2048);
        d->guion_bits[bit >> 6] |= (UINT64_C(1) << (bit & 63u));
    }

    int c0 = (int)floor(local.x0), c1 = (int)ceil(local.x1) - 1;
    int r0 = (int)floor(local.y0), r1 = (int)ceil(local.y1);
    if (c0 < 0) c0 = 0;
    if (c1 >= lw) c1 = lw - 1;
    if (r0 < 0) r0 = 0;
    if (r1 > lh) r1 = lh;
    if (r0 >= r1 || c0 > c1) return 1;

    double k0_c = -(ux * p0.x + uy * p0.y);
    double k3_c = mitad - (nx * p0.x + ny * p0.y);
    double ex = fabs(nx) * mitad, ey = fabs(ny) * mitad;
    double bx0 = (p0.x < p1.x ? p0.x : p1.x) - ex;
    double bx1 = (p0.x > p1.x ? p0.x : p1.x) + ex;
    double by0 = (p0.y < p1.y ? p0.y : p1.y) - ey;
    double by1 = (p0.y > p1.y ? p0.y : p1.y) + ey;
    if (bx0 > (double)c0) c0 = (int)floor(bx0);
    if (bx1 < (double)(c1 + 1)) c1 = (int)ceil(bx1) - 1;
    if (by0 > (double)r0) r0 = (int)floor(by0);
    if (by1 < (double)r1) r1 = (int)ceil(by1);
    if (c0 < 0) c0 = 0;
    if (c1 >= lw) c1 = lw - 1;
    if (r0 < 0) r0 = 0;
    if (r1 > lh) r1 = lh;
    if (r0 >= r1 || c0 > c1) return 1;

    int tocado = 0;
    if (fabs(dy) < 1e-9 || fabs(dx) < 1e-9) {
        for (int y = r0; y < r1; y++) {
            double ov_y = fmin((double)(y + 1), by1) - fmax((double)y, by0);
            if (!(ov_y > 0.0)) continue;
            float cov_y = ov_y >= 1.0 ? 1.0f : (float)ov_y;
            int ix0 = (int)floor(bx0);
            int ix1 = (int)ceil(bx1) - 1;
            if (ix0 < c0) ix0 = c0;
            if (ix1 > c1) ix1 = c1;
            if (ix0 > ix1) continue;
            float *acc_row = d->guion_acc + (size_t)y * (size_t)lw;
            int fx0 = (int)ceil(bx0);
            int fx1 = (int)floor(bx1) - 1;
            int hay_lleno = (fx0 <= fx1);
            if (hay_lleno) {
                if (fx0 < ix0) fx0 = ix0;
                if (fx1 > ix1) fx1 = ix1;
                if (fx0 > fx1) hay_lleno = 0;
            }
            int fin = hay_lleno ? fx0 : ix1 + 1;
            for (int x = ix0; x < fin; x++) {
                double ov_x = fmin((double)(x + 1), bx1) - fmax((double)x, bx0);
                if (ov_x > 0.0) acc_row[x] += (float)ov_x * cov_y * eff_op;
            }
            if (hay_lleno) {
                float add = cov_y * eff_op;
                for (int x = fx0; x <= fx1; x++) acc_row[x] += add;
            }
            for (int x = fx1 + 1; hay_lleno && x <= ix1; x++) {
                double ov_x = fmin((double)(x + 1), bx1) - fmax((double)x, bx0);
                if (ov_x > 0.0) acc_row[x] += (float)ov_x * cov_y * eff_op;
            }
            tocado = 1;
        }
    } else if (fabs(ux) > 1e-6 && fabs(nx) > 1e-6) {
        static const double SUB4[4] = {-0.375, -0.125, 0.125, 0.375};
        double inv_ux = 1.0 / ux, inv_nx = 1.0 / nx;
        double reach_u = 0.5 * (fabs(ux) + fabs(uy));
        double reach_n = 0.5 * (fabs(nx) + fabs(ny));
        double py0 = (double)r0 + 0.5;
        double k0_r = uy * py0 + k0_c;
        double k3_r = ny * py0 + k3_c;
        double xc0 = (-reach_u - k0_r) * inv_ux;
        double xc1 = (len + reach_u - k0_r) * inv_ux;
        double xs0 = (-reach_n - k3_r) * inv_nx;
        double xs1 = (w_band + reach_n - k3_r) * inv_nx;
        double cap_l = ux > 0.0 ? xc0 : xc1;
        double cap_r = ux > 0.0 ? xc1 : xc0;
        double side_l = nx > 0.0 ? xs0 : xs1;
        double side_r = nx > 0.0 ? xs1 : xs0;
        double d_cap = -uy * inv_ux;
        double d_side = -ny * inv_nx;
        double pad_cap = 2.0 * reach_u * fabs(inv_ux);
        double pad_side = 2.0 * reach_n * fabs(inv_nx);
        double cxmin = (double)c0 + 0.5, cxmax = (double)c1 + 0.5;
        for (int y = r0; y < r1; y++, cap_l += d_cap, cap_r += d_cap,
                                     side_l += d_side, side_r += d_side,
                                     k0_r += uy, k3_r += ny) {
            double xl = cap_l > side_l ? cap_l : side_l;
            double xr = cap_r < side_r ? cap_r : side_r;
            if (xl > xr) continue;
            if (xl < cxmin) xl = cxmin;
            if (xr > cxmax) xr = cxmax;
            if (xl > xr) continue;
            int ix0 = (int)ceil(xl - 0.5);
            int ix1 = (int)floor(xr - 0.5);
            if (ix0 < c0) ix0 = c0;
            if (ix1 > c1) ix1 = c1;
            if (ix0 > ix1) continue;
            double fl = fmax(cap_l + pad_cap, side_l + pad_side);
            double fr = fmin(cap_r - pad_cap, side_r - pad_side);
            int fx0 = ix1 + 1, fx1 = ix0 - 1;
            int hay_lleno = fl <= fr;
            if (hay_lleno) {
                fx0 = (int)ceil(fl - 0.5);
                fx1 = (int)floor(fr - 0.5);
                if (fx0 < ix0) fx0 = ix0;
                if (fx1 > ix1) fx1 = ix1;
                if (fx0 > fx1) hay_lleno = 0;
            }
            float *acc_row = d->guion_acc + (size_t)y * (size_t)lw;
            int fin = hay_lleno ? fx0 : ix1 + 1;
            for (int x = ix0; x < fin; x++) {
                double px = (double)x + 0.5;
                double v0c = ux * px + k0_r;
                double v3c = nx * px + k3_r;
                int hits = 0;
                for (int sj = 0; sj < 4; sj++) {
                    double sy_off = SUB4[sj];
                    double u_y = v0c + uy * sy_off;
                    double n_y = v3c + ny * sy_off;
                    for (int si = 0; si < 4; si++) {
                        double sx_off = SUB4[si];
                        double uu = u_y + ux * sx_off;
                        double nn = n_y + nx * sx_off;
                        if (uu >= 0.0 && uu <= len && nn >= 0.0 && nn <= w_band) hits++;
                    }
                }
                if (hits > 0) acc_row[x] += ((float)hits * (1.0f / 16.0f)) * eff_op;
            }
            for (int x = fx0; hay_lleno && x <= fx1; x++) acc_row[x] += eff_op;
            for (int x = fx1 + 1; hay_lleno && x <= ix1; x++) {
                double px = (double)x + 0.5;
                double v0c = ux * px + k0_r;
                double v3c = nx * px + k3_r;
                int hits = 0;
                for (int sj = 0; sj < 4; sj++) {
                    double sy_off = SUB4[sj];
                    double u_y = v0c + uy * sy_off;
                    double n_y = v3c + ny * sy_off;
                    for (int si = 0; si < 4; si++) {
                        double sx_off = SUB4[si];
                        double uu = u_y + ux * sx_off;
                        double nn = n_y + nx * sx_off;
                        if (uu >= 0.0 && uu <= len && nn >= 0.0 && nn <= w_band) hits++;
                    }
                }
                if (hits > 0) acc_row[x] += ((float)hits * (1.0f / 16.0f)) * eff_op;
            }
            tocado = 1;
        }
    } else {
        return 0;
    }
    if (tocado) {
        if (r0 < d->guion_y0) d->guion_y0 = r0;
        if (r1 - 1 > d->guion_y1) d->guion_y1 = r1 - 1;
        marcar_sucio(d, area);
    }
    return 1;
}

typedef struct {
    const RutaContenido *r;
    Color color;
    double opacidad;
    double grosor;
    int extremo, union_;
    double inglete;
    const double *guion;
    int n_guion;
    double fase;
} OpTrazarCtx;

static void trazar(void *base, const RutaContenido *r, Color color, double opacidad,
                   double grosor, int extremo, int union_, double inglete,
                   const double *guion, int n_guion, double fase, const Clip *clip);

static void op_trazar_cb(DispositivoAnacleto *d, void *ctx) {
    const OpTrazarCtx *o = (const OpTrazarCtx *)ctx;
    trazar(d, o->r, o->color, o->opacidad, o->grosor, o->extremo, o->union_,
           o->inglete, o->guion, o->n_guion, o->fase, NULL);
}

static void trazar_simple_emitir(DispositivoAnacleto *d, const RutaContenido *r,
                                 Matriz ctm, Rect clip_box, Rect area,
                                 Color c, double grosor, int extremo) {
    (void)clip_box;
    if (!d || !d->destino || !r) return;
    Ruta *ruta = ruta_raster_de(r);
    if (!ruta) return;
    marcar_sucio(d, area);
    Matriz ml = matriz_mul(ctm, traslacion(-d->origen.x, -d->origen.y));
    grosor = grosor_hairline_tex(d, grosor, ml);
    Pintor *p = pincel_preparar(d, ml, c, grosor, NULL, 0, 0.0,
                               rect_trasladar(area, -d->origen.x, -d->origen.y));
    if (p) {
        pintor_extremo(p, (TipoExtremo)extremo);
        pintor_union(p, UNION_MITER);
        pintor_limite_miter(p, 10.0);
        pintor_trazar(p, ruta);
    }
    ruta_libre(ruta);
}

static void trazar(void *base, const RutaContenido *r, Color color, double opacidad,
                   double grosor, int extremo, int union_, double inglete,
                   const double *guion, int n_guion, double fase, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->saltar) return;  // contenido de una textura ya dibujada
    Estado *e = estado_actual(d);
    if (!d->destino || !r) return;
    if (!d->en_cmyk_op && d->n_grupos > 0 &&
        d->grupos[d->n_grupos - 1].es_cmyk && d->grupos[d->n_grupos - 1].cmyka) {
        int cw = d->grupos[d->n_grupos - 1].cmyk_w;
        int ch = d->grupos[d->n_grupos - 1].cmyk_h;
        Lienzo *orig_dst = d->destino;
        Pintor *orig_p = d->pincel;
        Lienzo *orig_pl = d->pincel_lienzo;
        Rect orig_sucio = d->sucio;
        Pintor *tmp_p = NULL;
        Lienzo *tmp = lienzo_tomar(d, cw, ch, &tmp_p);
        if (tmp) {
            circ_flush(d);
            d->destino = tmp;
            d->pincel = tmp_p;
            d->pincel_lienzo = tmp_p ? tmp : NULL;
            d->sucio = rect_vacio();
            d->en_cmyk_op = 1;
            trazar(base, r, color, opacidad, grosor, extremo, union_, inglete,
                   guion, n_guion, fase, clip);
            circ_flush(d);
            d->en_cmyk_op = 0;
            Rect s_tmp = d->sucio;
            LienzoTrans tmp_t;
            if (lienzo_trans_de(tmp, &tmp_t)) {
                GrupoTrans *pg = &d->grupos[d->n_grupos - 1];
                if (pg->es_cmyk && pg->cmyka) {
                    tmp_t.ancho = cw;
                    tmp_t.alto = ch;
                    trans_componer_cmyk(pg->cmyka, cw, ch, &tmp_t, 0, 0,
                                        TRANS_NORMAL, 1.0f, NULL);
                }
            }
            Pintor *tmp_p_fin = d->pincel;
            d->destino = orig_dst;
            d->pincel = orig_p;
            d->pincel_lienzo = orig_pl;
            d->sucio = rect_union(orig_sucio, s_tmp);
            lienzo_devolver(d, tmp, s_tmp, tmp_p_fin);
            return;
        }
    }
    e->toco_lienzo = 1;
    if (d->celda.sin_color_activo) color = d->celda.color_base;
    int en_ko = ko_activo(d);
    int en_ras = rastreo_activo(d);
    int aislar_el = en_ko || en_ras;
    // Fusión exacta de trazos rectos consecutivos idénticos translúcidos sin
    // guiones: 1 - prod(1 - a_i). Evita decenas de miles de rasterizados
    // completos de la página (p. ej. trazos_anchos).
    if (!aislar_el && r->n == 2 && r->seg[0].tipo == SEG_MOVER &&
        r->seg[1].tipo == SEG_LINEA && n_guion == 0 &&
        d->destino && lienzo_formato(d->destino) == LIENZO_U8 &&
        !d->circ_activo && !d->punto_activo && !d->guion_activo && !d->im_sub_activo &&
        clip_todo_rect_alineado(clip, e->ctm)) {
        Color c_rep = color_con_alfa(color, opacidad);
        if (c_rep.a > 0.0f && c_rep.a < 0.999f) {
            Color c_base_rep = color.a > 0.0f
                                   ? (Color){color.r / color.a, color.g / color.a,
                                             color.b / color.a, 1.0f}
                                   : (Color){0.0f, 0.0f, 0.0f, 1.0f};
            double margen_r = grosor * matriz_escala(e->ctm) * 0.5 *
                              (extremo == EXTREMO_CUADRADO ? 1.5 : 1.0) + 2.0;
            Rect caja_r = caja_transformada(r->caja, e->ctm);
            if (!rect_vacio_p(caja_r)) {
                caja_r = (Rect){caja_r.x0 - margen_r, caja_r.y0 - margen_r,
                                caja_r.x1 + margen_r, caja_r.y1 + margen_r};
                Rect clip_r = recorte_operacion(d, e, clip);
                Rect area_r = rect_interseca(caja_r, clip_r);
                if (!rect_vacio_p(area_r)) {
                    int igual = d->trazo_rep_activo &&
                                d->trazo_rep_destino == d->destino &&
                                d->trazo_rep_origen.x == d->origen.x &&
                                d->trazo_rep_origen.y == d->origen.y &&
                                d->trazo_rep_extremo == extremo &&
                                bits_double(d->trazo_rep_grosor) == bits_double(grosor) &&
                                bits_double(d->trazo_rep_p0.x) == bits_double(r->seg[0].p0.x) &&
                                bits_double(d->trazo_rep_p0.y) == bits_double(r->seg[0].p0.y) &&
                                bits_double(d->trazo_rep_p1.x) == bits_double(r->seg[1].p0.x) &&
                                bits_double(d->trazo_rep_p1.y) == bits_double(r->seg[1].p0.y) &&
                                bits_double(d->trazo_rep_clip.x0) == bits_double(clip_r.x0) &&
                                bits_double(d->trazo_rep_clip.y0) == bits_double(clip_r.y0) &&
                                bits_double(d->trazo_rep_clip.x1) == bits_double(clip_r.x1) &&
                                bits_double(d->trazo_rep_clip.y1) == bits_double(clip_r.y1) &&
                                matriz_exacta_igual(d->trazo_rep_ctm, e->ctm) &&
                                fabsf(d->trazo_rep_color.r - c_base_rep.r) < 1e-6f &&
                                fabsf(d->trazo_rep_color.g - c_base_rep.g) < 1e-6f &&
                                fabsf(d->trazo_rep_color.b - c_base_rep.b) < 1e-6f;
                    if (igual) {
                        d->trazo_rep_uno_menos_a *= (1.0 - (double)c_rep.a);
                        return;
                    }
                    trazo_rep_flush(d);
                    d->trazo_rep_activo = 1;
                    d->trazo_rep_destino = d->destino;
                    d->trazo_rep_origen = d->origen;
                    d->trazo_rep_clip = clip_r;
                    d->trazo_rep_area = area_r;
                    d->trazo_rep_ctm = e->ctm;
                    d->trazo_rep_p0 = r->seg[0].p0;
                    d->trazo_rep_p1 = r->seg[1].p0;
                    d->trazo_rep_color = c_base_rep;
                    d->trazo_rep_grosor = grosor;
                    d->trazo_rep_extremo = extremo;
                    d->trazo_rep_uno_menos_a = 1.0 - (double)c_rep.a;
                    return;
                }
            }
        }
    }
    trazo_rep_flush(d);
    if (d->im_sub_activo) im_sub_flush(d);
    if (!aislar_el && r->n == 2 && r->seg[0].tipo == SEG_MOVER && r->seg[1].tipo == SEG_LINEA &&
        n_guion == 0 && opacidad * color.a >= 0.999 &&
        d->origen.x == 0.0 && d->origen.y == 0.0 &&
        lienzo_formato(d->destino) == LIENZO_U8) {
        Punto p0 = punto_lienzo(e->ctm, r->seg[0].p0);
        Punto p1 = punto_lienzo(e->ctm, r->seg[1].p0);
        double sdx = p1.x - p0.x, sdy = p1.y - p0.y;
        double slen2 = sdx * sdx + sdy * sdy;
        int es_punto = (r->seg[0].p0.x == r->seg[1].p0.x &&
                        r->seg[0].p0.y == r->seg[1].p0.y);
        if (es_punto && extremo != EXTREMO_REDONDO) return;  // ISO 32000-1 §8.4.3.3
        if (extremo == EXTREMO_REDONDO && isfinite(slen2) && slen2 <= 4.0) {
            int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
            double esc = matriz_escala(e->ctm);
            double rad = (grosor > 0.0 ? grosor : 1.0) * esc * 0.5;
            if (isfinite(rad) && rad > 0.0 && rad <= 4.0 &&
                lw > 0 && lh > 0 && lw <= 4096 && lh <= 4096 &&
                isfinite(p0.x) && isfinite(p0.y) && isfinite(p1.x) && isfinite(p1.y)) {
                Rect cbox = rect_interseca(recorte_operacion(d, e, clip),
                                           rect_lienzo(d->destino));
                if (rect_vacio_p(cbox)) return;
                int clip_rect = clip_todo_rect_alineado(clip, e->ctm);
                Color c = color_con_alfa(color, opacidad);
                uint32_t rgba = color_a_rgba8(c);
                int st = punto_asegurar(d, e, clip, lw, lh, rgba, cbox, clip_rect);
                if (st < 0) return;
                if (st > 0) {
                    double r2 = rad * rad;
                    double minx = fmin(p0.x, p1.x) - rad, maxx = fmax(p0.x, p1.x) + rad;
                    double miny = fmin(p0.y, p1.y) - rad, maxy = fmax(p0.y, p1.y) + rad;
                    int ix0 = (int)floor(minx), ix1 = (int)floor(maxx);
                    int iy0 = (int)floor(miny), iy1 = (int)floor(maxy);
                    int cx0 = (int)floor(cbox.x0), cx1 = (int)ceil(cbox.x1) - 1;
                    int cy0 = (int)floor(cbox.y0), cy1 = (int)ceil(cbox.y1) - 1;
                    if (ix0 < cx0) ix0 = cx0;
                    if (ix1 > cx1) ix1 = cx1;
                    if (iy0 < cy0) iy0 = cy0;
                    if (iy1 > cy1) iy1 = cy1;
                    if (ix0 < 0) ix0 = 0;
                    if (iy0 < 0) iy0 = 0;
                    if (ix1 >= lw) ix1 = lw - 1;
                    if (iy1 >= lh) iy1 = lh - 1;
                    double inv_slen2 = slen2 > 1e-12 ? 1.0 / slen2 : 0.0;
                    for (int iy = iy0; iy <= iy1; iy++) {
                        int clip_y = ((double)iy < cbox.y0 || (double)(iy + 1) > cbox.y1);
                        uint16_t *row = d->punto_mask + (size_t)iy * (size_t)lw;
                        int y_hit = 0;
                        for (int ix = ix0; ix <= ix1; ix++) {
                            int clip_xy = clip_y || ((double)ix < cbox.x0 ||
                                                     (double)(ix + 1) > cbox.x1);
                            uint16_t m = 0;
                            for (int j = 0; j < 4; j++) {
                                double sy = (double)iy + ((double)j + 0.5) * 0.25;
                                if (clip_xy && (sy < cbox.y0 || sy > cbox.y1)) continue;
                                double dy0 = sy - p0.y;
                                if (es_punto && dy0 * dy0 > r2) continue;
                                for (int k = 0; k < 4; k++) {
                                    double sx = (double)ix + ((double)k + 0.5) * 0.25;
                                    if (clip_xy && (sx < cbox.x0 || sx > cbox.x1)) continue;
                                    double d2;
                                    if (inv_slen2 == 0.0) {
                                        double dx0 = sx - p0.x;
                                        d2 = dx0 * dx0 + dy0 * dy0;
                                    } else {
                                        double t = ((sx - p0.x) * sdx + dy0 * sdy) * inv_slen2;
                                        if (t < 0.0) t = 0.0;
                                        else if (t > 1.0) t = 1.0;
                                        double qx = sx - (p0.x + t * sdx);
                                        double qy = sy - (p0.y + t * sdy);
                                        d2 = qx * qx + qy * qy;
                                    }
                                    if (d2 <= r2) m |= (uint16_t)(1u << (j * 4 + k));
                                }
                            }
                            if (m) {
                                row[ix] |= m;
                                y_hit = 1;
                            }
                        }
                        if (y_hit) {
                            if (iy < d->punto_y0) d->punto_y0 = iy;
                            if (iy > d->punto_y1) d->punto_y1 = iy;
                        }
                    }
                    return;
                }
            }
        }
    }
    if (d->circ_activo || d->punto_activo) circ_flush(d);
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;
    double lim_ing = (union_ == UNION_MITER && isfinite(inglete) && inglete > 1.0)
                         ? fmin(inglete, 1000.0)
                         : 1.0;
    if (extremo == EXTREMO_CUADRADO) lim_ing = fmax(lim_ing, 1.5);
    double g_eff = grosor_hairline_tex(d, grosor, matriz_lienzo(d, e));
    double margen = g_eff * matriz_escala(e->ctm) * 0.5 * lim_ing + 2.0;
    Rect caja = caja_transformada(r->caja, e->ctm);
    if (rect_vacio_p(caja)) return;
    caja = (Rect){caja.x0 - margen, caja.y0 - margen, caja.x1 + margen, caja.y1 + margen};
    Rect area = rect_interseca(caja, recorte_operacion(d, e, clip));
    if (rect_vacio_p(area)) return;
    Color c = color_con_alfa(color, opacidad);
    int clip_rect = clip_todo_rect_alineado(clip, e->ctm);
    double t0 = perfil_ahora();
    if (!aislar_el && d->destino && lienzo_formato(d->destino) == LIENZO_U8 &&
        trazar_guion_micro(d, e, r, c, grosor, extremo, guion, n_guion, area, clip, clip_rect)) {
        PERFIL(PERFIL_RASTERIZAR, perfil_ns_desde(t0));
        return;
    }
    if (!clip_rect || aislar_el) {
        guion_flush(d);
        float elem_op = c.a < 0.0f ? 0.0f : (c.a > 1.0f ? 1.0f : c.a);
        OpTrazarCtx o = {
            r,
            aislar_el ? (Color){color.r, color.g, color.b, 1.0f} : color,
            aislar_el ? 1.0 : opacidad,
            grosor, extremo, union_, inglete, guion, n_guion, fase,
        };
        operar_con_mascara_o_ko(d, e, clip, area, !clip_rect, en_ko, elem_op,
                                op_trazar_cb, &o);
        return;
    }
    guion_flush(d);
    if (n_guion == 0 && trazar_delgado_recto(d, e, r, c, g_eff, area, clip)) {
        PERFIL(PERFIL_RASTERIZAR, perfil_ns_desde(t0));
        return;
    }
    Ruta *ruta = ruta_raster_de(r);
    if (!ruta) return;
    marcar_sucio(d, area);
    // Caminos pequeños (p. ej. una línea discontinua de 2 segmentos en guiones o
    // un borde de 4 vértices en babel) no amortizan el despacho por bandas.
    int n = r->n <= 16 ? 1 : bandas_para(d, area, r->n);
    if (n <= 1) {
        Pintor *p = pincel_preparar(d, matriz_lienzo(d, e), c, grosor, guion, n_guion,
                                   fase, rect_trasladar(area, -d->origen.x, -d->origen.y));
        if (p) {
            pintor_extremo(p, (TipoExtremo)extremo);
            pintor_union(p, (TipoUnion)union_);
            pintor_limite_miter(p, inglete);
            pintor_trazar(p, ruta);
        }
    } else {
        TareaBanda t;
        memset(&t, 0, sizeof t);
        t.lienzo = d->destino;
        t.ruta = ruta;
        t.color = c;
        t.m = matriz_lienzo(d, e);
        t.recorte = rect_trasladar(area, -d->origen.x, -d->origen.y);
        t.alto_banda = (area.y1 - area.y0) / (double)n;
        t.grosor = g_eff;
        t.guion = guion;
        t.nguion = n_guion;
        t.fase = fase;
        t.extremo = extremo;
        t.union_ = union_;
        t.inglete = inglete;
        t.dev = d;
        pool_paralelo(d->pool, banda_trazar, &t, n);
    }
    PERFIL(PERFIL_RASTERIZAR, perfil_ns_desde(t0));
    ruta_libre(ruta);
}

// El intérprete avisa de cada recorte nuevo. El del /BBox de un Form llega
// justo antes de abrir su grupo: se guarda su forma normalizada (invariante de
// escala y traslación) para distinguir en la caché de texturas usos girados,
// torcidos o volteados, que una textura alineada no puede sustituir.
static void recortar(void *base, const RutaContenido *r, int regla) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d || d->saltar) return;
    if (d->n_estado > 0) estado_actual(d)->clip_agregado = 1;
    d->hay_recorte_forma = 0;
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;
    if (r) {
        Estado *e = estado_actual(d);
        Matriz ml = matriz_lienzo(d, e);
        double cx, cy, rad;
        if (ruta_es_circulo(r, ml, &cx, &cy, &rad)) {
            d->ult_circ_valido = 1;
            d->ult_circ_cx = cx;
            d->ult_circ_cy = cy;
            d->ult_circ_r = rad;
        } else if (!subcamino_es_rect_alineado(r->seg, r->n, e->ctm, NULL)) {
            int nv = ruta_a_poligono(r, ml, d->ult_poly_pts);
            if (nv >= 3) {
                d->ult_poly_valido = 1;
                d->ult_poly_n = nv;
                d->ult_poly_regla = regla ? REGLA_PAR : REGLA_NO_CERO;
            }
        }
    }
    if (!r || r->n < 4) return;
    Punto p0 = r->seg[0].p0, p1 = r->seg[1].p0, p3 = r->seg[3].p0;
    double ux = p1.x - p0.x, uy = p1.y - p0.y;
    double vx = p3.x - p0.x, vy = p3.y - p0.y;
    double lu = hypot(ux, uy);
    if (!(lu > 0)) return;
    d->recorte_forma[0] = ux / lu;
    d->recorte_forma[1] = uy / lu;
    d->recorte_forma[2] = vx / lu;
    d->recorte_forma[3] = vy / lu;
    d->recorte_caja = rect_union(rect_union((Rect){p0.x, p0.y, p0.x, p0.y},
                                           (Rect){p1.x, p1.y, p1.x, p1.y}),
                                rect_union((Rect){p3.x, p3.y, p3.x, p3.y},
                                           (Rect){p0.x + ux + vx, p0.y + uy + vy,
                                                  p0.x + ux + vx, p0.y + uy + vy}));
    d->hay_recorte_forma = 1;
}

// ------------------------------------------------------------------ fuentes

// Nombre de la codificación de una fuente simple, si la declara.
static const char *codificacion_de(const PdfObj *fuente_obj) {
    const PdfObj *enc = fuente_obj ? pdf_dict_get(fuente_obj, "Encoding") : NULL;
    if (!enc) return NULL;
    if (pdf_tipo(enc) == PDF_NOMBRE) return pdf_nombre(enc);
    if (pdf_tipo(enc) == PDF_DIC) {
        const PdfObj *base = pdf_dict_get(enc, "BaseEncoding");
        if (base && pdf_tipo(base) == PDF_NOMBRE) return pdf_nombre(base);
    }
    return NULL;
}

static int codigo_unicode(const char *codificacion, int codigo) {
    if (codificacion) {
        int u = codificacion_a_unicode(codificacion, codigo);
        if (u >= 0) return u;
    }
    return codigo;  // sin codificación conocida, el código vale como Unicode
}

// Nombre de glifo que /Encoding /Differences da al código, o NULL. El array
// alterna números (el código siguiente) y nombres (glifos consecutivos).
static const char *diferencia_nombre(const PdfObj *fuente_obj, int codigo) {
    const PdfObj *enc = fuente_obj ? pdf_dict_get(fuente_obj, "Encoding") : NULL;
    const PdfObj *dif = pdf_dict_get(enc, "Differences");
    int actual = 0;
    for (int i = 0, n = pdf_array_len(dif); i < n; i++) {
        const PdfObj *o = pdf_array_get(dif, i);
        if (!o) continue;
        if (pdf_tipo(o) == PDF_NUM) {
            double v = pdf_num(o, actual);
            if (isfinite(v) && v >= 0.0 && v <= 65535.0) actual = (int)v;
            continue;
        }
        const char *nombre = pdf_nombre(o);
        if (nombre && actual == codigo) return nombre;
        actual++;
    }
    return NULL;
}

static void fuente_guardada_libre(FuenteGuardada *g) {
    if (g->fuente && !g->fuente_prestada) fuente_libre(g->fuente);
    free(g->datos);
    free(g->subpx);
    if (g->glifos_cache) {
        for (int i = 0; i < GLIFO_CACHE_SLOTS; i++) free(g->glifos_cache[i].alfa);
        free(g->glifos_cache);
    }
    if (g->cmap) cmap_libre(g->cmap);
    if (g->to_unicode) cmap_libre(g->to_unicode);
    for (int ci = 0; ci < g->n_cmaps_extra; ci++) {
        if (g->cmaps_extra[ci]) cmap_libre(g->cmaps_extra[ci]);
        g->cmaps_extra[ci] = NULL;
    }
    g->n_cmaps_extra = 0;
    free(g->cid_a_gid);
    if (g->rangos_w) {
        for (int i = 0; i < g->n_rangos_w; i++) free(g->rangos_w[i].ws);
        free(g->rangos_w);
    }
    g->objeto = NULL;
    g->fuente = NULL;
    g->datos = NULL;
    g->subpx = NULL;
    g->glifos_cache = NULL;
    g->cmap = NULL;
    g->to_unicode = NULL;
    g->es_utf16_be = 0;
    g->cjk_orden = 0;
    g->es_cjk_fallback = 0;
    g->es_fallback = 0;
    g->es_negrita = 0;
    g->es_cursiva = 0;
    g->std14_idx = -1;
    g->fuente_prestada = 0;
    g->cid_a_gid = NULL;
    g->cid_a_gid_n = 0;
    g->wmode = 0;
    g->simbolica = 0;
    g->tiene_anchos_simple = 0;
    g->rangos_w = NULL;
    g->n_rangos_w = 0;
}

static int str_contiene_ci(const char *s, const char *sub) {
    if (!s || !sub || !*sub) return 0;
    for (const char *p = s; *p; p++) {
        const char *a = p, *b = sub;
        while (*a && *b) {
            unsigned char ca = (unsigned char)*a, cb = (unsigned char)*b;
            if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
            if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
            if (ca != cb) break;
            a++;
            b++;
        }
        if (!*b) return 1;
    }
    return 0;
}

static int nombre_parece_latino(const char *s) {
    if (!s) return 0;
    if (fuente_std14_indice(s) >= 0) return 1;
    return str_contiene_ci(s, "calibri") || str_contiene_ci(s, "cambria") ||
           str_contiene_ci(s, "verdana") || str_contiene_ci(s, "georgia") ||
           str_contiene_ci(s, "tahoma") || str_contiene_ci(s, "segoe") ||
           str_contiene_ci(s, "garamond") || str_contiene_ci(s, "palatino") ||
           str_contiene_ci(s, "trebuchet") || str_contiene_ci(s, "liberation") ||
           str_contiene_ci(s, "dejavu") || str_contiene_ci(s, "roboto");
}

static double ancho_cid_de(const FuenteGuardada *fg, uint32_t cid) {
    if (!fg) return 1000.0;
    for (int i = 0; i < fg->n_rangos_w; i++) {
        const AnchoCid *rw = &fg->rangos_w[i];
        if (cid >= rw->c0 && cid <= rw->c1) {
            if (rw->ws) {
                uint32_t idx = cid - rw->c0;
                if (idx < (uint32_t)rw->n_ws) return (double)rw->ws[idx];
            } else {
                return rw->w;
            }
        }
    }
    return fg->dw > 0.0 || fg->rangos_w ? fg->dw : 1000.0;
}

static AnchoCid *w_parsear(PdfDoc *doc, const PdfObj *w, int *out_n) {
    *out_n = 0;
    w = pdf_resolver(doc, w);
    if (!w || pdf_tipo(w) != PDF_ARRAY) return NULL;
    int n = pdf_array_len(w);
    if (n <= 0) return NULL;
    int cap = 16, nr = 0;
    AnchoCid *res = a_calloc((size_t)cap, sizeof *res);
    if (!res) return NULL;
    for (int i = 0; i + 1 < n;) {
        const PdfObj *a = pdf_resolver(doc, pdf_array_get(w, i));
        if (!a || pdf_tipo(a) != PDF_NUM) {
            i++;
            continue;
        }
        double c0d = pdf_num(a, -1.0);
        const PdfObj *b = pdf_resolver(doc, pdf_array_get(w, i + 1));
        if (!isfinite(c0d) || c0d < 0.0 || c0d > 65535.0) {
            i += (b && pdf_tipo(b) == PDF_ARRAY) ? 2 : 3;
            continue;
        }
        uint32_t c0 = (uint32_t)c0d;
        if (nr == cap) {
            int nc = cap * 2;
            AnchoCid *tmp = a_realloc(res, (size_t)nc * sizeof *tmp);
            if (!tmp) break;
            res = tmp;
            cap = nc;
        }
        if (b && pdf_tipo(b) == PDF_ARRAY) {
            int m = pdf_array_len(b);
            if (m > 0 && m <= 65536) {
                float *ws = a_malloc((size_t)m * sizeof(float));
                if (ws) {
                    for (int k = 0; k < m; k++) {
                        const PdfObj *wo = pdf_resolver(doc, pdf_array_get(b, k));
                        double wv = pdf_num(wo, 0.0);
                        ws[k] = isfinite(wv) ? (float)wv : 0.0f;
                    }
                    res[nr].c0 = c0;
                    res[nr].c1 = c0 + (uint32_t)(m - 1);
                    res[nr].w = 0.0;
                    res[nr].ws = ws;
                    res[nr].n_ws = m;
                    nr++;
                }
            }
            i += 2;
        } else if (b && pdf_tipo(b) == PDF_NUM && i + 2 < n) {
            double c1d = pdf_num(b, -1.0);
            const PdfObj *c = pdf_resolver(doc, pdf_array_get(w, i + 2));
            double wv = pdf_num(c, 0.0);
            if (isfinite(c1d) && c1d >= c0d && c1d <= 65535.0 && isfinite(wv)) {
                res[nr].c0 = c0;
                res[nr].c1 = (uint32_t)c1d;
                res[nr].w = wv;
                res[nr].ws = NULL;
                res[nr].n_ws = 0;
                nr++;
            }
            i += 3;
        } else {
            i += 2;
        }
    }
    if (nr == 0) {
        free(res);
        return NULL;
    }
    *out_n = nr;
    return res;
}

static int w2_buscar(const PdfObj *w2, uint32_t cid, double *vx, double *vy, double *wy) {
    if (!w2 || pdf_tipo(w2) != PDF_ARRAY) return 0;
    int n = pdf_array_len(w2);
    for (int i = 0; i + 1 < n;) {
        const PdfObj *prim = pdf_array_get(w2, i);
        double c0d = pdf_num(prim, -1);
        if (!isfinite(c0d) || c0d < 0 || c0d > 1e9) return 0;
        uint32_t c0 = (uint32_t)c0d;
        const PdfObj *sig = pdf_array_get(w2, i + 1);
        if (pdf_tipo(sig) == PDF_ARRAY) {
            int m = pdf_array_len(sig);
            if (cid >= c0 && cid < c0 + (uint32_t)(m / 3)) {
                int j = (int)(cid - c0) * 3;
                *wy = pdf_num(pdf_array_get(sig, j), *wy);
                *vx = pdf_num(pdf_array_get(sig, j + 1), *vx);
                *vy = pdf_num(pdf_array_get(sig, j + 2), *vy);
                return 1;
            }
            i += 2;
        } else if (i + 4 < n) {
            double c1d = pdf_num(sig, -1);
            if (!isfinite(c1d) || c1d < c0d || c1d > 1e9) break;
            uint32_t c1 = (uint32_t)c1d;
            if (cid >= c0 && cid <= c1) {
                *wy = pdf_num(pdf_array_get(w2, i + 2), *wy);
                *vx = pdf_num(pdf_array_get(w2, i + 3), *vx);
                *vy = pdf_num(pdf_array_get(w2, i + 4), *vy);
                return 1;
            }
            i += 5;
        } else {
            break;
        }
    }
    return 0;
}

// Fuente del objeto PDF, cargada una sola vez y guardada hasta destruir el
// dispositivo. Prefiere la fuente incrustada (FontFile2/3) y, si no, sustituye
// la estándar 14 por su nombre base.
static CMap *cargar_cmap_con_herencia(PdfDoc *doc, const PdfObj *enc,
                                      CMap **extras, int *n_extras,
                                      int cap_extras, const PdfObj *vistos[64],
                                      int prof) {
    enc = pdf_resolver(doc, enc);
    if (!enc || prof >= 64) return NULL;
    for (int i = 0; i < prof; i++)
        if (vistos[i] == enc) return NULL;
    CMap *cm = NULL;
    if (pdf_tipo(enc) == PDF_NOMBRE) {
        const char *en = pdf_nombre(enc);
        if (en && en[0]) cm = cmap_parse((const uint8_t *)en, strlen(en));
    } else if (pdf_tipo(enc) == PDF_STREAM) {
        size_t cn = 0;
        uint8_t *cb = pdf_stream(enc, &cn);
        if (cb) {
            cm = cmap_parse(cb, cn);
            free(cb);
        }
        if (cm) {
            const PdfObj *use_cm = pdf_dict_get(enc, "UseCMap");
            if (use_cm && *n_extras < cap_extras) {
                vistos[prof] = enc;
                CMap *padre = cargar_cmap_con_herencia(doc, use_cm, extras,
                                                       n_extras, cap_extras,
                                                       vistos, prof + 1);
                if (padre) {
                    if (*n_extras < cap_extras) {
                        extras[(*n_extras)++] = padre;
                        cmap_establecer_padre(cm, padre);
                    } else {
                        cmap_libre(padre);
                    }
                }
            }
        }
    }
    return cm;
}

static FuenteGuardada *fuente_guardada_de_objeto(DispositivoAnacleto *d, const PdfObj *obj) {
    if (!obj) return NULL;
    for (size_t i = 0; i < d->n_fuentes; i++)
        if (d->fuentes[i].objeto == obj) return &d->fuentes[i];

    Fuente *f = NULL;
    uint8_t *datos = NULL;
    const PdfObj *desc = pdf_dict_get(obj, "FontDescriptor");
    if (!desc) {
        // En las fuentes compuestas el descriptor vive en la descendiente.
        const PdfObj *df = pdf_array_get(pdf_dict_get(obj, "DescendantFonts"), 0);
        if (df) desc = pdf_dict_get(df, "FontDescriptor");
    }
    const PdfObj *ff2 = desc ? pdf_dict_get(desc, "FontFile2") : NULL;
    const PdfObj *ff3 = desc ? pdf_dict_get(desc, "FontFile3") : NULL;
    const PdfObj *ff1 = desc ? pdf_dict_get(desc, "FontFile") : NULL;
    size_t n = 0;
    if (ff2) {
        datos = pdf_stream(ff2, &n);
        if (datos) f = fuente_ttf(datos, n);
    } else if (ff3) {
        datos = pdf_stream(ff3, &n);
        if (datos) {
            const char *sub = pdf_nombre(pdf_dict_get(ff3, "Subtype"));
            if (sub && strcmp(sub, "OpenType") == 0) {
                f = fuente_ttf(datos, n);
            } else {
                f = fuente_cff(datos, n);
                if (!f) f = fuente_ttf(datos, n);
            }
        }
    } else if (ff1) {
        datos = pdf_stream(ff1, &n);
        if (datos) f = fuente_type1(datos, n);
    }
    if (!f && datos) {
        free(datos);
        datos = NULL;
    }
    int es_fallback = (f == NULL);
    int es_cjk_fallback = 0;
    int fuente_prestada = 0;
    int es_utf16_be = 0;
    uint8_t cjk_orden = 0;
    const PdfObj *base_font_obj = pdf_dict_get(obj, "BaseFont");
    const char *base_font_nombre = base_font_obj ? pdf_nombre(base_font_obj) : NULL;
    int std14_idx = es_fallback ? fuente_std14_indice(base_font_nombre) : -1;
    int es_negrita = 0, es_cursiva = 0;
    if (es_fallback) {
        const char *bf = base_font_nombre;
        if (bf) {
            const char *mas = strchr(bf, '+');
            if (mas) bf = mas + 1;
            if (str_contiene_ci(bf, "bold") || str_contiene_ci(bf, "black") ||
                str_contiene_ci(bf, "heavy") || str_contiene_ci(bf, "demi"))
                es_negrita = 1;
            if (str_contiene_ci(bf, "italic") || str_contiene_ci(bf, "oblique") ||
                str_contiene_ci(bf, "slant"))
                es_cursiva = 1;
        }
        if (desc) {
            int fl = (int)pdf_num(pdf_dict_get(desc, "Flags"), 0.0);
            if (fl & 64) es_cursiva = 1;
            if (fl & (1 << 18)) es_negrita = 1;
            double ia = pdf_num(pdf_dict_get(desc, "ItalicAngle"), 0.0);
            if (isfinite(ia) && ia < -2.0) es_cursiva = 1;
            double fw = pdf_num(pdf_dict_get(desc, "FontWeight"), 0.0);
            if (isfinite(fw) && fw >= 600.0) es_negrita = 1;
        }
    }
    CMap *to_uni = NULL;
    const PdfObj *to_uni_obj = pdf_resolver(d->doc, pdf_dict_get(obj, "ToUnicode"));
    if (to_uni_obj && pdf_tipo(to_uni_obj) == PDF_STREAM) {
        size_t un = 0;
        uint8_t *ub = pdf_stream(to_uni_obj, &un);
        if (ub) {
            to_uni = cmap_parse(ub, un);
            free(ub);
        }
    }
    const PdfObj *subtipo = pdf_dict_get(obj, "Subtype");
    const char *nombre_sub = subtipo ? pdf_nombre(subtipo) : NULL;
    int es_type0 = nombre_sub && strcmp(nombre_sub, "Type0") == 0;
    if (!f && es_type0) {
        const PdfObj *enc_c = pdf_resolver(d->doc, pdf_dict_get(obj, "Encoding"));
        const char *en_c = (enc_c && pdf_tipo(enc_c) == PDF_NOMBRE) ? pdf_nombre(enc_c) : NULL;
        if (en_c && (strstr(en_c, "UTF16") != NULL || strstr(en_c, "UCS2") != NULL))
            es_utf16_be = 1;
        const PdfObj *df_c = pdf_resolver(d->doc, pdf_array_get(pdf_dict_get(obj, "DescendantFonts"), 0));
        const PdfObj *csi = df_c ? pdf_resolver(d->doc, pdf_dict_get(df_c, "CIDSystemInfo")) : NULL;
        const PdfObj *ord_o = csi ? pdf_dict_get(csi, "Ordering") : NULL;
        char ord_buf[32] = {0};
        if (ord_o && pdf_tipo(ord_o) == PDF_CADENA) {
            size_t on = 0;
            const uint8_t *ob = pdf_cadena(ord_o, &on);
            if (ob && on > 0) {
                size_t cp = on < sizeof ord_buf - 1 ? on : sizeof ord_buf - 1;
                memcpy(ord_buf, ob, cp);
                ord_buf[cp] = 0;
            }
        }
        if (ord_buf[0]) {
            if (strstr(ord_buf, "Japan")) cjk_orden = 1;
            else if (strstr(ord_buf, "GB")) cjk_orden = 2;
            else if (strstr(ord_buf, "CNS")) cjk_orden = 3;
            else if (strstr(ord_buf, "Korea")) cjk_orden = 4;
        }
        int es_cjk_ord = (cjk_orden != 0);
        if (es_cjk_ord || ((es_utf16_be || to_uni) && !nombre_parece_latino(base_font_nombre))) {
            int slot = strstr(ord_buf, "Japan") ? 0 : (strstr(ord_buf, "Korea") ? 1 : 2);
            if (!d->cjk_intentado[slot]) {
                d->cjk_intentado[slot] = 1;
                d->cjk_fuente[slot] = fuente_sistema_cjk(ord_buf[0] ? ord_buf : NULL);
            }
            if (d->cjk_fuente[slot]) {
                f = d->cjk_fuente[slot];
                fuente_prestada = 1;
                es_cjk_fallback = 1;
            }
        }
    }
    if (!f) {
        f = fuente_estandar14(base_font_nombre ? base_font_nombre : "Helvetica");
    }
    if (!f) {
        if (to_uni) cmap_libre(to_uni);
        return NULL;
    }

    int simbolica = 0;
    if (desc) {
        int flags = (int)pdf_num(pdf_dict_get(desc, "Flags"), 0);
        if (flags & 4) simbolica = 1;
    }
    int tiene_enc = (pdf_dict_get(obj, "Encoding") != NULL);
    if (simbolica && !tiene_enc) fuente_establecer_simbolica(f, 1);

    CMap *cm = NULL;
    CMap *cmaps_extra[64] = {0};
    int n_cmaps_extra = 0;
    uint8_t *cid_a_gid = NULL;
    size_t cid_a_gid_n = 0;
    int wmode = 0;
    double dw2[2] = {880.0, -1000.0};
    double dw = 1000.0;
    AnchoCid *rangos_w = NULL;
    int n_rangos_w = 0;
    double anchos_s[256] = {0};
    uint8_t tiene_ancho_s[256] = {0};
    int tiene_anchos_simple = 0;
    if (nombre_sub && strcmp(nombre_sub, "Type0") == 0) {
        const PdfObj *enc = pdf_resolver(d->doc, pdf_dict_get(obj, "Encoding"));
        if (enc) {
            const PdfObj *vistos[64] = {0};
            cm = cargar_cmap_con_herencia(d->doc, enc, cmaps_extra,
                                          &n_cmaps_extra, 64, vistos, 0);
            if (cm && pdf_tipo(enc) == PDF_STREAM) {
                const PdfObj *wm = pdf_dict_get(enc, "WMode");
                if (wm && (int)pdf_num(wm, 0) != 0) wmode = 1;
            }
        }
        if (cm && cmap_wmode(cm)) wmode = 1;
        const PdfObj *df = pdf_resolver(d->doc, pdf_array_get(pdf_dict_get(obj, "DescendantFonts"), 0));
        if (df) {
            const PdfObj *mapa = pdf_dict_get(df, "CIDToGIDMap");
            if (mapa && pdf_tipo(mapa) == PDF_STREAM)
                cid_a_gid = pdf_stream(mapa, &cid_a_gid_n);
            const PdfObj *dw2o = pdf_dict_get(df, "DW2");
            if (dw2o && pdf_tipo(dw2o) == PDF_ARRAY && pdf_array_len(dw2o) >= 2) {
                dw2[0] = pdf_num(pdf_array_get(dw2o, 0), 880.0);
                dw2[1] = pdf_num(pdf_array_get(dw2o, 1), -1000.0);
            }
            const PdfObj *dwo = pdf_resolver(d->doc, pdf_dict_get(df, "DW"));
            if (dwo && pdf_tipo(dwo) == PDF_NUM) {
                double dwd = pdf_num(dwo, 1000.0);
                if (isfinite(dwd) && dwd >= 0.0) dw = dwd;
            }
            rangos_w = w_parsear(d->doc, pdf_dict_get(df, "W"), &n_rangos_w);
        }
    } else {
        const PdfObj *first = pdf_resolver(d->doc, pdf_dict_get(obj, "FirstChar"));
        const PdfObj *widths = pdf_resolver(d->doc, pdf_dict_get(obj, "Widths"));
        const PdfObj *miss = desc ? pdf_resolver(d->doc, pdf_dict_get(desc, "MissingWidth")) : NULL;
        if (!miss) miss = pdf_resolver(d->doc, pdf_dict_get(obj, "MissingWidth"));
        double mw = (miss && pdf_tipo(miss) == PDF_NUM) ? pdf_num(miss, 0.0) : 0.0;
        int hay_mw = (miss && pdf_tipo(miss) == PDF_NUM && isfinite(mw) && mw > 0.0);
        if (widths && pdf_tipo(widths) == PDF_ARRAY && first && pdf_tipo(first) == PDF_NUM) {
            double fc_d = pdf_num(first, -1.0);
            if (isfinite(fc_d) && fc_d >= 0.0 && fc_d <= 255.0) {
                int fc = (int)fc_d;
                int nw = pdf_array_len(widths);
                for (int k = 0; k < nw && fc + k < 256; k++) {
                    const PdfObj *wo = pdf_resolver(d->doc, pdf_array_get(widths, k));
                    if (wo && pdf_tipo(wo) == PDF_NUM) {
                        double wv = pdf_num(wo, 0.0);
                        if (isfinite(wv) && wv >= 0.0) {
                            anchos_s[fc + k] = wv;
                            tiene_ancho_s[fc + k] = 1;
                            tiene_anchos_simple = 1;
                        }
                    }
                }
            }
        }
        if (hay_mw) {
            tiene_anchos_simple = 1;
            for (int k = 0; k < 256; k++) {
                if (!tiene_ancho_s[k]) {
                    anchos_s[k] = mw;
                    tiene_ancho_s[k] = 1;
                }
            }
        }
    }

    if (d->n_fuentes == d->cap_fuentes) {
        size_t nc = d->cap_fuentes ? d->cap_fuentes * 2 : 4;
        FuenteGuardada *p = a_realloc(d->fuentes, nc * sizeof *p);
        if (!p) {
            if (!fuente_prestada) fuente_libre(f);
            free(datos);
            if (cm) cmap_libre(cm);
            if (to_uni) cmap_libre(to_uni);
            for (int ci = 0; ci < n_cmaps_extra; ci++)
                if (cmaps_extra[ci]) cmap_libre(cmaps_extra[ci]);
            free(cid_a_gid);
            if (rangos_w) {
                for (int i = 0; i < n_rangos_w; i++) free(rangos_w[i].ws);
                free(rangos_w);
            }
            return NULL;
        }
        d->fuentes = p;
        d->cap_fuentes = nc;
    }
    size_t idx = d->n_fuentes++;
    d->fuentes[idx].objeto = obj;
    d->fuentes[idx].fuente = f;
    d->fuentes[idx].datos = datos;
    d->fuentes[idx].subpx = NULL;
    d->fuentes[idx].glifos_cache = NULL;
    d->fuentes[idx].cmap = cm;
    d->fuentes[idx].to_unicode = to_uni;
    memcpy(d->fuentes[idx].cmaps_extra, cmaps_extra, sizeof cmaps_extra);
    d->fuentes[idx].n_cmaps_extra = n_cmaps_extra;
    d->fuentes[idx].es_utf16_be = es_utf16_be;
    d->fuentes[idx].cjk_orden = cjk_orden;
    d->fuentes[idx].es_cjk_fallback = es_cjk_fallback;
    d->fuentes[idx].es_fallback = es_fallback;
    d->fuentes[idx].es_negrita = es_negrita;
    d->fuentes[idx].es_cursiva = es_cursiva;
    d->fuentes[idx].std14_idx = std14_idx;
    d->fuentes[idx].fuente_prestada = fuente_prestada;
    d->fuentes[idx].cid_a_gid = cid_a_gid;
    d->fuentes[idx].cid_a_gid_n = cid_a_gid_n;
    d->fuentes[idx].wmode = wmode;
    d->fuentes[idx].simbolica = simbolica;
    d->fuentes[idx].dw2[0] = dw2[0];
    d->fuentes[idx].dw2[1] = dw2[1];
    memcpy(d->fuentes[idx].anchos, anchos_s, sizeof anchos_s);
    memcpy(d->fuentes[idx].tiene_ancho, tiene_ancho_s, sizeof tiene_ancho_s);
    d->fuentes[idx].tiene_anchos_simple = tiene_anchos_simple;
    d->fuentes[idx].dw = dw;
    d->fuentes[idx].rangos_w = rangos_w;
    d->fuentes[idx].n_rangos_w = n_rangos_w;
    return &d->fuentes[idx];
}

// Añade el contorno de un glifo transformado por m a una ruta existente.
static void ruta_glifo_anexar(Ruta *r, const RutaGlifo *g, Matriz m) {
    if (!r || !g) return;
    for (size_t k = 0; k < g->n; k++) {
        const GlifoSegmento *s = &g->segmentos[k];
        Punto p = matriz_aplica(m, s->destino);
        switch (s->tipo) {
            case GLIFO_MOVER:
                ruta_mover(r, p.x, p.y);
                break;
            case GLIFO_LINEA:
                ruta_linea(r, p.x, p.y);
                break;
            case GLIFO_CURVA: {
                Punto c1 = matriz_aplica(m, s->c1);
                Punto c2 = matriz_aplica(m, s->c2);
                ruta_curva(r, c1.x, c1.y, c2.x, c2.y, p.x, p.y);
                break;
            }
            case GLIFO_CERRAR:
                ruta_cerrar(r);
                break;
        }
    }
}

// Copia un contorno de glifo al camino del rasterizador, transformado por m.
static Ruta *ruta_de_glifo(const RutaGlifo *g, Matriz m) {
    Ruta *r = ruta_nueva();
    if (!r || !g) return r;
    ruta_glifo_anexar(r, g, m);
    return r;
}

static inline unsigned glifo_div255(unsigned x) {
    unsigned t = x + 128u;
    return (t + (t >> 8)) >> 8;
}

static uint32_t glifo_bit_slot(const GlifoBitKey *k) {
    uint64_t h = UINT64_C(1469598103934665603);
    h = clave_mezcla(h, (uint64_t)k->id);
    h = clave_mezcla(h, (uint64_t)(uint32_t)k->ma);
    h = clave_mezcla(h, (uint64_t)(uint32_t)k->mb);
    h = clave_mezcla(h, (uint64_t)(uint32_t)k->mc);
    h = clave_mezcla(h, (uint64_t)(uint32_t)k->md);
    h = clave_mezcla(h, ((uint64_t)k->tipo_id << 16) | ((uint64_t)k->trazo_est << 8) |
                            ((uint64_t)k->subpx_x << 4) | k->subpx_y);
    if (k->trazo_gw) h = clave_mezcla(h, (uint64_t)k->trazo_gw);
    return (uint32_t)(h & (GLIFO_CACHE_SLOTS - 1u));
}

static int glifo_bit_igual(const GlifoBitKey *a, const GlifoBitKey *b) {
    return a->id == b->id && a->ma == b->ma && a->mb == b->mb &&
           a->mc == b->mc && a->md == b->md && a->tipo_id == b->tipo_id &&
           a->subpx_x == b->subpx_x && a->subpx_y == b->subpx_y &&
           a->trazo_est == b->trazo_est && a->trazo_gw == b->trazo_gw;
}

static int glifo_key_armar(uint32_t id, uint8_t tipo_id, Matriz gm, Punto origen,
                           GlifoBitKey *out, int *out_ix, int *out_iy,
                           double *out_fx, double *out_fy) {
    if (!isfinite(gm.a) || !isfinite(gm.b) || !isfinite(gm.c) || !isfinite(gm.d) ||
        !isfinite(gm.e) || !isfinite(gm.f))
        return 0;
    if (fabs(gm.a) > 1e5 || fabs(gm.b) > 1e5 || fabs(gm.c) > 1e5 || fabs(gm.d) > 1e5)
        return 0;
    double gx = gm.e - origen.x;
    double gy = gm.f - origen.y;
    if (fabs(gx) > 1e7 || fabs(gy) > 1e7) return 0;
    double gpx = fmax(hypot(gm.a, gm.b), hypot(gm.c, gm.d));
    double ixd = floor(gx), iyd;
    int sx, sy;
    double fx, fy;
    if (gpx >= 20.0) {
        ixd = floor(gx + 0.5);
        sx = 0;
        fx = 0.0;
        iyd = floor(gy + 0.5);
        sy = 0;
        fy = 0.0;
    } else {
        sx = (int)((gx - ixd) * 4.0);
        if (sx < 0) sx = 0;
        else if (sx > 3) sx = 3;
        fx = ((double)sx + 0.5) * 0.25;
        iyd = floor(gy);
        sy = (gy - iyd) >= 0.5 ? 1 : 0;
        fy = sy ? 0.75 : 0.25;
    }
    out->id = id;
    out->ma = (int32_t)llround(gm.a * 256.0);
    out->mb = (int32_t)llround(gm.b * 256.0);
    out->mc = (int32_t)llround(gm.c * 256.0);
    out->md = (int32_t)llround(gm.d * 256.0);
    out->tipo_id = tipo_id;
    out->subpx_x = (uint8_t)sx;
    out->subpx_y = (uint8_t)sy;
    out->trazo_est = 0;
    out->trazo_gw = 0;
    *out_ix = (int)ixd;
    *out_iy = (int)iyd;
    *out_fx = fx;
    *out_fy = fy;
    return 1;
}

static void glifo_bit_blit(DispositivoAnacleto *d, const GlifoBit *gb, int ix, int iy,
                           Rect recorte_op, Color c, Rect *sucio_acc) {
    if (!gb || !gb->alfa || !d->destino || lienzo_formato(d->destino) != LIENZO_U8) return;
    int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
    int dx = ix + (int)gb->ox;
    int dy = iy + (int)gb->oy;
    Rect cl = rect_trasladar(recorte_op, -d->origen.x, -d->origen.y);
    int x0 = dx < 0 ? 0 : dx;
    int y0 = dy < 0 ? 0 : dy;
    int x1 = dx + (int)gb->w > lw ? lw : dx + (int)gb->w;
    int y1 = dy + (int)gb->h > lh ? lh : dy + (int)gb->h;
    int cx0 = (int)floor(cl.x0), cy0 = (int)floor(cl.y0);
    int cx1 = (int)ceil(cl.x1), cy1 = (int)ceil(cl.y1);
    if (cx0 > x0) x0 = cx0;
    if (cy0 > y0) y0 = cy0;
    if (cx1 < x1) x1 = cx1;
    if (cy1 < y1) y1 = cy1;
    if (x0 >= x1 || y0 >= y1) return;

    float fr = c.r < 0.f ? 0.f : (c.r > 1.f ? 1.f : c.r);
    float fg = c.g < 0.f ? 0.f : (c.g > 1.f ? 1.f : c.g);
    float fb = c.b < 0.f ? 0.f : (c.b > 1.f ? 1.f : c.b);
    float fa = c.a < 0.f ? 0.f : (c.a > 1.f ? 1.f : c.a);
    unsigned cr = (unsigned)(fr * 255.f + 0.5f);
    unsigned cg = (unsigned)(fg * 255.f + 0.5f);
    unsigned cb = (unsigned)(fb * 255.f + 0.5f);
    unsigned ca = (unsigned)(fa * 255.f + 0.5f);
    if (ca == 0u) return;
    uint32_t opaco = cr | (cg << 8) | (cb << 16) | (UINT32_C(255) << 24);
    uint8_t *dst = lienzo_datos(d->destino);
    int paso = lienzo_paso(d->destino);
    for (int y = y0; y < y1; y++) {
        const uint8_t *sr = gb->alfa + (size_t)(y - dy) * (size_t)gb->w + (size_t)(x0 - dx);
        uint8_t *dr = dst + (size_t)y * (size_t)paso + (size_t)x0 * 4u;
        int cnt = x1 - x0;
        for (int x = 0; x < cnt; x++) {
            unsigned a = sr[x];
            if (!a) continue;
            uint8_t *px = dr + (size_t)x * 4u;
            if (ca == 255u && a == 255u) {
                memcpy(px, &opaco, 4);
            } else {
                unsigned cov = ca == 255u ? a : glifo_div255(a * ca);
                if (!cov) continue;
                unsigned inv = 255u - cov;
                px[0] = (uint8_t)glifo_div255(cr * cov + (unsigned)px[0] * inv);
                px[1] = (uint8_t)glifo_div255(cg * cov + (unsigned)px[1] * inv);
                px[2] = (uint8_t)glifo_div255(cb * cov + (unsigned)px[2] * inv);
                px[3] = (uint8_t)glifo_div255(255u * cov + (unsigned)px[3] * inv);
            }
        }
    }
    Rect r_suc = {(double)x0 + d->origen.x, (double)y0 + d->origen.y,
                  (double)x1 + d->origen.x, (double)y1 + d->origen.y};
    *sucio_acc = rect_union(*sucio_acc, r_suc);
}

static void glifo_bit_guardar_vacio(DispositivoAnacleto *d, FuenteGuardada *fg,
                                    const GlifoBitKey *key, double avance) {
    if (!d || !fg || !key) return;
    if (!fg->glifos_cache) {
        fg->glifos_cache = a_calloc(GLIFO_CACHE_SLOTS, sizeof *fg->glifos_cache);
        if (!fg->glifos_cache) return;
    }
    uint32_t slot = glifo_bit_slot(key);
    GlifoBit *ent = &fg->glifos_cache[slot];
    if (ent->ocupado == 1 && ent->alfa) return;
    ent->key = *key;
    ent->ocupado = 1;
    ent->ox = 0;
    ent->oy = 0;
    ent->w = 0;
    ent->h = 0;
    ent->avance = avance;
    ent->alfa = NULL;
}

static int glifo_bit_guardar_y_blit(DispositivoAnacleto *d, FuenteGuardada *fg,
                                    const GlifoBitKey *key, int ix, int iy,
                                    double fx_q, double fy_q,
                                    const RutaGlifo *g, Rect caja, Matriz gm_draw,
                                    int syn_bold, double avance, Rect recorte_op,
                                    Color c, Rect *sucio_acc) {
    if (!d || !fg || !key || !g || !d->destino ||
        lienzo_formato(d->destino) != LIENZO_U8)
        return 0;
    Rect caja_q = caja_transformada(caja, (Matriz){gm_draw.a, gm_draw.b, gm_draw.c, gm_draw.d,
                                                   fx_q, fy_q});
    if (rect_vacio_p(caja_q) || !rect_finito(caja_q)) return 0;
    double bold_dx = syn_bold ? 0.035 * gm_draw.a : 0.0;
    double bold_dy = syn_bold ? 0.035 * gm_draw.b : 0.0;
    if (bold_dx < 0.0) caja_q.x0 += bold_dx;
    else caja_q.x1 += bold_dx;
    if (bold_dy < 0.0) caja_q.y0 += bold_dy;
    else caja_q.y1 += bold_dy;
    int bx0 = (int)floor(caja_q.x0) - 1;
    int by0 = (int)floor(caja_q.y0) - 1;
    int bx1 = (int)ceil(caja_q.x1) + 1;
    int by1 = (int)ceil(caja_q.y1) + 1;
    int bw = bx1 - bx0, bh = by1 - by0;
    if (bx0 < -32768 || bx0 > 32767 || by0 < -32768 || by0 > 32767) return 0;
    if (bw <= 0 || bh <= 0 || bw > GLIFO_CACHE_MAX_LADO || bh > GLIFO_CACHE_MAX_LADO)
        return 0;
    if (!fg->glifos_cache) {
        fg->glifos_cache = a_calloc(GLIFO_CACHE_SLOTS, sizeof *fg->glifos_cache);
        if (!fg->glifos_cache) return 0;
    }
    if (!d->glifo_scratch) {
        d->glifo_scratch = lienzo_nuevo(GLIFO_CACHE_MAX_LADO, GLIFO_CACHE_MAX_LADO);
        if (!d->glifo_scratch) return 0;
    }
    if (!d->glifo_pintor) {
        d->glifo_pintor = pintor_nuevo(d->glifo_scratch);
        if (!d->glifo_pintor) return 0;
    }
    size_t nbytes = (size_t)bw * (size_t)bh;
    uint32_t slot = glifo_bit_slot(key);
    GlifoBit *ent = &fg->glifos_cache[slot];
    if (nbytes > 65536u && !(ent->ocupado == 2 && glifo_bit_igual(&ent->key, key))) {
        if (ent->ocupado != 1) {
            ent->key = *key;
            ent->ocupado = 2;
            ent->ox = 0;
            ent->oy = 0;
            ent->w = 0;
            ent->h = 0;
            ent->avance = avance;
            ent->alfa = NULL;
        }
        return 0;
    }
    size_t bytes_viejos = ent->ocupado == 1 && ent->alfa ? (size_t)ent->w * (size_t)ent->h : 0;
    if (d->glifo_cache_bytes - bytes_viejos + nbytes > GLIFO_CACHE_BYTES_MAX) return 0;

    uint8_t *alfa = a_malloc(nbytes);
    if (!alfa) return 0;
    lienzo_limpiar_zona(d->glifo_scratch, (Rect){0, 0, (double)bw, (double)bh});
    Matriz m_loc = {gm_draw.a, gm_draw.b, gm_draw.c, gm_draw.d,
                    fx_q - (double)bx0, fy_q - (double)by0};
    Ruta *rr = ruta_de_glifo(g, m_loc);
    if (!rr) {
        free(alfa);
        return 0;
    }
    if (syn_bold) {
        // Negrita sintética unida en una única ruta: evita doble alfa en solapes.
        Matriz m_loc2 = {gm_draw.a, gm_draw.b, gm_draw.c, gm_draw.d,
                         fx_q - (double)bx0 + bold_dx, fy_q - (double)by0 + bold_dy};
        ruta_glifo_anexar(rr, g, m_loc2);
    }
    pintor_matriz(d->glifo_pintor, matriz_identidad());
    pintor_clip_reiniciar(d->glifo_pintor);
    pintor_clip_rect(d->glifo_pintor, (Rect){0, 0, (double)bw, (double)bh});
    pintor_color_relleno(d->glifo_pintor, (Color){1, 1, 1, 1});
    pintor_rellenar(d->glifo_pintor, rr, REGLA_NO_NULA);
    ruta_libre(rr);

    const uint8_t *sd = lienzo_datos_const(d->glifo_scratch);
    int spaso = lienzo_paso(d->glifo_scratch);
    for (int y = 0; y < bh; y++) {
        const uint8_t *srow = sd + (size_t)y * (size_t)spaso;
        uint8_t *drow = alfa + (size_t)y * (size_t)bw;
        for (int x = 0; x < bw; x++) drow[x] = srow[x * 4 + 3];
    }

    if (ent->ocupado == 1 && ent->alfa) {
        d->glifo_cache_bytes -= bytes_viejos;
        free(ent->alfa);
    }
    ent->key = *key;
    ent->ocupado = 1;
    ent->ox = (int16_t)bx0;
    ent->oy = (int16_t)by0;
    ent->w = (uint16_t)bw;
    ent->h = (uint16_t)bh;
    ent->avance = avance;
    ent->alfa = alfa;
    d->glifo_cache_bytes += nbytes;
    glifo_bit_blit(d, ent, ix, iy, recorte_op, c, sucio_acc);
    return 1;
}

static int glifo_bit_trazo_blit(DispositivoAnacleto *d, FuenteGuardada *fg,
                                uint32_t kid, uint8_t ktipo, Matriz gm,
                                const RutaGlifo *g, Rect caja, Matriz gm_draw,
                                double grosor_px, int extremo_t, int union_t,
                                double inglete_t, double avance, Rect recorte_op,
                                Color c, Rect *sucio_acc) {
    if (!d || !fg || !g || !d->destino || lienzo_formato(d->destino) != LIENZO_U8)
        return 0;
    GlifoBitKey key;
    int ix = 0, iy = 0;
    double fx_q = 0.0, fy_q = 0.0;
    if (!glifo_key_armar(kid, (uint8_t)(ktipo | 4u), gm, d->origen,
                         &key, &ix, &iy, &fx_q, &fy_q))
        return 0;
    int ext_c = (extremo_t >= 0 && extremo_t <= 2) ? extremo_t : 0;
    int uni_c = (union_t >= 0 && union_t <= 2) ? union_t : 0;
    key.trazo_est = (uint8_t)((ext_c & 3) | ((uni_c & 3) << 2));
    key.trazo_gw = (uint32_t)llround(grosor_px * 64.0);
    if (key.trazo_gw == 0u) key.trazo_gw = 1u;

    if (fg->glifos_cache) {
        const GlifoBit *ent = &fg->glifos_cache[glifo_bit_slot(&key)];
        if (ent->ocupado == 1 && glifo_bit_igual(&ent->key, &key)) {
            if (ent->alfa)
                glifo_bit_blit(d, ent, ix, iy, recorte_op, c, sucio_acc);
            return 1;
        }
    }

    Rect caja_q = caja_transformada(caja, (Matriz){gm_draw.a, gm_draw.b, gm_draw.c, gm_draw.d,
                                                   fx_q, fy_q});
    if (rect_vacio_p(caja_q) || !rect_finito(caja_q)) return 0;
    double pad = grosor_px * (uni_c == 0 ? 1.5 : 0.6) + 1.5;
    int bx0 = (int)floor(caja_q.x0 - pad) - 1;
    int by0 = (int)floor(caja_q.y0 - pad) - 1;
    int bx1 = (int)ceil(caja_q.x1 + pad) + 1;
    int by1 = (int)ceil(caja_q.y1 + pad) + 1;
    int bw = bx1 - bx0, bh = by1 - by0;
    if (bx0 < -32768 || bx0 > 32767 || by0 < -32768 || by0 > 32767) return 0;
    if (bw <= 0 || bh <= 0 || bw > GLIFO_CACHE_MAX_LADO || bh > GLIFO_CACHE_MAX_LADO)
        return 0;
    size_t nbytes = (size_t)bw * (size_t)bh;
    if (nbytes > 65536u) return 0;

    if (!fg->glifos_cache) {
        fg->glifos_cache = a_calloc(GLIFO_CACHE_SLOTS, sizeof *fg->glifos_cache);
        if (!fg->glifos_cache) return 0;
    }
    if (!d->glifo_scratch) {
        d->glifo_scratch = lienzo_nuevo(GLIFO_CACHE_MAX_LADO, GLIFO_CACHE_MAX_LADO);
        if (!d->glifo_scratch) return 0;
    }
    if (!d->glifo_pintor) {
        d->glifo_pintor = pintor_nuevo(d->glifo_scratch);
        if (!d->glifo_pintor) return 0;
    }
    uint32_t slot = glifo_bit_slot(&key);
    GlifoBit *ent = &fg->glifos_cache[slot];
    size_t bytes_viejos = ent->ocupado == 1 && ent->alfa ? (size_t)ent->w * (size_t)ent->h : 0;
    if (d->glifo_cache_bytes - bytes_viejos + nbytes > GLIFO_CACHE_BYTES_MAX) return 0;

    uint8_t *alfa = a_malloc(nbytes);
    if (!alfa) return 0;
    lienzo_limpiar_zona(d->glifo_scratch, (Rect){0, 0, (double)bw, (double)bh});
    Matriz m_loc = {gm_draw.a, gm_draw.b, gm_draw.c, gm_draw.d,
                    fx_q - (double)bx0, fy_q - (double)by0};
    Ruta *rr = ruta_de_glifo(g, m_loc);
    if (!rr) {
        free(alfa);
        return 0;
    }
    pintor_matriz(d->glifo_pintor, matriz_identidad());
    pintor_clip_reiniciar(d->glifo_pintor);
    pintor_clip_rect(d->glifo_pintor, (Rect){0, 0, (double)bw, (double)bh});
    pintor_color_trazo(d->glifo_pintor, (Color){1, 1, 1, 1});
    pintor_grosor(d->glifo_pintor, grosor_px);
    pintor_extremo(d->glifo_pintor, (TipoExtremo)ext_c);
    pintor_union(d->glifo_pintor, (TipoUnion)uni_c);
    pintor_limite_miter(d->glifo_pintor, inglete_t > 0.0 ? inglete_t : 10.0);
    pintor_sin_guion(d->glifo_pintor);
    pintor_trazar(d->glifo_pintor, rr);
    ruta_libre(rr);

    const uint8_t *sd = lienzo_datos_const(d->glifo_scratch);
    int spaso = lienzo_paso(d->glifo_scratch);
    for (int y = 0; y < bh; y++) {
        const uint8_t *srow = sd + (size_t)y * (size_t)spaso;
        uint8_t *drow = alfa + (size_t)y * (size_t)bw;
        for (int x = 0; x < bw; x++) drow[x] = srow[x * 4 + 3];
    }

    if (ent->ocupado == 1 && ent->alfa) {
        d->glifo_cache_bytes -= bytes_viejos;
        free(ent->alfa);
    }
    ent->key = key;
    ent->ocupado = 1;
    ent->ox = (int16_t)bx0;
    ent->oy = (int16_t)by0;
    ent->w = (uint16_t)bw;
    ent->h = (uint16_t)bh;
    ent->avance = avance;
    ent->alfa = alfa;
    d->glifo_cache_bytes += nbytes;
    glifo_bit_blit(d, ent, ix, iy, recorte_op, c, sucio_acc);
    return 1;
}

// Glifo de tamaño normal: relleno y/o trazo con el estado actual. `recorte`
// está en espacio de dispositivo de página.
static void glifo_pintar(DispositivoAnacleto *d, const RutaGlifo *g, Matriz gm,
                         Rect recorte, Color c_relleno, Color c_trazo, int rellena,
                         int traza, int syn_bold, const Estado *e, double grosor_px,
                         int extremo_t, int union_t, double inglete_t) {
    Pintor *p = pincel_de(d);
    if (!p) return;
    // gm llega en píxeles de la página; el pintor trabaja en el lienzo destino.
    Matriz local = matriz_mul(gm, traslacion(-d->origen.x, -d->origen.y));
    Ruta *r = ruta_de_glifo(g, local);
    if (!r) return;
    pintor_matriz(p, matriz_identidad());
    pintor_clip_reiniciar(p);
    pintor_clip_rect(p, rect_trasladar(recorte, -d->origen.x, -d->origen.y));
    if (rellena) {
        Color cr = (c_relleno.a < 1.0f)
                       ? (Color){c_relleno.r * c_relleno.a, c_relleno.g * c_relleno.a,
                                 c_relleno.b * c_relleno.a, c_relleno.a}
                       : c_relleno;
        pintor_color_relleno(p, cr);
        pintor_color_trazo(p, cr);
        if (syn_bold) {
            // Unir el glifo base y la copia desplazada en una sola ruta para
            // evitar doble opacidad en la zona de solape (negrita_translucida).
            Matriz local2 = local;
            local2.e += 0.035 * local.a;
            local2.f += 0.035 * local.b;
            Ruta *r_bold = ruta_de_glifo(g, local);
            if (r_bold) {
                ruta_glifo_anexar(r_bold, g, local2);
                pintor_rellenar(p, r_bold, REGLA_NO_NULA);
                ruta_libre(r_bold);
            } else {
                pintor_rellenar(p, r, REGLA_NO_NULA);
            }
        } else {
            pintor_rellenar(p, r, REGLA_NO_NULA);
        }
    }
    if (traza) {
        Color ct = (c_trazo.a < 1.0f)
                       ? (Color){c_trazo.r * c_trazo.a, c_trazo.g * c_trazo.a,
                                 c_trazo.b * c_trazo.a, c_trazo.a}
                       : c_trazo;
        pintor_color_relleno(p, ct);
        pintor_color_trazo(p, ct);
        pintor_grosor(p, grosor_px);
        pintor_extremo(p, (TipoExtremo)(extremo_t >= 0 && extremo_t <= 2 ? extremo_t : 0));
        pintor_union(p, (TipoUnion)(union_t >= 0 && union_t <= 2 ? union_t : 0));
        pintor_limite_miter(p, inglete_t > 0.0 ? inglete_t : 10.0);
        if (e->guion && e->nguion > 0) {
            double sc_g = matriz_escala(e->ctm);
            double g_esc[64];
            int ng = e->nguion < 64 ? e->nguion : 64;
            for (int gi = 0; gi < ng; gi++) g_esc[gi] = e->guion[gi] * sc_g;
            pintor_guion(p, g_esc, ng, e->fase * sc_g);
        } else {
            pintor_sin_guion(p);
        }
        pintor_trazar(p, r);
    }
    ruta_libre(r);
    marcar_sucio(d, recorte);
}

// Compone la caja de tinta de un glifo menor que un píxel directamente sobre
// LIENZO_U8 (sin crear Ruta ni invocar el rasterizador). Para F32 usa el pintor.
static void glifo_tinta_directo(DispositivoAnacleto *d, double cobertura,
                                Rect dev, Rect recorte, Color c) {
    if (!(cobertura > 0.0) || rect_vacio_p(recorte)) return;
    if (d->destino && lienzo_formato(d->destino) == LIENZO_U8) {
        Rect local = rect_trasladar(dev, -d->origen.x, -d->origen.y);
        Rect cl = rect_trasladar(recorte, -d->origen.x, -d->origen.y);
        double bx0 = fmax(local.x0, cl.x0), bx1 = fmin(local.x1, cl.x1);
        double by0 = fmax(local.y0, cl.y0), by1 = fmin(local.y1, cl.y1);
        if (!(bx1 > bx0) || !(by1 > by0)) return;
        int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
        int ix0 = (int)floor(bx0), iy0 = (int)floor(by0);
        int ix1 = (int)floor(bx1 - 1e-9), iy1 = (int)floor(by1 - 1e-9);
        if (ix1 < ix0) ix1 = ix0;
        if (iy1 < iy0) iy1 = iy0;
        if (ix0 < 0) ix0 = 0;
        if (iy0 < 0) iy0 = 0;
        if (ix1 >= lw) ix1 = lw - 1;
        if (iy1 >= lh) iy1 = lh - 1;
        if (ix0 > ix1 || iy0 > iy1) return;
        double cov = cobertura > 1.0 ? 1.0 : cobertura;
        float ca = c.a < 0.0f ? 0.0f : (c.a > 1.0f ? 1.0f : c.a);
        float ca_eff = (float)((double)ca * cov);
        if (!(ca_eff > 0.0f)) return;
        float cr = c.r < 0.0f ? 0.0f : (c.r > 1.0f ? 1.0f : c.r);
        float cg = c.g < 0.0f ? 0.0f : (c.g > 1.0f ? 1.0f : c.g);
        float cb = c.b < 0.0f ? 0.0f : (c.b > 1.0f ? 1.0f : c.b);
        int top_es_cmyk = (d->n_grupos > 0 && d->grupos[d->n_grupos - 1].es_cmyk);
        if (!top_es_cmyk && lw > 0 && lh > 0 && (size_t)lw * (size_t)lh <= 16777216u) {
            if (d->glifo_sub_activo &&
                (d->glifo_sub_destino != d->destino ||
                 d->glifo_sub_w != lw || d->glifo_sub_h != lh))
                glifo_sub_flush(d);
            if (!d->glifo_sub_activo) {
                size_t need = (size_t)lw * (size_t)lh * 4u;
                if (d->glifo_sub_acc_cap < need) {
                    float *na = a_calloc(need, sizeof(float));
                    if (na) {
                        free(d->glifo_sub_acc);
                        d->glifo_sub_acc = na;
                        d->glifo_sub_acc_cap = need;
                    }
                }
                if (d->glifo_sub_acc && d->glifo_sub_acc_cap >= need) {
                    d->glifo_sub_activo = 1;
                    d->glifo_sub_destino = d->destino;
                    d->glifo_sub_w = lw;
                    d->glifo_sub_h = lh;
                    d->glifo_sub_x0 = lw;
                    d->glifo_sub_y0 = lh;
                    d->glifo_sub_x1 = -1;
                    d->glifo_sub_y1 = -1;
                }
            }
            if (d->glifo_sub_activo) {
                int hit = 0;
                for (int y = iy0; y <= iy1; y++) {
                    double oy = fmin(by1, (double)y + 1.0) - fmax(by0, (double)y);
                    if (!(oy > 0.0)) continue;
                    float *ar = d->glifo_sub_acc + (size_t)y * (size_t)lw * 4u;
                    for (int x = ix0; x <= ix1; x++) {
                        double ox = fmin(bx1, (double)x + 1.0) - fmax(bx0, (double)x);
                        if (!(ox > 0.0)) continue;
                        float a = (float)(ox * oy) * ca_eff;
                        if (a > 1.0f) a = 1.0f;
                        float r_s = a * cr * 255.0f;
                        float g_s = a * cg * 255.0f;
                        float b_s = a * cb * 255.0f;
                        float ic = 1.0f - a;
                        float *acc = ar + (size_t)x * 4u;
                        acc[0] = r_s + ic * acc[0];
                        acc[1] = g_s + ic * acc[1];
                        acc[2] = b_s + ic * acc[2];
                        acc[3] = a + ic * acc[3];
                        hit = 1;
                    }
                }
                if (hit) {
                    if (ix0 < d->glifo_sub_x0) d->glifo_sub_x0 = ix0;
                    if (ix1 > d->glifo_sub_x1) d->glifo_sub_x1 = ix1;
                    if (iy0 < d->glifo_sub_y0) d->glifo_sub_y0 = iy0;
                    if (iy1 > d->glifo_sub_y1) d->glifo_sub_y1 = iy1;
                    marcar_sucio(d, recorte);
                }
                return;
            }
        }
        uint8_t *datos = lienzo_datos(d->destino);
        int paso = lienzo_paso(d->destino);
        for (int y = iy0; y <= iy1; y++) {
            double oy = fmin(by1, (double)y + 1.0) - fmax(by0, (double)y);
            if (!(oy > 0.0)) continue;
            uint8_t *fila = datos + (size_t)y * (size_t)paso;
            for (int x = ix0; x <= ix1; x++) {
                double ox = fmin(bx1, (double)x + 1.0) - fmax(bx0, (double)x);
                if (!(ox > 0.0)) continue;
                float a = (float)(ox * oy) * ca_eff;
                if (a > 1.0f) a = 1.0f;
                float ic = 1.0f - a;
                uint8_t *px = fila + (size_t)x * 4u;
                px[0] = (uint8_t)(a * cr * 255.0f + ic * px[0] + 0.5f);
                px[1] = (uint8_t)(a * cg * 255.0f + ic * px[1] + 0.5f);
                px[2] = (uint8_t)(a * cb * 255.0f + ic * px[2] + 0.5f);
                px[3] = (uint8_t)(a * 255.0f + ic * px[3] + 0.5f);
            }
        }
        marcar_sucio(d, recorte);
        return;
    }
    Pintor *p = pincel_de(d);
    if (!p) return;
    Rect local = rect_trasladar(dev, -d->origen.x, -d->origen.y);
    pintor_matriz(p, matriz_identidad());
    pintor_clip_reiniciar(p);
    pintor_clip_rect(p, rect_trasladar(recorte, -d->origen.x, -d->origen.y));
    Color c_pm = (c.a < 1.0f) ? (Color){c.r * c.a, c.g * c.a, c.b * c.a, c.a} : c;
    Color cc = color_con_alfa(c_pm, cobertura > 1.0 ? 1.0 : cobertura);
    pintor_color_relleno(p, cc);
    pintor_color_trazo(p, cc);
    Ruta *r = ruta_nueva();
    if (r) {
        ruta_rect(r, local.x0, local.y0, local.x1 - local.x0, local.y1 - local.y0);
        pintor_rellenar(p, r, REGLA_NO_NULA);
        ruta_libre(r);
    }
    marcar_sucio(d, recorte);
}

// Glifo menor que un píxel: se pinta su caja con alfa igual a la cobertura de
// tinta. El suavizado del rasterizador escala por lo que ocupa la caja dentro
// del píxel, así que el resultado es el área de tinta.
static void glifo_tinta(DispositivoAnacleto *d, Fuente *f, int unicode, Rect caja_em,
                        Rect dev, Rect recorte, Color c) {
    double caja_area = (caja_em.x1 - caja_em.x0) * (caja_em.y1 - caja_em.y0);
    if (!(caja_area > 0)) return;
    double cobertura = fuente_area_tinta(f, unicode, 1.0) / caja_area;
    if (cobertura > 1) cobertura = 1;
    glifo_tinta_directo(d, cobertura, dev, recorte, c);
}

typedef struct {
    const RutaGlifo *g;
    Matriz gm;
    Rect recorte;
    Color c_relleno, c_trazo;
    int rellena, traza, syn_bold;
    double grosor_px;
    int extremo_t, union_t;
    double inglete_t;
} OpGlifoCtx;

static void op_glifo_cb(DispositivoAnacleto *d, void *ctx) {
    const OpGlifoCtx *o = (const OpGlifoCtx *)ctx;
    glifo_pintar(d, o->g, o->gm, o->recorte, o->c_relleno, o->c_trazo,
                 o->rellena, o->traza, o->syn_bold, estado_actual(d),
                 o->grosor_px, o->extremo_t, o->union_t, o->inglete_t);
}

typedef struct {
    double cobertura;
    Rect dev, recorte;
    Color c;
} OpGlifoTintaCtx;

static void op_glifo_tinta_cb(DispositivoAnacleto *d, void *ctx) {
    const OpGlifoTintaCtx *o = (const OpGlifoTintaCtx *)ctx;
    glifo_tinta_directo(d, o->cobertura, o->dev, o->recorte, o->c);
}

static void texto(void *base, const Texto *t, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->saltar) return;  // contenido de una textura ya dibujada
    if (d->circ_activo || d->guion_activo || d->punto_activo ||
        d->trazo_rep_activo || d->im_sub_activo)
        circ_flush(d);
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;
    Estado *e = estado_actual(d);
    if (!d->destino || !t || !t->cadena || t->n == 0) return;
    e->toco_lienzo = 1;
    int en_ko = ko_activo(d);
    int en_ras = rastreo_activo(d);
    int aislar_el = en_ko || en_ras;
    int clip_rect = clip_todo_rect_alineado(clip, e->ctm);
    // ISO 32000-1 tabla 106: Tr=0 rellena, 1 traza, 2 ambos, 3 invisible,
    // 4-6 añaden recorte, 7 solo recorta.
    int mr = t->modo_render;
    int rellena = (mr == 0 || mr == 2 || mr == 4 || mr == 6);
    int traza = (mr == 1 || mr == 2 || mr == 5 || mr == 6);
    int recorta = (mr >= 4 && mr <= 7);
    if (!rellena && !traza && !recorta) return;  // modo 3: invisible

    // Descarta texto subpíxel antes de consultar diccionarios o fuentes. Se
    // compara al cuadrado (sin hypot): 0.04 es el umbral 0.2 al cuadrado.
    Matriz base_texto = matriz_mul(t->matriz, e->ctm);
    double s1 = base_texto.a * base_texto.a + base_texto.b * base_texto.b;
    double s2 = base_texto.c * base_texto.c + base_texto.d * base_texto.d;
    if (s1 < 0.04 && s2 < 0.04 && t->n <= 64u) return;
    Rect recorte_op = recorte_operacion(d, e, clip);
    if (rect_vacio_p(recorte_op)) return;

    FuenteGuardada *fg = t->fuente_obj ? fuente_guardada_de_objeto(d, t->fuente_obj) : NULL;
    size_t fg_idx = (fg && d->fuentes) ? (size_t)(fg - d->fuentes) : SIZE_MAX;
    Fuente *f = fg ? fg->fuente : e->fuente;
    if (!f) return;

    const PdfObj *subtipo = t->fuente_obj ? pdf_dict_get(t->fuente_obj, "Subtype") : NULL;
    const char *nombre_sub = subtipo ? pdf_nombre(subtipo) : NULL;
    int compuesta = nombre_sub && strcmp(nombre_sub, "Type0") == 0;
    const char *codificacion = codificacion_de(t->fuente_obj);
    if (!codificacion && fg && !fg->simbolica && nombre_sub &&
        (strcmp(nombre_sub, "Type1") == 0 || strcmp(nombre_sub, "MMType1") == 0))
        codificacion = "StandardEncoding";
    const PdfObj *enc_o =
        (!compuesta && t->fuente_obj) ? pdf_dict_get(t->fuente_obj, "Encoding") : NULL;
    const PdfObj *dif_o =
        (enc_o && pdf_tipo(enc_o) == PDF_DIC) ? pdf_dict_get(enc_o, "Differences") : NULL;
    int sin_base_enc = (enc_o == NULL) ||
                       (pdf_tipo(enc_o) == PDF_DIC && !pdf_dict_get(enc_o, "BaseEncoding"));
    int es_tipo1_o_mm = nombre_sub &&
                        (strcmp(nombre_sub, "Type1") == 0 || strcmp(nombre_sub, "MMType1") == 0);
    int texto_subpx =
        (!compuesta && !dif_o && fg && !recorta && (rellena || traza) && s1 < 1.0 && s2 < 1.0);

    Color ct_raw = (t->color_trazo.a > 0.0f) ? t->color_trazo : t->color;
    Color c_base = d->celda.sin_color_activo
                       ? (Color){d->celda.color_base.r, d->celda.color_base.g,
                                 d->celda.color_base.b, t->color.a}
                       : t->color;
    Color c_relleno = color_con_alfa(c_base, e->opacidad_relleno);
    Color c_trazo = color_con_alfa(d->celda.sin_color_activo ? d->celda.color_base : ct_raw,
                                   e->opacidad_trazo);
    int extremo_t = t->extremo_trazo;
    int union_t = t->union_trazo;
    double inglete_t = (t->inglete_trazo > 0.0) ? t->inglete_trazo : 10.0;
    double tc_em = (t->tamano != 0.0) ? (t->interletra / t->tamano) : 0.0;
    double tw_em = (t->tamano != 0.0) ? (t->interpalabra / t->tamano) : 0.0;
    double escala_w = matriz_escala(e->ctm);
    if (!(escala_w > 0.0) || !isfinite(escala_w)) escala_w = 1.0;
    double grosor_px;
    if (t->grosor_trazo < 0.0) {
        grosor_px = 1.0;
    } else {
        double grosor_u = (t->grosor_trazo > 0.0) ? t->grosor_trazo : e->grosor;
        grosor_px = grosor_u * escala_w;
        if (!(grosor_px > 0.0) || !isfinite(grosor_px)) grosor_px = 1.0;
    }
    double pad_trazo = traza ? grosor_px * 0.5 + 1.0 : 0.0;

    // Fuentes compuestas: reutiliza CMap, CIDToGIDMap y WMode guardados.
    const PdfObj *df_comp =
        compuesta ? pdf_array_get(pdf_dict_get(t->fuente_obj, "DescendantFonts"), 0) : NULL;
    const PdfObj *w2_comp = df_comp ? pdf_dict_get(df_comp, "W2") : NULL;
    const uint8_t *cid_a_gid = fg ? fg->cid_a_gid : NULL;
    size_t cid_a_gid_n = fg ? fg->cid_a_gid_n : 0;
    const CMap *cmap = fg ? fg->cmap : NULL;
    int wmode = (compuesta && fg) ? fg->wmode : 0;

    int usar_glifo_cache = (fg != NULL && rellena && !traza && !recorta &&
                            clip_rect && !aislar_el && !texto_subpx && d->destino &&
                            lienzo_formato(d->destino) == LIENZO_U8);
    int usar_glifo_cache_trazo = (fg != NULL && traza && !recorta &&
                                  clip_rect && !aislar_el &&
                                  (!t->guion_trazo || t->n_guion_trazo == 0) &&
                                  grosor_px > 0.0 && grosor_px < 1024.0 &&
                                  (union_t != 0 || fabs(inglete_t - 10.0) < 1e-6) &&
                                  d->destino && lienzo_formato(d->destino) == LIENZO_U8);
    int est_sust = (fg != NULL && fg->es_fallback) ? fuente_estilo_sustituta(f) : 0;
    int syn_bold = (fg != NULL && fg->es_fallback && fg->es_negrita && !(est_sust & 1));
    double syn_slant = (fg != NULL && fg->es_fallback && fg->es_cursiva && !(est_sust & 2))
                           ? 0.212
                           : 0.0;
    Rect sucio_texto = rect_vacio();
    double avance = 0, avance_y = 0;
    for (size_t i = 0; i < t->n;) {
        e = estado_actual(d);
        fg = fg_idx < d->n_fuentes ? &d->fuentes[fg_idx] : NULL;
        uint32_t cid_val = 0;
        uint32_t raw_cod = 0;
        int codigo, paso, cid_ok = 1;
        if (compuesta) {
            if (cmap) {
                size_t cons = 0;
                cid_ok = cmap_decodificar(cmap, t->cadena + i, t->n - i, &cid_val, &cons);
                if (cons == 0) cons = 1;
                codigo = (int)(cid_val & 0xFFFFu);
                paso = (int)cons;
            } else if (i + 1 < t->n) {
                codigo = ((int)t->cadena[i] << 8) | (int)t->cadena[i + 1];
                cid_val = (uint32_t)codigo;
                paso = 2;
            } else {
                codigo = t->cadena[i];
                cid_val = (uint32_t)codigo;
                paso = 1;
            }
            for (int bi = 0; bi < paso && i + (size_t)bi < t->n; bi++)
                raw_cod = (raw_cod << 8) | t->cadena[i + (size_t)bi];
        } else {
            codigo = t->cadena[i];
            raw_cod = (uint32_t)(codigo & 255);
            paso = 1;
        }
        // Acierto rápido pre-resolución (tipo_id = 3) para TODAS las fuentes
        // (simples, compuestas, /Differences, /ToUnicode, simbólicas y fallback).
        uint32_t fast_key_id = compuesta ? ((fg && fg->es_fallback && fg->to_unicode)
                                                ? raw_cod
                                                : cid_val)
                                         : (uint32_t)(codigo & 255);
        int fast_key_ok = (usar_glifo_cache && !wmode &&
                           (!compuesta || cid_ok || (fg->es_fallback && fg->to_unicode)));
        if (fast_key_ok && fg->glifos_cache) {
            Matriz gm_c = matriz_mul(traslacion(avance, 0), base_texto);
            GlifoBitKey gk;
            int ix_c = 0, iy_c = 0;
            double fx_c = 0.0, fy_c = 0.0;
            if (glifo_key_armar(fast_key_id, 3, gm_c, d->origen,
                                &gk, &ix_c, &iy_c, &fx_c, &fy_c)) {
                const GlifoBit *ent = &fg->glifos_cache[glifo_bit_slot(&gk)];
                if (ent->ocupado == 1 && glifo_bit_igual(&ent->key, &gk)) {
                    if (ent->alfa) {
                        if (d->glifo_sub_activo) glifo_sub_flush(d);
                        glifo_bit_blit(d, ent, ix_c, iy_c, recorte_op, c_relleno,
                                       &sucio_texto);
                    }
                    avance += ent->avance + tc_em + ((paso == 1 && t->cadena[i] == 0x20) ? tw_em : 0.0);
                    i += (size_t)paso;
                    continue;
                }
            }
        }
        if (texto_subpx) {
            int uc = codigo_unicode(codificacion, codigo);
            if (uc >= 0 && uc < 128) {
                if (!fg->subpx) fg->subpx = a_calloc(128, sizeof *fg->subpx);
                if (fg->subpx) {
                    SubpxGlifo *sg = &fg->subpx[uc];
                    if (sg->estado == 0) {
                        double av_afm = (fg->es_fallback && fg->std14_idx >= 0)
                                            ? fuente_std14_ancho(fg->std14_idx, codigo, uc)
                                            : -1.0;
                        sg->avance = av_afm > 0.0 ? av_afm : fuente_avance(f, uc);
                        if (fg->es_fallback &&
                            (uc == ' ' || uc == '\t' || uc == '\n' || uc == '\r')) {
                            sg->estado = 1;
                        } else {
                            RutaGlifo gs;
                            Rect gc;
                            glifo_inicia(&gs);
                            int gr = fuente_glifo(f, uc, &gs, &gc);
                            glifo_libre(&gs);
                            double ga = gr > 0 ? (gc.x1 - gc.x0) * (gc.y1 - gc.y0) : 0.0;
                            if (ga > 0.0) {
                                double cov = fuente_area_tinta(f, uc, 1.0) / ga;
                                if (cov > 1.0) cov = 1.0;
                                sg->caja = gc;
                                sg->cobertura = cov;
                                sg->estado = cov > 0.0 ? 2 : 1;
                            } else {
                                sg->estado = 1;
                            }
                        }
                    }
                    if (sg->estado == 1) {
                        double av_s = (fg->tiene_anchos_simple && fg->tiene_ancho[codigo & 255])
                                          ? fg->anchos[codigo & 255] / 1000.0
                                          : sg->avance;
                        avance += av_s + tc_em + ((paso == 1 && t->cadena[i] == 0x20) ? tw_em : 0.0);
                        i += (size_t)paso;
                        continue;
                    }
                    Matriz gm = matriz_mul(traslacion(avance, 0), base_texto);
                    Rect dev = caja_transformada(sg->caja, gm);
                    if (rect_vacio_p(dev)) {
                        double av_s = (fg->tiene_anchos_simple && fg->tiene_ancho[codigo & 255])
                                          ? fg->anchos[codigo & 255] / 1000.0
                                          : sg->avance;
                        avance += av_s + tc_em + ((paso == 1 && t->cadena[i] == 0x20) ? tw_em : 0.0);
                        i += (size_t)paso;
                        continue;
                    }
                    if ((dev.x1 - dev.x0) < 1.0 && (dev.y1 - dev.y0) < 1.0) {
                        Rect recorte = rect_interseca(dev, recorte_op);
                        if (!rect_vacio_p(recorte)) {
                            Color ct = rellena ? c_relleno : c_trazo;
                            if (!clip_rect || aislar_el) {
                                OpGlifoTintaCtx og = {
                                    sg->cobertura, dev, recorte,
                                    aislar_el ? (Color){ct.r, ct.g, ct.b, 1.0f} : ct,
                                };
                                float elem_op = ct.a < 0.0f ? 0.0f : (ct.a > 1.0f ? 1.0f : ct.a);
                                operar_con_mascara_o_ko(d, e, clip, recorte, !clip_rect,
                                                        en_ko, elem_op, op_glifo_tinta_cb, &og);
                            } else {
                                glifo_tinta_directo(d, sg->cobertura, dev, recorte, ct);
                            }
                        }
                        double av_s = (fg->tiene_anchos_simple && fg->tiene_ancho[codigo & 255])
                                          ? fg->anchos[codigo & 255] / 1000.0
                                          : sg->avance;
                        avance += av_s + tc_em + ((paso == 1 && t->cadena[i] == 0x20) ? tw_em : 0.0);
                        i += (size_t)paso;
                        continue;
                    }
                }
            }
        }
        RutaGlifo g;
        Rect caja;
        glifo_inicia(&g);
        int res;
        double av;
        double w_nat = 0.0;
        int unicode = 0;
        const char *gn = NULL;
        double vx = 0, vy = 0, wy = 0;
        uint32_t cache_id = 0;
        uint8_t cache_tipo = 0;
        int cache_ok_id = 0;
        if (compuesta) {
            if (!cid_ok && !(fg && fg->es_fallback && fg->to_unicode)) {
                i += (size_t)paso;
                continue;
            }
            if (fg && (fg->es_cjk_fallback || fg->es_fallback)) {
                int u_fb = -1;
                if (fg->to_unicode) {
                    uint32_t uni[4] = {0};
                    int nu = cmap_unicode(fg->to_unicode, raw_cod, uni, 4);
                    if (nu <= 0 && cid_ok) nu = cmap_unicode(fg->to_unicode, cid_val, uni, 4);
                    if (nu > 0) u_fb = (int)uni[0];
                }
                if (u_fb < 0 && fg->es_utf16_be) {
                    if (paso == 4 && i + 3 < t->n) {
                        uint32_t hi = ((uint32_t)t->cadena[i] << 8) | t->cadena[i + 1];
                        uint32_t lo = ((uint32_t)t->cadena[i + 2] << 8) | t->cadena[i + 3];
                        if (hi >= 0xD800u && hi <= 0xDBFFu && lo >= 0xDC00u && lo <= 0xDFFFu)
                            u_fb = (int)(0x10000u + ((hi - 0xD800u) << 10) + (lo - 0xDC00u));
                    } else if (paso == 2 && (raw_cod < 0xD800u || raw_cod > 0xDFFFu)) {
                        u_fb = (int)raw_cod;
                    }
                }
                if (u_fb < 0 && cid_ok && fg->cjk_orden > 0 && fg->cjk_orden < 5) {
                    static const char *const ord_names[5] = {
                        NULL, "Japan1", "GB1", "CNS1", "Korea1"
                    };
                    uint32_t u_cid = cmap_cid_a_unicode(ord_names[fg->cjk_orden], cid_val);
                    if (u_cid > 0) u_fb = (int)u_cid;
                }
                if (u_fb < 0 && cid_val >= 0x20u) u_fb = (int)cid_val;
                if (fg->rangos_w || fg->dw != 1000.0) {
                    av = ancho_cid_de(fg, cid_val) / 1000.0;
                } else if (fg->std14_idx >= 0 && u_fb >= 0) {
                    double av_afm = fuente_std14_ancho(fg->std14_idx, u_fb, u_fb);
                    av = av_afm > 0.0 ? av_afm : (fg->es_cjk_fallback ? 1.0 : fuente_avance(f, u_fb));
                } else {
                    av = fg->es_cjk_fallback ? 1.0 : (u_fb >= 0 ? fuente_avance(f, u_fb) : 1.0);
                    if (!(av > 0.0)) av = 1.0;
                }
                if (u_fb >= 0) w_nat = fuente_avance(f, u_fb);
                if (u_fb == ' ' || u_fb == '\t' || u_fb == '\n' || u_fb == '\r')
                    res = 0;
                else if (u_fb >= 0)
                    res = fuente_glifo(f, u_fb, &g, &caja);
                else
                    res = 0;
                if (wmode) {
                    vx = av * 500.0;
                    vy = fg->dw2[0];
                    wy = fg->dw2[1];
                    w2_buscar(w2_comp, cid_val, &vx, &vy, &wy);
                    vx /= 1000.0;
                    vy /= 1000.0;
                    wy /= 1000.0;
                }
            } else if (!cid_a_gid && fuente_es_cff_cid(f)) {
                int cid_i = cid_val <= (uint32_t)INT_MAX ? (int)cid_val : -1;
                if (fg && (fg->rangos_w || fg->dw != 1000.0)) {
                    av = ancho_cid_de(fg, cid_val) / 1000.0;
                } else {
                    av = cid_i >= 0 ? fuente_avance_cid(f, cid_i) : 0.0;
                    if (!(av > 0)) av = 1.0;
                }
                cache_id = cid_val;
                cache_tipo = 2;
                cache_ok_id = (cid_i >= 0);
                if (wmode) {
                    vx = av * 500.0;
                    vy = fg ? fg->dw2[0] : 880.0;
                    wy = fg ? fg->dw2[1] : -1000.0;
                    w2_buscar(w2_comp, cid_val, &vx, &vy, &wy);
                    vx /= 1000.0;
                    vy /= 1000.0;
                    wy /= 1000.0;
                }
                if (usar_glifo_cache && wmode && cache_ok_id && fg->glifos_cache) {
                    Matriz gm_c = matriz_mul(traslacion(avance - vx, avance_y - vy), base_texto);
                    GlifoBitKey gk;
                    int ix_c = 0, iy_c = 0;
                    double fx_c = 0.0, fy_c = 0.0;
                    if (glifo_key_armar(cache_id, cache_tipo, gm_c, d->origen,
                                        &gk, &ix_c, &iy_c, &fx_c, &fy_c)) {
                        const GlifoBit *ent = &fg->glifos_cache[glifo_bit_slot(&gk)];
                        if (ent->ocupado == 1 && glifo_bit_igual(&ent->key, &gk)) {
                            if (ent->alfa) {
                                if (d->glifo_sub_activo) glifo_sub_flush(d);
                                glifo_bit_blit(d, ent, ix_c, iy_c, recorte_op, c_relleno,
                                               &sucio_texto);
                            }
                            avance_y += wy + tc_em + ((paso == 1 && t->cadena[i] == 0x20) ? tw_em : 0.0);
                            i += (size_t)paso;
                            continue;
                        }
                    }
                }
                res = cid_i >= 0 ? fuente_glifo_cid(f, cid_i, &g, &caja) : 0;
            } else {
                int gid = (int)cid_val;
                if (cid_a_gid && cid_val < cid_a_gid_n / 2u)
                    gid = ((int)cid_a_gid[2u * cid_val] << 8) | cid_a_gid[2u * cid_val + 1];
                if (fg && (fg->rangos_w || fg->dw != 1000.0)) {
                    av = ancho_cid_de(fg, cid_val) / 1000.0;
                } else {
                    av = fuente_avance_gid(f, gid);
                    if (!(av > 0)) av = 1.0;
                }
                int gid_canon = fuente_gid_canonico(f, gid);
                cache_id = (uint32_t)gid_canon;
                cache_tipo = 1;
                cache_ok_id = (gid_canon >= 0);
                fast_key_ok = 0;
                if (wmode) {
                    vx = av * 500.0;
                    vy = fg ? fg->dw2[0] : 880.0;
                    wy = fg ? fg->dw2[1] : -1000.0;
                    w2_buscar(w2_comp, cid_val, &vx, &vy, &wy);
                    vx /= 1000.0;
                    vy /= 1000.0;
                    wy /= 1000.0;
                }
                if (usar_glifo_cache && cache_ok_id && fg->glifos_cache) {
                    Matriz gm_c = wmode ? matriz_mul(traslacion(avance - vx, avance_y - vy), base_texto)
                                        : matriz_mul(traslacion(avance, 0), base_texto);
                    GlifoBitKey gk;
                    int ix_c = 0, iy_c = 0;
                    double fx_c = 0.0, fy_c = 0.0;
                    if (glifo_key_armar(cache_id, cache_tipo, gm_c, d->origen,
                                        &gk, &ix_c, &iy_c, &fx_c, &fy_c)) {
                        const GlifoBit *ent = &fg->glifos_cache[glifo_bit_slot(&gk)];
                        if (ent->ocupado == 1 && glifo_bit_igual(&ent->key, &gk)) {
                            if (ent->alfa) {
                                if (d->glifo_sub_activo) glifo_sub_flush(d);
                                glifo_bit_blit(d, ent, ix_c, iy_c, recorte_op, c_relleno,
                                               &sucio_texto);
                            }
                            if (wmode)
                                avance_y += wy + tc_em + ((paso == 1 && t->cadena[i] == 0x20) ? tw_em : 0.0);
                            else
                                avance += av + tc_em + ((paso == 1 && t->cadena[i] == 0x20) ? tw_em : 0.0);
                            i += (size_t)paso;
                            continue;
                        }
                    }
                }
                // Un GID no es un carácter: no se descarta como espacio en blanco.
                res = fuente_glifo_gid(f, gid, &g, &caja);
            }
        } else {
            unicode = codigo_unicode(codificacion, codigo);
            gn = dif_o ? diferencia_nombre(t->fuente_obj, codigo) : NULL;
            int u_metric = unicode;
            if (gn) {
                int u_gn = nombre_glifo_a_unicode(gn);
                if (u_gn >= 0) u_metric = u_gn;
            }
            w_nat = fuente_avance(f, u_metric);
            if (fg && fg->tiene_anchos_simple && fg->tiene_ancho[codigo & 255]) {
                av = fg->anchos[codigo & 255] / 1000.0;
            } else if (fg && fg->es_fallback && fg->std14_idx >= 0) {
                double av_afm = fuente_std14_ancho(fg->std14_idx, codigo, u_metric);
                av = av_afm > 0.0 ? av_afm : w_nat;
            } else {
                av = w_nat;
            }
            int resuelto_vacio = 0;
            if (gn) {
                int u_gn = nombre_glifo_a_unicode(gn);
                if (!(fg && fg->es_fallback && u_gn < 0))
                    res = fuente_glifo_nombre(f, gn, &g, &caja);
                else
                    res = 0;
                if (u_gn >= 0) unicode = u_gn;
                if (res <= 0 && (fg && fg->es_fallback)) {
                    if (u_gn >= 0 && u_gn != ' ' && u_gn != '\t' &&
                        u_gn != '\n' && u_gn != '\r')
                        res = fuente_glifo(f, u_gn, &g, &caja);
                }
                if (res <= 0 && (strcmp(gn, "space") == 0 || strcmp(gn, ".notdef") == 0)) {
                    resuelto_vacio = 1;
                } else if (res <= 0) {
                    if (!(fg && fg->es_fallback)) {
                        int gid_s = fuente_glifo_por_cod_simbolico(f, codigo);
                        if (gid_s > 0) {
                            res = fuente_glifo_gid(f, gid_s, &g, &caja);
                            if (res <= 0) resuelto_vacio = 1;
                        }
                    } else if (u_gn < 0 && unicode >= 0 &&
                               unicode != ' ' && unicode != '\t' &&
                               unicode != '\n' && unicode != '\r') {
                        res = fuente_glifo(f, unicode, &g, &caja);
                    }
                }
            } else if (fg && !fg->es_fallback && sin_base_enc &&
                       (fg->simbolica || es_tipo1_o_mm)) {
                int gid = fuente_glifo_por_cod_simbolico(f, codigo);
                if (gid > 0) {
                    res = fuente_glifo_gid(f, gid, &g, &caja);
                    if (res <= 0) resuelto_vacio = 1;
                } else {
                    res = fuente_glifo(f, unicode, &g, &caja);
                }
            } else {
                // Solo omitir espacios en fuentes de respaldo; una fuente
                // incrustada puede definir contorno propio para 0x20.
                if (fg && fg->es_fallback &&
                    (unicode == ' ' || unicode == '\t' || unicode == '\n' ||
                     unicode == '\r')) {
                    res = 0;
                } else {
                    res = fuente_glifo(f, unicode, &g, &caja);
                }
                if (unicode >= 0) {
                    cache_id = (uint32_t)unicode;
                    cache_tipo = 0;
                    cache_ok_id = 1;
                }
            }
            if (res <= 0 && !resuelto_vacio && fg && fg->to_unicode &&
                (!gn || (strcmp(gn, "space") != 0 && strcmp(gn, ".notdef") != 0))) {
                uint32_t uni[4] = {0};
                if (cmap_unicode(fg->to_unicode, (uint32_t)codigo, uni, 4) > 0) {
                    int u_tu = (int)uni[0];
                    if (u_tu != ' ' && u_tu != '\t' && u_tu != '\n' &&
                        u_tu != '\r' && u_tu != 0xA0) {
                        res = fuente_glifo(f, u_tu, &g, &caja);
                        if (res > 0) w_nat = fuente_avance(f, u_tu);
                    }
                }
            }
        }
        Matriz gm = wmode ? matriz_mul(traslacion(avance - vx, avance_y - vy), base_texto)
                          : matriz_mul(traslacion(avance, 0), base_texto);
        if (res <= 0) {
            if (usar_glifo_cache && (fast_key_ok || (cache_ok_id && cache_tipo == 1))) {
                uint32_t kid = fast_key_ok ? fast_key_id : cache_id;
                uint8_t ktipo = fast_key_ok ? 3 : cache_tipo;
                GlifoBitKey gk;
                int ix_c = 0, iy_c = 0;
                double fx_c = 0.0, fy_c = 0.0;
                if (glifo_key_armar(kid, ktipo, gm, d->origen,
                                    &gk, &ix_c, &iy_c, &fx_c, &fy_c))
                    glifo_bit_guardar_vacio(d, fg, &gk, av);
            }
            glifo_libre(&g);
            if (wmode) avance_y += wy + tc_em + ((paso == 1 && t->cadena[i] == 0x20) ? tw_em : 0.0);
            else avance += av + tc_em + ((paso == 1 && t->cadena[i] == 0x20) ? tw_em : 0.0);
            i += (size_t)paso;
            continue;
        }
        // Escalado métrico horizontal + cursiva sintética solo para fuentes de respaldo.
        double syn_sx = 1.0;
        if (fg && fg->es_fallback && av > 0.0 && w_nat > 0.0) {
            double ratio = av / w_nat;
            if (isfinite(ratio) && fabs(ratio - 1.0) > 0.08) {
                if (ratio < 0.55) ratio = 0.55;
                else if (ratio > 1.45) ratio = 1.45;
                syn_sx = ratio;
            }
        }
        Matriz gm_draw = (syn_sx != 1.0 || syn_slant != 0.0)
                             ? matriz_mul((Matriz){syn_sx, 0.0, syn_slant, 1.0, 0.0, 0.0}, gm)
                             : gm;
        {
            Rect dev = caja_transformada(caja, gm_draw);
            if (syn_bold && !rect_vacio_p(dev)) {
                double bdx = 0.035 * gm_draw.a, bdy = 0.035 * gm_draw.b;
                if (bdx < 0.0) dev.x0 += bdx; else dev.x1 += bdx;
                if (bdy < 0.0) dev.y0 += bdy; else dev.y1 += bdy;
            }
            if (pad_trazo > 0.0 && !rect_vacio_p(dev)) {
                dev.x0 -= pad_trazo;
                dev.y0 -= pad_trazo;
                dev.x1 += pad_trazo;
                dev.y1 += pad_trazo;
            }
            if (!rect_vacio_p(dev)) {
                Rect recorte = rect_interseca(dev, recorte_op);
                if (!rect_vacio_p(recorte)) {
                    if (rellena || traza) {
                        if (!compuesta && !gn && !traza && !syn_bold &&
                            (dev.x1 - dev.x0) < 1 && (dev.y1 - dev.y0) < 1) {
                            if (!clip_rect || aislar_el) {
                                double caja_area = (caja.x1 - caja.x0) * (caja.y1 - caja.y0);
                                double cob = caja_area > 0 ? fuente_area_tinta(f, unicode, 1.0) / caja_area : 0.0;
                                if (cob > 1.0) cob = 1.0;
                                Color ct = rellena ? c_relleno : c_trazo;
                                OpGlifoTintaCtx og = {
                                    cob, dev, recorte,
                                    aislar_el ? (Color){ct.r, ct.g, ct.b, 1.0f} : ct,
                                };
                                float elem_op = ct.a < 0.0f ? 0.0f : (ct.a > 1.0f ? 1.0f : ct.a);
                                operar_con_mascara_o_ko(d, e, clip, recorte, !clip_rect,
                                                        en_ko, elem_op, op_glifo_tinta_cb, &og);
                            } else {
                                glifo_tinta(d, f, unicode, caja, dev, recorte,
                                            rellena ? c_relleno : c_trazo);
                            }
                        } else if (!clip_rect && !aislar_el) {
                            if (d->glifo_sub_activo) glifo_sub_flush(d);
                            OpGlifoCtx og = {&g, gm_draw, recorte, c_relleno, c_trazo,
                                             rellena, traza, syn_bold, grosor_px, extremo_t,
                                             union_t, inglete_t};
                            operar_con_mascara_o_ko(d, e, clip, recorte, 1, 0,
                                                    1.0f, op_glifo_cb, &og);
                        } else if (aislar_el) {
                            if (d->glifo_sub_activo) glifo_sub_flush(d);
                            if (rellena) {
                                Color cr = {c_relleno.r, c_relleno.g, c_relleno.b, 1.0f};
                                float op = c_relleno.a < 0.0f ? 0.0f : (c_relleno.a > 1.0f ? 1.0f : c_relleno.a);
                                OpGlifoCtx og = {&g, gm_draw, recorte, cr, cr, 1, 0, syn_bold,
                                                 grosor_px, extremo_t, union_t, inglete_t};
                                operar_con_mascara_o_ko(d, e, clip, recorte, !clip_rect, en_ko,
                                                        op, op_glifo_cb, &og);
                            }
                            if (traza) {
                                Color ct = {c_trazo.r, c_trazo.g, c_trazo.b, 1.0f};
                                float op = c_trazo.a < 0.0f ? 0.0f : (c_trazo.a > 1.0f ? 1.0f : c_trazo.a);
                                OpGlifoCtx og = {&g, gm_draw, recorte, ct, ct, 0, 1, 0,
                                                 grosor_px, extremo_t, union_t, inglete_t};
                                operar_con_mascara_o_ko(d, e, clip, recorte, !clip_rect, en_ko,
                                                        op, op_glifo_cb, &og);
                            }
                        } else {
                            if (d->glifo_sub_activo) glifo_sub_flush(d);
                            int pintado_cache = 0;
                            if (usar_glifo_cache && (fast_key_ok || cache_ok_id)) {
                                uint32_t kid = fast_key_ok ? fast_key_id : cache_id;
                                uint8_t ktipo = fast_key_ok ? 3 : cache_tipo;
                                GlifoBitKey gk;
                                int ix_c = 0, iy_c = 0;
                                double fx_c = 0.0, fy_c = 0.0;
                                if (glifo_key_armar(kid, ktipo, gm, d->origen,
                                                    &gk, &ix_c, &iy_c, &fx_c, &fy_c)) {
                                    pintado_cache = glifo_bit_guardar_y_blit(
                                        d, fg, &gk, ix_c, iy_c, fx_c, fy_c,
                                        &g, caja, gm_draw, syn_bold, av, recorte,
                                        c_relleno, &sucio_texto);
                                }
                            } else if (usar_glifo_cache_trazo && cache_ok_id && !rellena) {
                                pintado_cache = glifo_bit_trazo_blit(
                                    d, fg, cache_id, cache_tipo, gm, &g, caja, gm_draw,
                                    grosor_px, extremo_t, union_t, inglete_t, av, recorte,
                                    c_trazo, &sucio_texto);
                            } else if (usar_glifo_cache_trazo && cache_ok_id && rellena) {
                                GlifoBitKey gk;
                                int ix_c = 0, iy_c = 0;
                                double fx_c = 0.0, fy_c = 0.0;
                                int ok_r = 0;
                                if (glifo_key_armar(cache_id, cache_tipo, gm, d->origen,
                                                    &gk, &ix_c, &iy_c, &fx_c, &fy_c)) {
                                    const GlifoBit *ent = fg->glifos_cache
                                                              ? &fg->glifos_cache[glifo_bit_slot(&gk)]
                                                              : NULL;
                                    if (ent && ent->ocupado == 1 && glifo_bit_igual(&ent->key, &gk)) {
                                        if (ent->alfa)
                                            glifo_bit_blit(d, ent, ix_c, iy_c, recorte,
                                                           c_relleno, &sucio_texto);
                                        ok_r = 1;
                                    } else {
                                        ok_r = glifo_bit_guardar_y_blit(
                                            d, fg, &gk, ix_c, iy_c, fx_c, fy_c,
                                            &g, caja, gm_draw, syn_bold, av, recorte,
                                            c_relleno, &sucio_texto);
                                    }
                                }
                                if (ok_r) {
                                    pintado_cache = glifo_bit_trazo_blit(
                                        d, fg, cache_id, cache_tipo, gm, &g, caja, gm_draw,
                                        grosor_px, extremo_t, union_t, inglete_t, av, recorte,
                                        c_trazo, &sucio_texto);
                                    if (!pintado_cache) {
                                        Estado e_txt = *e;
                                        e_txt.guion = NULL;
                                        e_txt.nguion = 0;
                                        e_txt.fase = 0.0;
                                        glifo_pintar(d, &g, gm_draw, recorte, c_relleno, c_trazo,
                                                     0, 1, 0, &e_txt, grosor_px, extremo_t,
                                                     union_t, inglete_t);
                                        pintado_cache = 1;
                                    }
                                }
                            }
                            if (!pintado_cache) {
                                Estado e_txt = *e;
                                if (t->guion_trazo && t->n_guion_trazo > 0) {
                                    e_txt.guion = t->guion_trazo;
                                    e_txt.nguion = t->n_guion_trazo;
                                    e_txt.fase = t->fase_trazo;
                                } else {
                                    e_txt.guion = NULL;
                                    e_txt.nguion = 0;
                                    e_txt.fase = 0.0;
                                }
                                glifo_pintar(d, &g, gm_draw, recorte, c_relleno, c_trazo,
                                             rellena, traza, syn_bold, &e_txt, grosor_px, extremo_t,
                                             union_t, inglete_t);
                            }
                        }
                    }
                }
            }
        }
        glifo_libre(&g);
        if (wmode) avance_y += wy + tc_em + ((paso == 1 && t->cadena[i] == 0x20) ? tw_em : 0.0);
        else avance += av + tc_em + ((paso == 1 && t->cadena[i] == 0x20) ? tw_em : 0.0);
        i += (size_t)paso;
    }
    if (!rect_vacio_p(sucio_texto)) marcar_sucio(d, sucio_texto);
    // El recorte de texto (Tr 4-7) lo registra el intérprete en su pila de
    // recortes y q/Q lo restaura; el dispositivo no acumula nada.
}

// ------------------------------------------------------------------ sombreados

// Un valor de muestra de BitsPerSample bits del flujo de una función tipo 0.
static double muestra_bits(const FuncionPdf *f, size_t indice) {
    int b = f->bits_muestra;
    if (b <= 0 || b > 32) return 0;
    size_t bit = indice * (size_t)b;
    size_t byte = bit >> 3;
    int desfase = (int)(bit & 7);
    uint64_t v = 0;
    int leidos = 0;
    while (leidos < b) {
        size_t pos = byte + (size_t)((desfase + leidos) >> 3);
        if (pos >= f->n_muestras) return 0;
        int disponible = 8 - ((desfase + leidos) & 7);
        int tomo = b - leidos < disponible ? b - leidos : disponible;
        int trozo = (f->muestras[pos] >> (disponible - tomo)) & ((1 << tomo) - 1);
        v = (v << tomo) | (uint64_t)trozo;
        leidos += tomo;
    }
    double maximo = (double)((UINT64_C(1) << b) - 1);
    return maximo > 0 ? (double)v / maximo : 0;
}

static double limita(double v, double a, double b) {
    if (a > b) {
        double t = a;
        a = b;
        b = t;
    }
    return v < a ? a : (v > b ? b : v);
}

static void funcion_eval_prof(const FuncionPdf *f, const double *in, int n_in,
                              double *out, int prof) {
    if (!f || prof > 18) return;
    for (int k = 0; k < f->n_salida; k++) out[k] = 0;
    if (f->tipo == 5) {
        if (!f->hijos) return;
        for (int k = 0; k < f->n_hijos && k < f->n_salida; k++) {
            double tmp_sub[FUNCION_MAX_DIM] = {0};
            if (f->hijos[k]) funcion_eval_prof(f->hijos[k], in, n_in, tmp_sub, prof + 1);
            out[k] = tmp_sub[0];
        }
        return;
    }
    double x[FUNCION_MAX_DIM] = {0};
    for (int i = 0; i < f->n_entrada && i < FUNCION_MAX_DIM; i++) {
        double v = (in && i < n_in) ? in[i] : 0.0;
        x[i] = limita(v, f->dominio[2 * i], f->dominio[2 * i + 1]);
    }

    switch (f->tipo) {
        case 0: {
            if (!f->muestras || f->n_dim < 1) return;
            int i0[FUNCION_MAX_DIM], i1[FUNCION_MAX_DIM];
            double fraccion[FUNCION_MAX_DIM];
            for (int i = 0; i < f->n_dim; i++) {
                double d0 = f->dominio[2 * i], d1 = f->dominio[2 * i + 1];
                double t = d1 != d0 ? (x[i] - d0) / (d1 - d0) : 0;
                t = limita(t, 0, 1);
                double u = f->codifica[2 * i] + t * (f->codifica[2 * i + 1] - f->codifica[2 * i]);
                int maximo = f->tam[i] - 1;
                if (!(u > 0)) u = 0;
                if (u > maximo) u = maximo;
                i0[i] = (int)floor(u);
                i1[i] = i0[i] < maximo ? i0[i] + 1 : i0[i];
                fraccion[i] = u - i0[i];
            }
            int activos[FUNCION_MAX_DIM];
            int n_activos = 0;
            size_t base_idx = 0;
            for (int i = 0; i < f->n_dim; i++) {
                base_idx = base_idx * (size_t)f->tam[i] + (size_t)i0[i];
                if (i0[i] != i1[i] && fraccion[i] > 0.0 && fraccion[i] < 1.0 && n_activos < 16) {
                    activos[n_activos++] = i;
                } else if (i0[i] != i1[i] && fraccion[i] >= 1.0) {
                    // exact upper corner on this axis
                    i0[i] = i1[i];
                }
            }
            if (n_activos == 0) {
                // ISO 32000-1 §7.10.2: la primera entrada (i = 0) varía más rápido.
                size_t indice = 0;
                for (int i = f->n_dim - 1; i >= 0; i--)
                    indice = indice * (size_t)f->tam[i] + (size_t)i0[i];
                for (int k = 0; k < f->n_salida; k++) {
                    double v = muestra_bits(f, indice * (size_t)f->n_salida + (size_t)k);
                    out[k] = f->decodifica[2 * k] +
                             v * (f->decodifica[2 * k + 1] - f->decodifica[2 * k]);
                }
            } else {
                int esquinas = 1 << n_activos;
                for (int esq = 0; esq < esquinas; esq++) {
                    size_t indice = 0;
                    double peso = 1.0;
                    int idx_dim[FUNCION_MAX_DIM];
                    for (int i = 0; i < f->n_dim; i++) idx_dim[i] = i0[i];
                    for (int a = 0; a < n_activos; a++) {
                        int d_i = activos[a];
                        int bit = (esq >> a) & 1;
                        idx_dim[d_i] = bit ? i1[d_i] : i0[d_i];
                        peso *= bit ? fraccion[d_i] : 1.0 - fraccion[d_i];
                    }
                    if (peso == 0.0) continue;
                    // ISO 32000-1 §7.10.2: la primera entrada (i = 0) varía más rápido.
                    for (int i = f->n_dim - 1; i >= 0; i--)
                        indice = indice * (size_t)f->tam[i] + (size_t)idx_dim[i];
                    for (int k = 0; k < f->n_salida; k++) {
                        double v = muestra_bits(f, indice * (size_t)f->n_salida + (size_t)k);
                        out[k] += peso * (f->decodifica[2 * k] +
                                          v * (f->decodifica[2 * k + 1] - f->decodifica[2 * k]));
                    }
                }
            }
            break;
        }
        case 2: {
            // ISO 32000-1 §7.10.3: y_j = C0_j + x^N * (C1_j - C0_j), con x
            // ya acotado a [Domain_0, Domain_1].
            double v = x[0];
            double t;
            if (v < 0.0 && f->exponente != floor(f->exponente)) t = 0.0;
            else if (v == 0.0 && f->exponente < 0.0) t = 0.0;
            else {
                t = pow(v, f->exponente);
                if (!isfinite(t)) t = 0.0;
            }
            for (int k = 0; k < f->n_salida; k++)
                out[k] = f->c0[k] + t * (f->c1[k] - f->c0[k]);
            break;
        }
        case 3: {
            if (f->n_hijos < 1 || !f->hijos || !f->limites || !f->codifica_hijos) break;
            int lo = 0, hi = f->n_hijos - 1;
            while (lo < hi) {
                int mid = lo + (hi - lo) / 2;
                if (x[0] >= f->limites[mid]) lo = mid + 1;
                else hi = mid;
            }
            int k = lo;
            double inf = k == 0 ? f->dominio[0] : f->limites[k - 1];
            double sup = k == f->n_hijos - 1 ? f->dominio[1] : f->limites[k];
            double t = sup != inf ? (x[0] - inf) / (sup - inf) : 0;
            t = limita(t, 0, 1);
            double e0 = f->codifica_hijos[2 * k], e1 = f->codifica_hijos[2 * k + 1];
            double entrada[FUNCION_MAX_DIM] = {e0 + t * (e1 - e0)};
            funcion_eval_prof(f->hijos[k], entrada, 1, out, prof + 1);
            break;
        }
        case 4: {
            // Sin JIT (otra arquitectura, presupuesto agotado o código que no
            // encaja en el análisis de pila) se usa el intérprete de respaldo
            // sobre el flujo guardado; si los dos fallan, la salida se queda a
            // cero, como antes.
            int hecho = 0;
            if (f->jit)
                hecho = jit_eval(f->jit, x, f->n_entrada, out, f->n_salida) == 0;
            if (!hecho && f->codigo)
                jit_interpretar(f->codigo, f->n_codigo, x, f->n_entrada, out, f->n_salida);
            break;
        }
    }
}

static void funcion_eval(const FuncionPdf *f, const double *in, int n_in, double *out) {
    funcion_eval_prof(f, in, n_in, out, 0);
}

// Guarda un flujo decodificado para liberarlo al acabar el sombreado.
static uint8_t *flujo_guardar(SombraPdf *sp, const PdfObj *obj, size_t *n) {
    uint8_t *datos = pdf_stream(obj, n);
    if (!datos) return NULL;
    Flujo *f = a_malloc(sizeof *f);
    if (!f) {
        free(datos);
        return NULL;
    }
    f->datos = datos;
    f->siguiente = sp->flujos;
    sp->flujos = f;
    return datos;
}

#define FUNCION_PROFUNDIDAD 16
#define FUNCION_NODOS_MAX 2048
#define FUNCION_HIJOS_MAX 65536
#define FUNCION_HT_CAP 4096u

static size_t func_ht_hash(const PdfObj *o) {
    uint64_t h = ((uint64_t)(uintptr_t)o >> 4) * UINT64_C(11400714819323198485);
    return (size_t)((h >> 52) & (FUNCION_HT_CAP - 1u));
}

static void func_ht_insertar(SombraPdf *sp, FuncionPdf *fn) {
    if (!sp->func_ht || !fn || !fn->obj) return;
    size_t idx = func_ht_hash(fn->obj);
    for (size_t paso = 0; paso < FUNCION_HT_CAP; paso++) {
        size_t pos = (idx + paso) & (FUNCION_HT_CAP - 1u);
        FuncionPdf *cur = sp->func_ht[pos];
        if (!cur || cur->obj == fn->obj) {
            sp->func_ht[pos] = fn;
            return;
        }
    }
}

static FuncionPdf *func_ht_buscar(const SombraPdf *sp, const PdfObj *o) {
    if (!o) return NULL;
    if (sp->func_ht) {
        size_t idx = func_ht_hash(o);
        for (size_t paso = 0; paso < FUNCION_HT_CAP; paso++) {
            size_t pos = (idx + paso) & (FUNCION_HT_CAP - 1u);
            FuncionPdf *cur = sp->func_ht[pos];
            if (!cur) return NULL;
            if (cur->obj == o) return cur;
        }
        return NULL;
    }
    for (FuncionPdf *prev = sp->funciones; prev; prev = prev->siguiente) {
        if (prev->obj == o) return prev;
    }
    return NULL;
}

static void func_registrar(SombraPdf *sp, FuncionPdf *fn) {
    fn->siguiente = sp->funciones;
    sp->funciones = fn;
    sp->n_funciones++;
    if (!sp->func_ht && sp->n_funciones >= 16) {
        sp->func_ht = a_calloc(FUNCION_HT_CAP, sizeof *sp->func_ht);
        if (sp->func_ht) {
            for (FuncionPdf *it = sp->funciones; it; it = it->siguiente)
                func_ht_insertar(sp, it);
        }
    } else if (sp->func_ht) {
        func_ht_insertar(sp, fn);
    }
}

static FuncionPdf *funcion_pdf(PdfDoc *doc, const PdfObj *obj, SombraPdf *sp,
                               int profundidad);

// Prepara una función PDF (con memoización de DAG). Devuelve NULL si no se puede.
static FuncionPdf *funcion_pdf(PdfDoc *doc, const PdfObj *obj, SombraPdf *sp,
                               int profundidad) {
    if (!obj || profundidad > FUNCION_PROFUNDIDAD) return NULL;
    const PdfObj *o = pdf_resolver(doc, obj);
    if (!o) return NULL;
    FuncionPdf *prev = func_ht_buscar(sp, o);
    if (prev) return prev->cargando ? NULL : prev;
    if (sp->n_funciones >= FUNCION_NODOS_MAX) return NULL;
    if (pdf_tipo(o) == PDF_ARRAY) {
        int m = pdf_array_len(o);
        if (m < 1) return NULL;
        if (m > FUNCION_MAX_DIM) m = FUNCION_MAX_DIM;
        FuncionPdf *f = a_calloc(1, sizeof *f);
        if (!f) return NULL;
        f->obj = o;
        f->cargando = 1;
        f->tipo = 5;
        func_registrar(sp, f);
        f->hijos = a_calloc((size_t)m, sizeof *f->hijos);
        if (!f->hijos) {
            f->cargando = 0;
            return NULL;
        }
        f->cap_hijos = m;
        f->n_hijos = m;
        f->n_salida = m;
        f->n_entrada = 1;
        for (int i = 0; i < FUNCION_MAX_DIM; i++) {
            f->dominio[2 * i] = 0;
            f->dominio[2 * i + 1] = 1;
        }
        int hay_ent = 0;
        for (int i = 0; i < m; i++) {
            f->hijos[i] = funcion_pdf(doc, pdf_array_get(o, i), sp, profundidad + 1);
            if (!hay_ent && f->hijos[i]) {
                f->n_entrada = f->hijos[i]->n_entrada;
                memcpy(f->dominio, f->hijos[i]->dominio, sizeof f->dominio);
                hay_ent = 1;
            }
        }
        f->cargando = 0;
        return hay_ent ? f : NULL;
    }
    FuncionPdf *f = a_calloc(1, sizeof *f);
    if (!f) return NULL;
    f->obj = o;
    f->cargando = 1;
    // /FunctionType viene del PDF: se acota en doble antes del cast a int.
    double tipo_f = num_clave(o, "FunctionType", -1);
    f->tipo = (tipo_f >= 0 && tipo_f <= 4) ? (int)tipo_f : -1;
    func_registrar(sp, f);

    for (int i = 0; i < FUNCION_MAX_DIM; i++) {
        f->dominio[2 * i] = 0;
        f->dominio[2 * i + 1] = 1;
        f->decodifica[2 * i] = 0;
        f->decodifica[2 * i + 1] = 1;
    }
    int ndom = pdf_array_len(pdf_dict_get(o, "Domain")) / 2;
    if (ndom < 1) ndom = 1;
    if (ndom > FUNCION_MAX_DIM) ndom = FUNCION_MAX_DIM;
    f->n_entrada = ndom;
    lee_nums(pdf_dict_get(o, "Domain"), f->dominio, 2 * FUNCION_MAX_DIM);

    switch (f->tipo) {
        case 0: {
            const PdfObj *tam = pdf_dict_get(o, "Size");
            f->n_dim = pdf_array_len(tam);
            if (f->n_dim > FUNCION_MAX_DIM) f->n_dim = FUNCION_MAX_DIM;
            if (f->n_dim < 1) break;
            f->n_entrada = f->n_dim;
            for (int i = 0; i < f->n_dim; i++) {
                // /Size viene del PDF: se acota a [1, INT_MAX] antes del cast.
                double v = pdf_num(pdf_array_get(tam, i), 1);
                f->tam[i] = (v >= 1 && v <= INT_MAX) ? (int)v : 1;
                f->codifica[2 * i] = 0;
                f->codifica[2 * i + 1] = (double)(f->tam[i] - 1);
            }
            // /BitsPerSample: 1..32 según la especificación; fuera de rango,
            // muestra_bits lo descarta.
            double bps = num_clave(o, "BitsPerSample", 8);
            f->bits_muestra = (bps >= 1 && bps <= 32) ? (int)bps : 0;
            f->n_salida = pdf_array_len(pdf_dict_get(o, "Range")) / 2;
            if (f->n_salida < 1) f->n_salida = 1;
            if (f->n_salida > FUNCION_MAX_DIM) f->n_salida = FUNCION_MAX_DIM;
            lee_nums(pdf_dict_get(o, "Encode"), f->codifica, 2 * FUNCION_MAX_DIM);
            // /Decode vale por defecto lo que diga /Range.
            lee_nums(pdf_dict_get(o, "Range"), f->decodifica, 2 * FUNCION_MAX_DIM);
            lee_nums(pdf_dict_get(o, "Decode"), f->decodifica, 2 * FUNCION_MAX_DIM);
            f->muestras = flujo_guardar(sp, o, &f->n_muestras);
            break;
        }
        case 2: {
            f->n_entrada = 1;  // ISO 32000-1 §7.10.3: siempre 1 entrada
            int n0 = lee_nums(pdf_dict_get(o, "C0"), f->c0, FUNCION_MAX_DIM);
            int n1 = lee_nums(pdf_dict_get(o, "C1"), f->c1, FUNCION_MAX_DIM);
            if (n0 < 1) {
                f->c0[0] = 0;
                n0 = 1;
            }
            if (n1 < 1) {
                f->c1[0] = 1;
                n1 = 1;
            }
            f->n_salida = n0 > n1 ? n0 : n1;
            for (int i = n0; i < f->n_salida; i++) f->c0[i] = 0;
            for (int i = n1; i < f->n_salida; i++) f->c1[i] = 1;
            f->exponente = num_clave(o, "N", 1);
            break;
        }
        case 3: {
            f->n_entrada = 1;  // ISO 32000-1 §7.10.4: siempre 1 entrada
            const PdfObj *fs = pdf_resolver(doc, pdf_dict_get(o, "Functions"));
            int n = pdf_array_len(fs);
            if (n > FUNCION_HIJOS_MAX) n = FUNCION_HIJOS_MAX;
            if (n > 0) {
                FuncionHijosCache *ch = NULL;
                for (FuncionHijosCache *it = sp->cache_hijos; it; it = it->siguiente) {
                    if (it->obj == fs && it->n == n) {
                        ch = it;
                        break;
                    }
                }
                if (ch) {
                    if (ch->cargando) {
                        n = 0;
                    } else {
                        f->hijos = ch->hijos;
                        f->cap_hijos = n;
                        f->compartidos |= 1u;
                    }
                } else {
                    ch = a_calloc(1, sizeof *ch);
                    FuncionPdf **hijos = ch ? a_calloc((size_t)n, sizeof *hijos) : NULL;
                    if (!ch || !hijos) {
                        free(hijos);
                        free(ch);
                        n = 0;
                    } else {
                        ch->obj = fs;
                        ch->hijos = hijos;
                        ch->n = n;
                        ch->cargando = 1;
                        ch->siguiente = sp->cache_hijos;
                        sp->cache_hijos = ch;
                        const PdfObj *prev_res = NULL;
                        FuncionPdf *prev_fn = NULL;
                        int hay_prev = 0;
                        for (int i = 0; i < n; i++) {
                            const PdfObj *el = pdf_array_get(fs, i);
                            const PdfObj *res = el ? pdf_resolver(doc, el) : NULL;
                            if (hay_prev && res == prev_res) {
                                ch->hijos[i] = prev_fn;
                            } else {
                                FuncionPdf *h =
                                    res ? funcion_pdf(doc, res, sp, profundidad + 1) : NULL;
                                ch->hijos[i] = h;
                                prev_res = res;
                                prev_fn = h;
                                hay_prev = 1;
                            }
                        }
                        ch->cargando = 0;
                        f->hijos = ch->hijos;
                        f->cap_hijos = n;
                        f->compartidos |= 1u;
                    }
                }
            }
            if (n > 0) {
                const PdfObj *bo = (n > 1) ? pdf_resolver(doc, pdf_dict_get(o, "Bounds")) : NULL;
                if (bo) {
                    FuncionNumsCache *cn = NULL;
                    for (FuncionNumsCache *it = sp->cache_nums; it; it = it->siguiente) {
                        if (it->obj == bo && it->n_req == n - 1 && it->es_encode == 0) {
                            cn = it;
                            break;
                        }
                    }
                    if (cn) {
                        f->limites = cn->vals;
                        f->compartidos |= 2u;
                    } else {
                        cn = a_calloc(1, sizeof *cn);
                        double *vals = cn ? a_calloc((size_t)(n - 1), sizeof *vals) : NULL;
                        if (!cn || !vals) {
                            free(vals);
                            free(cn);
                            n = 0;
                        } else {
                            lee_nums(bo, vals, n - 1);
                            cn->obj = bo;
                            cn->n_req = n - 1;
                            cn->es_encode = 0;
                            cn->vals = vals;
                            cn->siguiente = sp->cache_nums;
                            sp->cache_nums = cn;
                            f->limites = vals;
                            f->compartidos |= 2u;
                        }
                    }
                } else {
                    f->limites = a_calloc((size_t)(n > 1 ? n - 1 : 1), sizeof *f->limites);
                    if (!f->limites) n = 0;
                }
            }
            if (n > 0) {
                const PdfObj *eo = pdf_resolver(doc, pdf_dict_get(o, "Encode"));
                if (eo) {
                    FuncionNumsCache *cn = NULL;
                    for (FuncionNumsCache *it = sp->cache_nums; it; it = it->siguiente) {
                        if (it->obj == eo && it->n_req == 2 * n && it->es_encode == 1) {
                            cn = it;
                            break;
                        }
                    }
                    if (cn) {
                        f->codifica_hijos = cn->vals;
                        f->compartidos |= 4u;
                    } else {
                        cn = a_calloc(1, sizeof *cn);
                        double *vals = cn ? a_calloc((size_t)n * 2u, sizeof *vals) : NULL;
                        if (!cn || !vals) {
                            free(vals);
                            free(cn);
                            n = 0;
                        } else {
                            for (int i = 0; i < n; i++) {
                                vals[2 * i] = 0;
                                vals[2 * i + 1] = 1;
                            }
                            lee_nums(eo, vals, 2 * n);
                            cn->obj = eo;
                            cn->n_req = 2 * n;
                            cn->es_encode = 1;
                            cn->vals = vals;
                            cn->siguiente = sp->cache_nums;
                            sp->cache_nums = cn;
                            f->codifica_hijos = vals;
                            f->compartidos |= 4u;
                        }
                    }
                } else {
                    f->codifica_hijos = a_calloc((size_t)n * 2u, sizeof *f->codifica_hijos);
                    if (!f->codifica_hijos) {
                        n = 0;
                    } else {
                        for (int i = 0; i < n; i++) {
                            f->codifica_hijos[2 * i] = 0;
                            f->codifica_hijos[2 * i + 1] = 1;
                        }
                    }
                }
            }
            f->n_hijos = n;
            f->n_salida = (n > 0 && f->hijos && f->hijos[0]) ? f->hijos[0]->n_salida : 1;
            break;
        }
        case 4: {
            size_t n = 0;
            uint8_t *codigo = flujo_guardar(sp, o, &n);
            if (codigo) {
                f->codigo = codigo;
                f->n_codigo = n;
                f->jit = jit_compilar(codigo, n);
            }
            f->n_salida = pdf_array_len(pdf_dict_get(o, "Range")) / 2;
            if (f->n_salida < 1) f->n_salida = 1;
            if (f->n_salida > FUNCION_MAX_DIM) f->n_salida = FUNCION_MAX_DIM;
            break;
        }
        default:
            break;
    }
    f->cargando = 0;
    return f;
}

static void sombra_pdf_libre(SombraPdf *sp) {
    FuncionPdf *f = sp->funciones;
    while (f) {
        FuncionPdf *siguiente = f->siguiente;
        if (f->jit) jit_libre(f->jit);
        if (!(f->compartidos & 1u)) free(f->hijos);
        if (!(f->compartidos & 2u)) free(f->limites);
        if (!(f->compartidos & 4u)) free(f->codifica_hijos);
        free(f);
        f = siguiente;
    }
    FuncionHijosCache *ch = sp->cache_hijos;
    while (ch) {
        FuncionHijosCache *siguiente = ch->siguiente;
        free(ch->hijos);
        free(ch);
        ch = siguiente;
    }
    FuncionNumsCache *cn = sp->cache_nums;
    while (cn) {
        FuncionNumsCache *siguiente = cn->siguiente;
        free(cn->vals);
        free(cn);
        cn = siguiente;
    }
    free(sp->func_ht);
    sp->func_ht = NULL;
    sp->cache_hijos = NULL;
    sp->cache_nums = NULL;
    sp->funciones = NULL;
    Flujo *fl = sp->flujos;
    while (fl) {
        Flujo *siguiente = fl->siguiente;
        free(fl->datos);
        free(fl);
        fl = siguiente;
    }
    if (sp->espacio) color_espacio_libre(sp->espacio);
}

// Convierte los componentes de un sombreado a RGB con su espacio de color.
static void color_sombra(void *ctx, const double *comp, float rgb[3]) {
    ColorEspacio *cs = (ColorEspacio *)ctx;
    float entrada[SOMBRA_MAX_COMP];
    int n = color_componentes(cs);
    if (n > SOMBRA_MAX_COMP) n = SOMBRA_MAX_COMP;
    for (int i = 0; i < n; i++) entrada[i] = (float)comp[i];
    uint8_t b[3] = {0, 0, 0};
    color_convertir_uno(cs, entrada, b);
    rgb[0] = b[0] / 255.0f;
    rgb[1] = b[1] / 255.0f;
    rgb[2] = b[2] / 255.0f;
}

static void evalua_sombra(void *ctx, const double *in, double *out) {
    EvalSombra *ev = (EvalSombra *)ctx;
    double tmp[FUNCION_MAX_DIM] = {0};
    funcion_eval(ev->funcion, in, ev->n_in, tmp);
    int n = ev->funcion ? ev->funcion->n_salida : 0;
    for (int k = 0; k < ev->ncomp; k++) out[k] = k < n ? tmp[k] : 0;
}

static void evalua_sombra_lote(void *ctx, const double *in, double *out, int n) {
    EvalSombra *ev = (EvalSombra *)ctx;
    const FuncionPdf *f = ev->funcion;
    if (f && f->tipo == 4 && f->jit && jit_tiene_lote(f->jit) &&
        f->n_entrada == 2 && f->n_salida == ev->ncomp &&
        jit_eval_lote(f->jit, in, 2, out, ev->ncomp, n) == 0) {
        return;
    }
    for (int i = 0; i < n; i++)
        evalua_sombra(ctx, in + i * 2, out + i * ev->ncomp);
}

// Rellena una definición de sombreado desde el diccionario PDF. Devuelve 0 si
// no se puede dibujar. La /Matrix del sombreado sale en *matriz.
static int sombra_def_pdf(PdfDoc *doc, const PdfObj *obj, SombraPdf *sp,
                          SombraDef *def, Matriz *matriz) {
    memset(def, 0, sizeof *def);
    *matriz = matriz_identidad();
    if (!doc || !obj) return 0;
    // /ShadingType viene del PDF: se acota en doble antes del cast a int.
    double tipo_d = num_clave(obj, "ShadingType", 0);
    int tipo = (tipo_d >= 1 && tipo_d <= 7) ? (int)tipo_d : 0;
    if (tipo < 1 || tipo > 7) return 0;
    def->tipo = (SombraTipo)tipo;
    *matriz = matriz_de_array(pdf_dict_get(obj, "Matrix"));

    const PdfObj *cs_obj = pdf_dict_get(obj, "ColorSpace");
    if (!cs_obj) return 0;
    sp->espacio = color_espacio(doc, cs_obj);
    if (!sp->espacio) return 0;
    def->ncomp = color_componentes(sp->espacio);
    if (def->ncomp < 1 || def->ncomp > SOMBRA_MAX_COMP) return 0;
    def->a_rgb = color_sombra;
    def->ctx_color = sp->espacio;
    if (def->ncomp == 3) {
        const char *csn = NULL;
        if (pdf_tipo(cs_obj) == PDF_ARRAY && pdf_array_len(cs_obj) == 1)
            csn = pdf_nombre(pdf_array_get(cs_obj, 0));
        else
            csn = pdf_nombre(cs_obj);
        if (csn && strcmp(csn, "DeviceRGB") == 0) def->a_rgb = NULL;
    }

    if (tipo == 1) {
        double dominio[4] = {0, 1, 0, 1};
        lee_nums(pdf_dict_get(obj, "Domain"), dominio, 4);
        memcpy(def->dominio, dominio, sizeof dominio);
        sp->funcion = funcion_pdf(doc, pdf_dict_get(obj, "Function"), sp, 0);
        if (!sp->funcion) return 0;
        if (sp->funcion->tipo == 4 && sp->funcion->jit && jit_tiene_lote(sp->funcion->jit))
            def->fn_lote = evalua_sombra_lote;
    } else if (tipo <= 3) {
        double dominio[2] = {0.0, 1.0};
        lee_nums(pdf_dict_get(obj, "Domain"), dominio, 2);
        def->dominio[0] = dominio[0];
        def->dominio[1] = dominio[1];
        lee_nums(pdf_dict_get(obj, "Coords"), def->coords, tipo == 2 ? 4 : 6);
        const PdfObj *ext = pdf_dict_get(obj, "Extend");
        for (int i = 0; i < 2; i++)
            def->extender[i] = pdf_bool(pdf_array_get(ext, i), 0);
        sp->funcion = funcion_pdf(doc, pdf_dict_get(obj, "Function"), sp, 0);
        if (!sp->funcion || sp->funcion->n_entrada != 1) return 0;
    } else {
        size_t n = 0;
        uint8_t *datos = flujo_guardar(sp, obj, &n);
        if (!datos) return 0;
        def->datos = datos;
        def->datos_len = n;
        // Estos números vienen del PDF: se acotan en doble antes del cast a
        // int. Los rangos de bits son los que valida sombra.c (0 = inválido);
        // los conteos de vértices solo se acotan a lo que cabe en int y
        // sombra.c les aplica sus topes.
        double v = num_clave(obj, "BitsPerCoordinate", 0);
        def->bits_coord = (v >= 1 && v <= 32) ? (int)v : 0;
        v = num_clave(obj, "BitsPerComponent", 0);
        def->bits_comp = (v >= 1 && v <= 16) ? (int)v : 0;
        v = tipo == 5 ? 0 : num_clave(obj, "BitsPerFlag", 0);
        def->bits_flag = (v >= 0 && v <= 8) ? (int)v : 0;
        v = num_clave(obj, "VerticesPerRow", 0);
        def->columnas = (v >= 0 && v <= INT_MAX) ? (int)v : 0;
        // El PDF no lleva /VerticesPerPatch: los parches Coons y tensor tienen
        // 12 y 16 puntos (ISO 32000-1, tablas 81 y 82).
        def->vertices_parche = (tipo == 6) ? 12 : (tipo == 7) ? 16 : 0;
        def->alinear_filas = tipo == 5 ? 1 : 0;
        const PdfObj *fobj = pdf_dict_get(obj, "Function");
        int n_dec_comp = def->ncomp;
        if (fobj) {
            sp->funcion = funcion_pdf(doc, fobj, sp, 0);
            if (!sp->funcion || sp->funcion->n_entrada != 1) return 0;
            def->con_funcion = 1;
            n_dec_comp = 1;
        }
        int ndec = lee_nums(pdf_dict_get(obj, "Decode"), def->decode,
                            4 + 2 * SOMBRA_MAX_COMP);
        for (int i = ndec; i < 4 + 2 * n_dec_comp; i++)
            def->decode[i] = (i & 1) ? 1.0 : 0.0;
    }
    return 1;
}

// Sombreado ya preparado para este objeto PDF, o NULL. Se guarda porque un
// sombreado pequeño se pinta millones de veces (las hojas del fractal son
// siempre el mismo objeto) y compilar su función en cada hoja sería ruin.
static SombraGuardada *sombra_de_objeto(DispositivoAnacleto *d, const PdfObj *obj) {
    for (size_t i = 0; i < d->n_sombras; i++)
        if (d->sombras[i].objeto == obj) return &d->sombras[i];

    SombraPdf sp;
    memset(&sp, 0, sizeof sp);
    SombraDef def;
    Matriz matriz;
    if (!sombra_def_pdf(d->doc, obj, &sp, &def, &matriz)) {
        sombra_pdf_libre(&sp);
        return NULL;
    }
    Sombra *s = sombra_preparar(&def);
    if (!s) {
        sombra_pdf_libre(&sp);
        return NULL;
    }
    Sombra *s_dir = NULL;
    if (def.tipo == SOMBRA_FUNCION && !def.fn_lote &&
        sp.funcion && sp.funcion->tipo == 4 && sp.funcion->jit) {
        SombraDef def_dir = def;
        def_dir.fn_lote = evalua_sombra_lote;
        s_dir = sombra_preparar(&def_dir);
    }
    if (d->n_sombras == d->cap_sombras) {
        size_t nc = d->cap_sombras ? d->cap_sombras * 2 : 4;
        SombraGuardada *p = a_realloc(d->sombras, nc * sizeof *p);
        if (!p) {
            sombra_destruir(s);
            if (s_dir) sombra_destruir(s_dir);
            sombra_pdf_libre(&sp);
            return NULL;
        }
        d->sombras = p;
        d->cap_sombras = nc;
    }
    SombraGuardada *g = &d->sombras[d->n_sombras++];
    g->objeto = obj;
    g->sombra = s;
    g->sombra_directa = s_dir;
    g->datos = sp;
    g->funcion = sp.funcion;
    g->ncomp = def.ncomp;
    g->es_malla5 = def.tipo == SOMBRA_MALLA_RETICULA;
    g->hay_fondo = 0;
    memset(g->fondo, 0, sizeof g->fondo);
    g->hay_bbox = rect_de_array(pdf_dict_get(obj, "BBox"), &g->bbox) &&
                  !rect_vacio_p(g->bbox) && rect_finito(g->bbox);
    const PdfObj *bg = pdf_dict_get(obj, "Background");
    if (bg && pdf_tipo(bg) == PDF_ARRAY && pdf_array_len(bg) >= def.ncomp) {
        double comp[SOMBRA_MAX_COMP] = {0};
        lee_nums(bg, comp, def.ncomp);
        if (def.a_rgb) def.a_rgb(def.ctx_color, comp, g->fondo);
        else sombra_color_estandar((void *)(intptr_t)def.ncomp, comp, g->fondo);
        for (int i = 0; i < 3; i++) {
            if (!(g->fondo[i] > 0.0f)) g->fondo[i] = 0.0f;
            else if (g->fondo[i] > 1.0f) g->fondo[i] = 1.0f;
        }
        g->hay_fondo = 1;
    }
    g->matriz = matriz;
    return g;
}

static void sombra_llenar_fondo(LienzoSombra *l, Rect clip, const float bg[3]) {
    if (!l || !l->datos || l->canales != 4) return;
    if (!(clip.x0 <= clip.x1) || !(clip.y0 <= clip.y1)) return;
    int ix0 = (int)ceil(fmax(clip.x0, -1.0) - 0.5);
    int iy0 = (int)ceil(fmax(clip.y0, -1.0) - 0.5);
    int ix1 = (int)ceil(fmin(clip.x1, (double)l->ancho + 1.0) - 0.5) - 1;
    int iy1 = (int)ceil(fmin(clip.y1, (double)l->alto + 1.0) - 0.5) - 1;
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 >= l->ancho) ix1 = l->ancho - 1;
    if (iy1 >= l->alto) iy1 = l->alto - 1;
    if (ix0 > ix1 || iy0 > iy1) return;
    uint8_t rgba[4] = {
        (uint8_t)(bg[0] * 255.0f + 0.5f),
        (uint8_t)(bg[1] * 255.0f + 0.5f),
        (uint8_t)(bg[2] * 255.0f + 0.5f),
        255u,
    };
    for (int y = iy0; y <= iy1; y++) {
        uint8_t *row = l->datos + (size_t)y * (size_t)l->ancho * 4u + (size_t)ix0 * 4u;
        for (int x = ix0; x <= ix1; x++, row += 4) memcpy(row, rgba, 4);
    }
}

typedef struct {
    const Sombreado *s;
    int con_fondo;
    int sin_bbox_clip;
} OpSombreadoCtx;

static void sombreado_interno(DispositivoAnacleto *d, const Sombreado *s,
                              const Clip *clip, int con_fondo, int sin_bbox_clip);

static void op_sombreado_cb(DispositivoAnacleto *d, void *ctx) {
    const OpSombreadoCtx *o = (const OpSombreadoCtx *)ctx;
    sombreado_interno(d, o->s, NULL, o->con_fondo, o->sin_bbox_clip);
}

static void sombreado_interno(DispositivoAnacleto *d, const Sombreado *s,
                              const Clip *clip, int con_fondo, int sin_bbox_clip) {
    if (d->saltar) return;  // contenido de una textura ya dibujada
    circ_flush(d);
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;
    Estado *e = estado_actual(d);
    if (!d->destino || !d->doc || !s || !s->objeto) return;
    // LienzoSombra no lleva paso de fila: solo vale un lienzo compacto RGBA8.
    if (lienzo_formato(d->destino) != LIENZO_U8 ||
        lienzo_paso(d->destino) != lienzo_ancho(d->destino) * 4)
        return;
    Rect area = recorte_operacion(d, e, clip);
    if (rect_vacio_p(area)) return;
    SombraGuardada *g = sombra_de_objeto(d, s->objeto);
    if (!g) return;
    Matriz m_base = matriz_mul(g->matriz, matriz_mul(s->matriz, matriz_lienzo(d, e)));
    if (g->hay_bbox) {
        Rect bb_dev = caja_transformada(g->bbox, m_base);
        area = rect_interseca(area, rect_trasladar(bb_dev, d->origen.x, d->origen.y));
        if (rect_vacio_p(area)) return;
    }
    if (g->hay_bbox && !sin_bbox_clip &&
        (fabs(m_base.b) > 1e-6 || fabs(m_base.c) > 1e-6)) {
        Matriz m_pag = matriz_mul(g->matriz, s->matriz);
        Punto p0 = matriz_aplica(m_pag, (Punto){g->bbox.x0, g->bbox.y0});
        Punto p1 = matriz_aplica(m_pag, (Punto){g->bbox.x1, g->bbox.y0});
        Punto p2 = matriz_aplica(m_pag, (Punto){g->bbox.x1, g->bbox.y1});
        Punto p3 = matriz_aplica(m_pag, (Punto){g->bbox.x0, g->bbox.y1});
        if (isfinite(p0.x) && isfinite(p0.y) && isfinite(p1.x) && isfinite(p1.y) &&
            isfinite(p2.x) && isfinite(p2.y) && isfinite(p3.x) && isfinite(p3.y)) {
            Rect rbox = rect_vacio();
            rbox = rect_union(rbox, (Rect){p0.x, p0.y, p0.x, p0.y});
            rbox = rect_union(rbox, (Rect){p1.x, p1.y, p1.x, p1.y});
            rbox = rect_union(rbox, (Rect){p2.x, p2.y, p2.x, p2.y});
            rbox = rect_union(rbox, (Rect){p3.x, p3.y, p3.x, p3.y});
            Segmento segs[5] = {
                {SEG_MOVER, p0, p0, p0},
                {SEG_LINEA, p1, p1, p1},
                {SEG_LINEA, p2, p2, p2},
                {SEG_LINEA, p3, p3, p3},
                {SEG_CERRAR, p0, p0, p0},
            };
            RutaContenido ru_bbox = {segs, 5, 5, rbox};
            size_t n_clip = clip ? clip->n : 0;
            Recorte rec_stack[16];
            Recorte *recs = (n_clip < 16) ? rec_stack : a_malloc((n_clip + 1) * sizeof *recs);
            if (recs) {
                if (n_clip) memcpy(recs, clip->recortes, n_clip * sizeof *recs);
                recs[n_clip] = (Recorte){&ru_bbox, REGLA_NO_CERO};
                Rect caja_c = (clip && rect_finito(clip->caja))
                                  ? rect_interseca(clip->caja, rbox)
                                  : rbox;
                Clip clip_bbox = {recs, n_clip + 1, caja_c};
                int en_ko_b = ko_activo(d);
                OpSombreadoCtx o = {s, con_fondo, 1};
                operar_con_mascara_o_ko(d, e, &clip_bbox, area, 1, en_ko_b,
                                        1.0f, op_sombreado_cb, &o);
                if (recs != rec_stack) free(recs);
                return;
            }
        }
    }
    int en_ko = ko_activo(d);
    int en_ras = rastreo_activo(d);
    int aislar_el = en_ko || en_ras;
    int clip_rect = clip_todo_rect_alineado(clip, e->ctm);
    if (!clip_rect || aislar_el) {
        OpSombreadoCtx o = {s, con_fondo, sin_bbox_clip};
        operar_con_mascara_o_ko(d, e, clip, area, !clip_rect, en_ko,
                                1.0f, op_sombreado_cb, &o);
        return;
    }
    int n_in = (int)pdf_num(pdf_dict_get(s->objeto, "ShadingType"), 0) == 1 ? 2 : 1;
    EvalSombra ev = {g->funcion, g->ncomp, n_in};
    marcar_sucio(d, area);
    double t0 = perfil_ahora();

    LienzoSombra ls = {lienzo_ancho(d->destino), lienzo_alto(d->destino), 4,
                       lienzo_datos(d->destino)};
    Rect srect = rect_trasladar(area, -d->origen.x, -d->origen.y);
    int aplicar_fondo = con_fondo && g->hay_fondo;
    if (aplicar_fondo) sombra_llenar_fondo(&ls, srect, g->fondo);
    int cubre_todo = srect.x0 <= 0.5 && srect.y0 <= 0.5 &&
                     srect.x1 >= (double)ls.ancho - 0.5 &&
                     srect.y1 >= (double)ls.alto - 0.5;
    size_t nbytes = (size_t)ls.ancho * (size_t)ls.alto * 4u;
    if (!aplicar_fondo && g->es_malla5 && cubre_todo && nbytes > 0 && nbytes <= (16u << 20)) {
        if (d->sombra_cache_obj == s->objeto && d->sombra_cache_datos &&
            d->sombra_cache_w == ls.ancho && d->sombra_cache_h == ls.alto &&
            matriz_igual(d->sombra_cache_m, m_base)) {
            memcpy(ls.datos, d->sombra_cache_datos, nbytes);
            PERFIL(PERFIL_SOMBREAR, perfil_ns_desde(t0));
            return;
        }
        sombra_pintar_paralelo(&ls, g->sombra, m_base, srect,
                               g->funcion ? evalua_sombra : NULL, &ev,
                               d->pool ? pool_nucleos(d->pool) : 1);
        if (!d->sombra_cache_datos ||
            d->sombra_cache_w != ls.ancho || d->sombra_cache_h != ls.alto) {
            free(d->sombra_cache_datos);
            d->sombra_cache_datos = a_malloc(nbytes);
            d->sombra_cache_w = d->sombra_cache_datos ? ls.ancho : 0;
            d->sombra_cache_h = d->sombra_cache_datos ? ls.alto : 0;
        }
        if (d->sombra_cache_datos) {
            memcpy(d->sombra_cache_datos, ls.datos, nbytes);
            d->sombra_cache_obj = s->objeto;
            d->sombra_cache_m = m_base;
        }
        PERFIL(PERFIL_SOMBREAR, perfil_ns_desde(t0));
        return;
    }
    const Sombra *s_use = (g->sombra_directa &&
                           (srect.x1 - srect.x0) * (srect.y1 - srect.y0) > 131072.0)
                              ? g->sombra_directa
                              : g->sombra;
    sombra_pintar_paralelo(&ls, s_use, m_base, srect,
                           g->funcion ? evalua_sombra : NULL, &ev,
                           d->pool ? pool_nucleos(d->pool) : 1);
    PERFIL(PERFIL_SOMBREAR, perfil_ns_desde(t0));
}

static void sombreado(void *base, const Sombreado *s, const Clip *clip) {
    sombreado_interno((DispositivoAnacleto *)base, s, clip, 0, 0);
}

// ------------------------------------------------------------------ imágenes

// Anota un fallo de dibujo no fatal. La vtable no puede devolver estado, así
// que el primer error se guarda en el dispositivo y se avisa por stderr: un
// fallo de imagen no debe quedarse como una página en blanco silenciosa.
static void anotar_error(DispositivoAnacleto *d, AEstado estado, const char *que) {
    if (estado == A_OK || d->ultimo_error != A_OK) return;
    d->ultimo_error = estado;
    fprintf(stderr, "anacleto: %s: error %d\n", que, (int)estado);
}

// Nombre de filtro de una imagen inline al enum del módulo.
static ImFiltro filtro_inline(const char *f) {
    if (!f) return IM_FILTRO_CRUDO;
    if (!strcmp(f, "Fl") || !strcmp(f, "FlateDecode")) return IM_FILTRO_FLATE;
    if (!strcmp(f, "AHx") || !strcmp(f, "ASCIIHexDecode")) return IM_FILTRO_ASCIIHEX;
    if (!strcmp(f, "A85") || !strcmp(f, "ASCII85Decode")) return IM_FILTRO_ASCII85;
    if (!strcmp(f, "RL") || !strcmp(f, "RunLengthDecode")) return IM_FILTRO_RUNLENGTH;
    if (!strcmp(f, "LZW") || !strcmp(f, "LZWDecode")) return IM_FILTRO_LZW;
    if (!strcmp(f, "DCT") || !strcmp(f, "DCTDecode")) return IM_FILTRO_DCT;
    if (!strcmp(f, "JPX") || !strcmp(f, "JPXDecode")) return IM_FILTRO_JPX;
    if (!strcmp(f, "CCF") || !strcmp(f, "CCITTFaxDecode")) return IM_FILTRO_OTRO;
    return IM_FILTRO_OTRO;
}

static uint8_t *decodificar_ahx_inline(const uint8_t *src, size_t n, size_t *out_n) {
    uint8_t *out = a_malloc(n / 2 + 2);
    if (!out) return NULL;
    size_t k = 0;
    int alto = -1;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = src[i];
        if (c == '>') break;
        int v = -1;
        if (c >= '0' && c <= '9') v = c - '0';
        else if (c >= 'A' && c <= 'F') v = c - 'A' + 10;
        else if (c >= 'a' && c <= 'f') v = c - 'a' + 10;
        else continue;
        if (alto < 0) alto = v;
        else {
            out[k++] = (uint8_t)((alto << 4) | v);
            alto = -1;
        }
    }
    if (alto >= 0) out[k++] = (uint8_t)(alto << 4);
    *out_n = k;
    return out;
}

static uint8_t *decodificar_a85_inline(const uint8_t *src, size_t n, size_t *out_n) {
    uint8_t *out = a_malloc(n + 4);
    if (!out) return NULL;
    size_t k = 0;
    uint64_t acc = 0;
    int cnt = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = src[i];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\0')
            continue;
        if (c == '~') break;
        if (c == 'z' && cnt == 0) {
            memset(out + k, 0, 4);
            k += 4;
            continue;
        }
        if (c < '!' || c > 'u') break;
        acc = acc * 85u + (uint64_t)(c - '!');
        if (++cnt == 5) {
            out[k++] = (uint8_t)((acc >> 24) & 0xFFu);
            out[k++] = (uint8_t)((acc >> 16) & 0xFFu);
            out[k++] = (uint8_t)((acc >> 8) & 0xFFu);
            out[k++] = (uint8_t)(acc & 0xFFu);
            acc = 0;
            cnt = 0;
        }
    }
    if (cnt > 1) {
        for (int j = cnt; j < 5; j++) acc = acc * 85u + 84u;
        for (int j = 0; j < cnt - 1; j++)
            out[k++] = (uint8_t)((acc >> (24 - j * 8)) & 0xFFu);
    }
    *out_n = k;
    return out;
}

static void inline_color_convertir(void *ctx, const float *entrada, int n, uint8_t *rgb) {
    const ColorEspacio *cs = (const ColorEspacio *)ctx;
    if (cs && n == cs->n) color_convertir_uno(cs, entrada, rgb);
    else color_convertir(cs, entrada, n, rgb);
}

static void inline_color_liberar(void *ctx) {
    color_espacio_libre((ColorEspacio *)ctx);
}

// Imagen inline: el intérprete ya trae los datos en bruto; se decodifican a la
// resolución que cubre el dibujo y se pintan.
static void imagen_inline(DispositivoAnacleto *d, Estado *e, const ImagenPintada *im,
                          const Clip *clip) {
    Rect unidad = {0, 0, 1, 1};
    Matriz m_dev = matriz_mul(im->matriz, e->ctm);
    Rect area = rect_interseca(caja_transformada(unidad, m_dev),
                               recorte_operacion(d, e, clip));
    if (rect_vacio_p(area)) return;
    FuenteImagen fi;
    memset(&fi, 0, sizeof fi);
    fi.ancho = im->ancho;
    fi.alto = im->alto;
    fi.bpc = im->bpc > 0 ? im->bpc : (im->con_mascara ? 1 : 8);
    if (im->es_indexada && !im->con_mascara && im->paleta && im->n_paleta > 0) {
        fi.indexed = 1;
        fi.componentes = 1;
        fi.n_entradas = im->hival >= 0 ? (im->hival < 255 ? im->hival + 1 : 256) : 1;
        int bc = im->base_comp == 3 ? 3 : (im->base_comp == 4 ? 4 : 1);
        fi.espacio = bc == 3 ? IM_ESPACIO_RGB : (bc == 4 ? IM_ESPACIO_CMYK : IM_ESPACIO_GRAY);
        fi.color_componentes = bc;
        fi.paleta = im->paleta;
        fi.n_paleta = im->n_paleta;
    } else {
        fi.componentes = im->componentes > 0 ? im->componentes : 1;
        fi.espacio = fi.componentes == 3 ? IM_ESPACIO_RGB
                     : (fi.componentes == 4 ? IM_ESPACIO_CMYK : IM_ESPACIO_GRAY);
    }
    fi.dct_color_transform = im->dct_color_transform;
    fi.mascara = im->con_mascara;
    fi.relleno = (im->color.a > 0.0f || im->opacidad > 0.0)
                     ? color_con_alfa(im->color, im->opacidad)
                     : color_con_alfa(e->relleno, e->opacidad_relleno);
    fi.datos = im->datos;
    fi.n_datos = im->n_datos;
    if (im->hay_decode && im->n_decode >= 2) {
        fi.decodifica = im->decode;
        fi.n_decodifica = im->n_decode;
    }
    int nf_raw = im->n_filtros > 0 ? (im->n_filtros < 4 ? im->n_filtros : 4)
                                   : (im->filtro ? 1 : 0);
    const char *fnames[4] = {0};
    for (int k = 0; k < nf_raw; k++)
        fnames[k] = im->n_filtros > 0 ? im->filtros[k] : im->filtro;

    uint8_t *buf_ccitt = NULL;
    uint8_t *buf_pre = NULL;
    int es_ccf = nf_raw > 0 && fnames[nf_raw - 1] &&
                 (!strcmp(fnames[nf_raw - 1], "CCF") ||
                  !strcmp(fnames[nf_raw - 1], "CCITTFaxDecode"));
    if (es_ccf) {
        const uint8_t *src = im->datos;
        size_t src_n = im->n_datos;
        int ok_pre = 1;
        if (nf_raw == 2 && fnames[0]) {
            size_t pre_n = 0;
            if (!strcmp(fnames[0], "AHx") || !strcmp(fnames[0], "ASCIIHexDecode")) {
                buf_pre = decodificar_ahx_inline(src, src_n, &pre_n);
            } else if (!strcmp(fnames[0], "A85") || !strcmp(fnames[0], "ASCII85Decode")) {
                buf_pre = decodificar_a85_inline(src, src_n, &pre_n);
            } else {
                ok_pre = 0;
            }
            if (!buf_pre) ok_pre = 0;
            else {
                src = buf_pre;
                src_n = pre_n;
            }
        } else if (nf_raw > 2) {
            ok_pre = 0;
        }
        if (ok_pre) {
            int cols = im->hay_dp && im->ccitt_cols > 0 ? im->ccitt_cols : im->ancho;
            int rows = im->hay_dp && im->ccitt_rows > 0 ? im->ccitt_rows : im->alto;
            int k_cc = im->hay_dp ? im->ccitt_k : 0;
            int neg1 = im->hay_dp ? im->ccitt_black1 : 0;
            int eol = im->hay_dp ? im->ccitt_eol : 0;
            int alig = im->hay_dp ? im->ccitt_align : 0;
            int eob = im->hay_dp ? im->ccitt_eob : 1;
            size_t dec_n = 0;
            if (pdf_decodificar_ccitt(src, src_n, k_cc, cols, rows, neg1, eol, alig, eob,
                                      &buf_ccitt, &dec_n)) {
                fi.datos = buf_ccitt;
                fi.n_datos = dec_n;
                fi.n_filtros = 0;
            } else {
                free(buf_pre);
                return;
            }
        }
        free(buf_pre);
        buf_pre = NULL;
    } else if (nf_raw > 0) {
        for (int k = 0; k < nf_raw; k++) fi.filtros[k] = filtro_inline(fnames[k]);
        fi.n_filtros = nf_raw;
    }
    fi.predictor = im->predictor > 1 ? im->predictor : 1;
    if (im->predictor > 1) {
        fi.columnas = im->dp_cols;
        fi.colores = im->dp_colors;
        fi.bpc_predictor = im->dp_bpc;
    }
    const PdfObj *target_cs = NULL;
    if (im->cs_obj) {
        target_cs = im->cs_obj;
    } else if (!im->con_mascara && !im->es_indexada) {
        if (fi.componentes == 1 && im->default_cs[0]) target_cs = im->default_cs[0];
        else if (fi.componentes == 3 && im->default_cs[1]) target_cs = im->default_cs[1];
        else if (fi.componentes == 4 && im->default_cs[2]) target_cs = im->default_cs[2];
    }
    if (target_cs && !im->con_mascara && !im->es_indexada && d->doc) {
        ColorPorDefecto cdef = {im->default_cs[0], im->default_cs[1], im->default_cs[2]};
        ColorEspacio *esp = color_espacio_con_defecto(d->doc, target_cs, &cdef);
        if (esp && esp->n >= 1 && esp->n <= 32) {
            fi.color_convertir_fn = inline_color_convertir;
            fi.color_liberar_fn = inline_color_liberar;
            fi.color_ctx = esp;
            fi.componentes = esp->n;
            fi.espacio = esp->n == 3 ? IM_ESPACIO_RGB
                         : (esp->n == 4 ? IM_ESPACIO_CMYK : IM_ESPACIO_GRAY);
        } else if (esp) {
            color_espacio_libre(esp);
        }
    }
    int w = pixeles_de(hypot(m_dev.a, m_dev.b));
    int h = pixeles_de(hypot(m_dev.c, m_dev.d));
    int maxw = pixeles_de(area.x1 - area.x0), maxh = pixeles_de(area.y1 - area.y0);
    if (w > maxw) w = maxw;
    if (h > maxh) h = maxh;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    ImagenReducida red;
    AEstado estado = imagen_decodificar(&fi, w, h, &red);
    if (fi.color_liberar_fn) {
        fi.color_liberar_fn(fi.color_ctx);
        fi.color_liberar_fn = NULL;
        fi.color_convertir_fn = NULL;
        fi.color_ctx = NULL;
    }
    free(buf_ccitt);
    if (estado != A_OK) {
        anotar_error(d, estado, "imagen inline");
        return;
    }
    marcar_sucio(d, area);
    estado = imagen_dibujar_reducida(&red, d->destino,
                                     matriz_mul(m_dev, traslacion(-d->origen.x, -d->origen.y)),
                                     rect_trasladar(area, -d->origen.x, -d->origen.y));
    anotar_error(d, estado, "imagen inline");
    imagen_reducida_liberar(&red);
}

static void imagen_fuente_liberar(FuenteImagen *f) {
    for (const FuenteImagen *s = f; s; s = s->smask) {
        free((void *)s->datos);
        if (s->color_liberar_fn) s->color_liberar_fn(s->color_ctx);
    }
    for (const FuenteImagen *s = f->mascara_dura; s; s = s->smask) {
        free((void *)s->datos);
        if (s->color_liberar_fn) s->color_liberar_fn(s->color_ctx);
    }
    f->datos = NULL;
    f->smask = NULL;
    f->mascara_dura = NULL;
    f->clave_color = NULL;
    f->n_clave_color = 0;
    f->color_convertir_fn = NULL;
    f->color_liberar_fn = NULL;
    f->color_ctx = NULL;
}

static void img_cache_limpiar(DispositivoAnacleto *d) {
    for (int i = 0; i < IMAGEN_CACHE_SLOTS; i++) {
        if (d->img_cache[i].valido) imagen_reducida_liberar(&d->img_cache[i].red);
        memset(&d->img_cache[i], 0, sizeof d->img_cache[i]);
    }
    d->img_cache_orden = 0;
}

static uint32_t img_cs_code(const char *nm) {
    if (!nm) return 0u;
    if (strcmp(nm, "DeviceGray") == 0 || strcmp(nm, "G") == 0) return 1u;
    if (strcmp(nm, "DeviceRGB") == 0 || strcmp(nm, "RGB") == 0) return 2u;
    if (strcmp(nm, "DeviceCMYK") == 0 || strcmp(nm, "CMYK") == 0) return 3u;
    return 0u;
}

static uint32_t img_filt_code(const char *nm) {
    if (!nm) return 0u;
    if (strcmp(nm, "FlateDecode") == 0 || strcmp(nm, "Fl") == 0) return 1u;
    if (strcmp(nm, "DCTDecode") == 0 || strcmp(nm, "DCT") == 0) return 2u;
    if (strcmp(nm, "JPXDecode") == 0) return 3u;
    if (strcmp(nm, "ASCII85Decode") == 0 || strcmp(nm, "A85") == 0) return 4u;
    if (strcmp(nm, "ASCIIHexDecode") == 0 || strcmp(nm, "AHx") == 0) return 5u;
    if (strcmp(nm, "RunLengthDecode") == 0 || strcmp(nm, "RL") == 0) return 6u;
    if (strcmp(nm, "LZWDecode") == 0 || strcmp(nm, "LZW") == 0) return 7u;
    if (strcmp(nm, "CCITTFaxDecode") == 0 || strcmp(nm, "CCF") == 0) return 8u;
    return 0u;
}

static uint64_t img_fnv1a_bytes(uint64_t h, const void *data, size_t n) {
    const uint8_t *p = (const uint8_t *)data;
    for (size_t i = 0; i < n; i++) {
        h ^= (uint64_t)p[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static int img_content_sig(PdfDoc *doc, const PdfObj *obj,
                           uint64_t *hash_out, int64_t *w_out, int64_t *h_out,
                           int *bpc_out, uint32_t *cs_filt_out,
                           const uint8_t **raw_out, size_t *raw_n_out) {
    if (!obj) return 0;
    const PdfObj *o = doc ? pdf_resolver(doc, obj) : obj;
    if (!o) return 0;
    if (pdf_bool(pdf_dict_get(o, "ImageMask"), 0)) return 0;
    if (pdf_dict_get(o, "SMask") || pdf_dict_get(o, "Mask") ||
        pdf_dict_get(o, "Decode") || pdf_dict_get(o, "DecodeParms") ||
        pdf_dict_get(o, "DP"))
        return 0;
    const PdfObj *cs = pdf_dict_get(o, "ColorSpace");
    if (doc && cs) cs = pdf_resolver(doc, cs);
    if (cs && pdf_tipo(cs) == PDF_ARRAY) {
        if (pdf_array_len(cs) != 1) return 0;
        cs = pdf_array_get(cs, 0);
        if (doc && cs) cs = pdf_resolver(doc, cs);
    }
    uint32_t cs_code = img_cs_code(cs ? pdf_nombre(cs) : NULL);
    if (!cs_code) return 0;
    const PdfObj *fl = pdf_dict_get(o, "Filter");
    if (doc && fl) fl = pdf_resolver(doc, fl);
    if (!fl) return 0;
    uint32_t filt1 = 0u, filt2 = 0u, nfilt = 0u;
    if (pdf_tipo(fl) == PDF_NOMBRE) {
        filt1 = img_filt_code(pdf_nombre(fl));
        if (!filt1) return 0;
        nfilt = 1u;
    } else if (pdf_tipo(fl) == PDF_ARRAY) {
        int nf = pdf_array_len(fl);
        if (nf < 1 || nf > 2) return 0;
        const PdfObj *f0 = pdf_array_get(fl, 0);
        if (doc && f0) f0 = pdf_resolver(doc, f0);
        filt1 = img_filt_code(f0 ? pdf_nombre(f0) : NULL);
        if (!filt1) return 0;
        nfilt = 1u;
        if (nf == 2) {
            const PdfObj *f1 = pdf_array_get(fl, 1);
            if (doc && f1) f1 = pdf_resolver(doc, f1);
            filt2 = img_filt_code(f1 ? pdf_nombre(f1) : NULL);
            if (!filt2) return 0;
            nfilt = 2u;
        }
    } else {
        return 0;
    }
    uint32_t cs_filt = cs_code | (filt1 << 4) | (filt2 << 12) | (nfilt << 20);
    double sw_d = pdf_num(pdf_dict_get(o, "Width"), 0.0);
    double sh_d = pdf_num(pdf_dict_get(o, "Height"), 0.0);
    if (!(sw_d >= 1.0 && sh_d >= 1.0) || sw_d > 1e8 || sh_d > 1e8 ||
        sw_d != floor(sw_d) || sh_d != floor(sh_d))
        return 0;
    double bpc_d = pdf_num(pdf_dict_get(o, "BitsPerComponent"), 8.0);
    if (bpc_d < 1.0 || bpc_d > 16.0 || bpc_d != floor(bpc_d)) return 0;
    int64_t sw = (int64_t)sw_d, sh = (int64_t)sh_d;
    int bpc = (int)bpc_d;
    size_t raw_n = 0;
    const uint8_t *raw = pdf_stream_crudo(o, &raw_n);
    if (!raw || raw_n == 0 || raw_n > (4u << 20)) return 0;
    uint64_t h = UINT64_C(14695981039346656037);
    h = img_fnv1a_bytes(h, &sw, sizeof sw);
    h = img_fnv1a_bytes(h, &sh, sizeof sh);
    h = img_fnv1a_bytes(h, &bpc, sizeof bpc);
    h = img_fnv1a_bytes(h, &cs_filt, sizeof cs_filt);
    h = img_fnv1a_bytes(h, &raw_n, sizeof raw_n);
    h = img_fnv1a_bytes(h, raw, raw_n);
    *hash_out = h;
    *w_out = sw;
    *h_out = sh;
    *bpc_out = bpc;
    *cs_filt_out = cs_filt;
    *raw_out = raw;
    *raw_n_out = raw_n;
    return 1;
}

static const ImagenReducida *img_cache_buscar(DispositivoAnacleto *d, const PdfObj *obj,
                                              int ancho, int alto,
                                              const PdfObj *const def_cs[3],
                                              int con_mascara, uint32_t rgba_mask) {
    const ImagenReducida *mejor = NULL;
    ImagenCacheSlot *mejor_sl = NULL;
    int64_t mejor_px = 0;
    for (int i = 0; i < IMAGEN_CACHE_SLOTS; i++) {
        ImagenCacheSlot *sl = &d->img_cache[i];
        if (!sl->valido) continue;
        if (sl->objeto != obj ||
            sl->default_cs[0] != def_cs[0] || sl->default_cs[1] != def_cs[1] ||
            sl->default_cs[2] != def_cs[2] || sl->con_mascara != con_mascara ||
            sl->rgba_mask != rgba_mask)
            continue;
        if (sl->ancho == ancho && sl->alto == alto) {
            sl->lru = ++d->img_cache_orden;
            return &sl->red;
        }
        // Reutilizar una copia ligeramente mayor (<= 2x por lado) evita re-decodificar
        // imágenes grandes cuando un Form cambia por una fracción de píxel (issue16263).
        if (sl->ancho >= ancho && sl->alto >= alto &&
            (int64_t)sl->ancho <= (int64_t)ancho * 2 &&
            (int64_t)sl->alto <= (int64_t)alto * 2) {
            int64_t px = (int64_t)sl->ancho * (int64_t)sl->alto;
            if (!mejor || px < mejor_px) {
                mejor = &sl->red;
                mejor_sl = sl;
                mejor_px = px;
            }
        }
    }
    if (mejor_sl) {
        mejor_sl->lru = ++d->img_cache_orden;
        return mejor;
    }
    if (!con_mascara) {
        uint64_t sig_hash = 0;
        int64_t sw = 0, sh = 0;
        int bpc = 0;
        uint32_t cs_filt = 0;
        const uint8_t *raw = NULL;
        size_t raw_n = 0;
        if (img_content_sig(d->doc, obj, &sig_hash, &sw, &sh, &bpc,
                            &cs_filt, &raw, &raw_n)) {
            for (int i = 0; i < IMAGEN_CACHE_SLOTS; i++) {
                ImagenCacheSlot *sl = &d->img_cache[i];
                if (!sl->valido || !sl->tiene_sig) continue;
                if (sl->default_cs[0] != def_cs[0] || sl->default_cs[1] != def_cs[1] ||
                    sl->default_cs[2] != def_cs[2] || sl->con_mascara != con_mascara ||
                    sl->rgba_mask != rgba_mask)
                    continue;
                if (sl->sig_hash != sig_hash || sl->sig_w != sw || sl->sig_h != sh ||
                    sl->sig_bpc != bpc || sl->sig_cs_filt != cs_filt ||
                    sl->sig_raw_n != raw_n)
                    continue;
                if (sl->sig_raw != raw && memcmp(sl->sig_raw, raw, raw_n) != 0)
                    continue;
                if (sl->ancho == ancho && sl->alto == alto) {
                    sl->lru = ++d->img_cache_orden;
                    return &sl->red;
                }
                if (sl->ancho >= ancho && sl->alto >= alto &&
                    (int64_t)sl->ancho <= (int64_t)ancho * 2 &&
                    (int64_t)sl->alto <= (int64_t)alto * 2) {
                    int64_t px = (int64_t)sl->ancho * (int64_t)sl->alto;
                    if (!mejor || px < mejor_px) {
                        mejor = &sl->red;
                        mejor_sl = sl;
                        mejor_px = px;
                    }
                }
            }
            if (mejor_sl) mejor_sl->lru = ++d->img_cache_orden;
        }
    }
    return mejor;
}

static void img_cache_guardar(DispositivoAnacleto *d, const PdfObj *obj,
                              int ancho, int alto,
                              const PdfObj *const def_cs[3],
                              int con_mascara, uint32_t rgba_mask,
                              ImagenReducida *red) {
    if (!red || !red->rgb || red->ancho <= 0 || red->alto <= 0) {
        if (red) imagen_reducida_liberar(red);
        return;
    }
    size_t bytes = (size_t)red->ancho * (size_t)red->alto * 4u;
    if (bytes > IMAGEN_CACHE_MAX_BYTES) {
        imagen_reducida_liberar(red);
        return;
    }
    int victim = 0;
    for (int i = 0; i < IMAGEN_CACHE_SLOTS; i++) {
        if (!d->img_cache[i].valido) {
            victim = i;
            break;
        }
        if (d->img_cache[i].lru < d->img_cache[victim].lru) victim = i;
    }
    if (d->img_cache[victim].valido) imagen_reducida_liberar(&d->img_cache[victim].red);
    ImagenCacheSlot *sl = &d->img_cache[victim];
    sl->objeto = obj;
    sl->ancho = ancho;
    sl->alto = alto;
    sl->default_cs[0] = def_cs[0];
    sl->default_cs[1] = def_cs[1];
    sl->default_cs[2] = def_cs[2];
    sl->con_mascara = con_mascara;
    sl->rgba_mask = rgba_mask;
    if (!con_mascara &&
        img_content_sig(d->doc, obj, &sl->sig_hash, &sl->sig_w, &sl->sig_h,
                        &sl->sig_bpc, &sl->sig_cs_filt, &sl->sig_raw, &sl->sig_raw_n)) {
        sl->tiene_sig = 1;
    } else {
        sl->tiene_sig = 0;
        sl->sig_hash = 0;
        sl->sig_w = 0;
        sl->sig_h = 0;
        sl->sig_bpc = 0;
        sl->sig_cs_filt = 0;
        sl->sig_raw = NULL;
        sl->sig_raw_n = 0;
    }
    sl->red = *red;
    sl->lru = ++d->img_cache_orden;
    sl->valido = 1;
    red->rgb = NULL;
    red->alfa = NULL;
}

static void imagen_req_tam(Matriz m, int *out_w, int *out_h) {
    double w = fabs(m.a) + fabs(m.c);
    double h = fabs(m.b) + fabs(m.d);
    int ancho = 1, alto = 1;
    if (w >= 4096.0) ancho = 4096;
    else if (w > 0.0) ancho = (int)ceil(w) + 1;
    if (ancho < 1) ancho = 1;
    else if (ancho > 4096) ancho = 4096;
    if (h >= 4096.0) alto = 4096;
    else if (h > 0.0) alto = (int)ceil(h) + 1;
    if (alto < 1) alto = 1;
    else if (alto > 4096) alto = 4096;
    *out_w = ancho;
    *out_h = alto;
}

static uint32_t color_a_rgba32(Color c) {
    uint32_t r = (uint32_t)(c.r <= 0.0f ? 0.0f : (c.r >= 1.0f ? 255.0f : c.r * 255.0f + 0.5f));
    uint32_t g = (uint32_t)(c.g <= 0.0f ? 0.0f : (c.g >= 1.0f ? 255.0f : c.g * 255.0f + 0.5f));
    uint32_t b = (uint32_t)(c.b <= 0.0f ? 0.0f : (c.b >= 1.0f ? 255.0f : c.b * 255.0f + 0.5f));
    uint32_t a = (uint32_t)(c.a <= 0.0f ? 0.0f : (c.a >= 1.0f ? 255.0f : c.a * 255.0f + 0.5f));
    return r | (g << 8) | (b << 16) | (a << 24);
}

// Camino rápido sin copia para imágenes RGB8 enormes comprimidas con un único
// FlateDecode sin predictor, sin máscaras ni /Decode no trivial: infla en
// paralelo usando búferes en anillo y reduce por cajas directamente sobre el
// mmap del PDF, evitando reservar los gigabytes descomprimidos en memoria.
static int intentar_flate_rgb8_directo(DispositivoAnacleto *d, const PdfObj *obj,
                                       Matriz m, Rect area,
                                       ImagenReducida *out_red,
                                       int64_t *out_sw, int64_t *out_sh) {
    if (!d->doc || !d->destino || !d->pool) return 0;
    int hilos = pool_nucleos(d->pool);
    if (hilos < 1) hilos = 1;
    obj = pdf_resolver(d->doc, obj);
    if (!obj || pdf_tipo(obj) != PDF_STREAM) return 0;
    if (pdf_bool(pdf_dict_get(obj, "ImageMask"), 0)) return 0;
    if (pdf_dict_get(obj, "SMask") || pdf_dict_get(obj, "Mask")) return 0;
    const PdfObj *bo = pdf_dict_get(obj, "BitsPerComponent");
    if (bo && (int)pdf_num(bo, 0) != 8) return 0;
    const PdfObj *cs = pdf_dict_get(obj, "ColorSpace");
    const char *csn = NULL;
    if (cs && pdf_tipo(cs) == PDF_ARRAY && pdf_array_len(cs) == 1)
        csn = pdf_nombre(pdf_array_get(cs, 0));
    else if (cs)
        csn = pdf_nombre(cs);
    if (!csn || strcmp(csn, "DeviceRGB") != 0) return 0;
    const PdfObj *dec = pdf_dict_get(obj, "Decode");
    if (dec) {
        if (pdf_tipo(dec) != PDF_ARRAY || pdf_array_len(dec) != 6) return 0;
        for (int i = 0; i < 6; i++) {
            double esperado = (i & 1) ? 1.0 : 0.0;
            if (pdf_num(pdf_array_get(dec, i), -1.0) != esperado) return 0;
        }
    }
    const PdfObj *fs = pdf_dict_get(obj, "Filter");
    if (!fs) return 0;
    const char *fn = NULL;
    if (pdf_tipo(fs) == PDF_ARRAY) {
        if (pdf_array_len(fs) != 1) return 0;
        fn = pdf_nombre(pdf_array_get(fs, 0));
    } else {
        fn = pdf_nombre(fs);
    }
    if (!fn || (strcmp(fn, "FlateDecode") != 0 && strcmp(fn, "Fl") != 0)) return 0;
    const PdfObj *dp = pdf_dict_get(obj, "DecodeParms");
    if (!dp) dp = pdf_dict_get(obj, "DP");
    int predictor = 1;
    if (dp) {
        if (pdf_tipo(dp) == PDF_ARRAY) dp = pdf_array_get(dp, 0);
        if (dp && pdf_tipo(dp) == PDF_DIC) {
            predictor = (int)pdf_num(pdf_dict_get(dp, "Predictor"), 1);
            if (predictor != 1 && predictor != 2 && !(predictor >= 10 && predictor <= 15))
                return 0;
            if (predictor > 1) {
                if ((int)pdf_num(pdf_dict_get(dp, "Colors"), 1) != 3) return 0;
                if ((int)pdf_num(pdf_dict_get(dp, "BitsPerComponent"), 8) != 8) return 0;
            }
        }
    }
    double sw_d = pdf_num(pdf_dict_get(obj, "Width"), 0);
    double sh_d = pdf_num(pdf_dict_get(obj, "Height"), 0);
    if (!(sw_d >= 1 && sh_d >= 1) || sw_d > 1e8 || sh_d > 1e8) return 0;
    int64_t sw = (int64_t)sw_d, sh = (int64_t)sh_d;
    if (predictor > 1 && dp && pdf_tipo(dp) == PDF_DIC) {
        double cols = pdf_num(pdf_dict_get(dp, "Columns"), (double)sw);
        if ((int64_t)cols != sw) return 0;
    }

    int ancho = 1, alto = 1;
    double w = fabs(m.a) + fabs(m.c), h = fabs(m.b) + fabs(m.d);
    const int max_red = 4096;
    int ss = (w > 0.0 && h > 0.0 && (double)sw >= 4.0 * w && (double)sh >= 4.0 * h) ? 2 : 1;
    if (w * (double)ss >= (double)max_red) ancho = max_red;
    else if (w > 0.0) ancho = (int)ceil(w) * ss + 1;
    if (h * (double)ss >= (double)max_red) alto = max_red;
    else if (h > 0.0) alto = (int)ceil(h) * ss + 1;
    if (ancho > max_red) ancho = max_red;
    if (alto > max_red) alto = max_red;

    if (sw < 1024 || sh < 1024 || sw <= ancho || sh <= alto) return 0;
    if ((uint64_t)sw * (uint64_t)sh * 3u < (16u * 1024u * 1024u)) return 0;

    size_t raw_n = 0;
    const uint8_t *raw = pdf_stream_crudo(obj, &raw_n);
    if (!raw || raw_n < (4u * 1024u * 1024u)) return 0;

    uint8_t *rgb = a_malloc((size_t)ancho * (size_t)alto * 3u);
    if (!rgb) return 0;
    int rc_inf = (predictor > 1)
                     ? inflar_paralelo_rgb8_pred_reducir(raw, raw_n, 0, hilos, sw, sh,
                                                         predictor, ancho, alto, rgb)
                     : inflar_paralelo_rgb8_reducir(raw, raw_n, 0, hilos, sw, sh,
                                                      ancho, alto, rgb);
    if (rc_inf != 0) {
        free(rgb);
        return 0;
    }
    ImagenReducida red;
    memset(&red, 0, sizeof red);
    red.ancho = ancho;
    red.alto = alto;
    red.rgb = rgb;
    red.alfa = NULL;
    AEstado estado = imagen_dibujar_reducida(&red, d->destino, m, area);
    if (out_red) {
        *out_red = red;
        if (out_sw) *out_sw = sw;
        if (out_sh) *out_sh = sh;
    } else {
        imagen_reducida_liberar(&red);
    }
    anotar_error(d, estado, "imagen");
    return 1;
}

typedef struct {
    const ImagenPintada *im;
} OpImagenCtx;

static void dispositivo_rellenar_patron(void *ctx, const RutaContenido *r, int regla,
                                        const PatronRelleno *patron, const Clip *clip);

static void imagen(void *base, const ImagenPintada *im, const Clip *clip);

static void op_imagen_cb(DispositivoAnacleto *d, void *ctx) {
    const OpImagenCtx *o = (const OpImagenCtx *)ctx;
    imagen(d, o->im, NULL);
}

static void imagen(void *base, const ImagenPintada *im, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->saltar) return;  // contenido de una textura ya dibujada
    if (d->circ_activo || d->guion_activo || d->punto_activo || d->trazo_rep_activo)
        circ_flush(d);
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;
    Estado *e = estado_actual(d);
    if (!d->destino || !im) return;
    int en_ko = ko_activo(d);
    int en_ras = rastreo_activo(d);
    int aislar_el = en_ko || en_ras;
    int clip_rect = clip_todo_rect_alineado(clip, e->ctm);
    // Acumulador exacto de cobertura fraccional para imágenes opacas alineadas
    // de altura subpíxel (< 1 px), evitando que decenas de tiras apiladas se
    // destiñan por mezcla Source-Over sucesiva (imagenes_finas).
    if (!aislar_el && clip_rect && im->objeto && d->doc && !im->con_mascara &&
        !im->hay_patron && lienzo_formato(d->destino) == LIENZO_U8 &&
        !im->default_cs[0] && !im->default_cs[1] && !im->default_cs[2] &&
        !pdf_dict_get(im->objeto, "SMask") && !pdf_dict_get(im->objeto, "Mask") &&
        !pdf_bool(pdf_dict_get(im->objeto, "ImageMask"), 0)) {
        Matriz m_dev = matriz_mul(im->matriz, e->ctm);
        if (m_dev.b == 0.0 && m_dev.c == 0.0 &&
            isfinite(m_dev.a) && isfinite(m_dev.d) &&
            isfinite(m_dev.e) && isfinite(m_dev.f)) {
            Rect unidad = {0, 0, 1, 1};
            Rect box_dev = caja_transformada(unidad, m_dev);
            double bh_px = box_dev.y1 - box_dev.y0;
            double bw_px = box_dev.x1 - box_dev.x0;
            if (bh_px > 0.0 && bh_px < 1.0 && bw_px > 0.0) {
                Rect area = rect_interseca(box_dev, recorte_operacion(d, e, clip));
                Rect dst_r = rect_interseca(
                    rect_trasladar(area, -d->origen.x, -d->origen.y),
                    rect_lienzo(d->destino));
                int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
                if (!rect_vacio_p(dst_r) && lw > 0 && lh > 0 &&
                    (size_t)lw * (size_t)lh <= 4194304u) {
                    int w_dec = pixeles_de(bw_px);
                    if (w_dec < 1) w_dec = 1;
                    if (w_dec > 4096) w_dec = 4096;
                    if (d->im_sub_last_obj != im->objeto || d->im_sub_last_w != w_dec ||
                        !d->im_sub_last_rgba) {
                        size_t rneed = (size_t)w_dec * 4u;
                        if (d->im_sub_last_cap < rneed) {
                            uint8_t *nr = a_malloc(rneed);
                            if (nr) {
                                free(d->im_sub_last_rgba);
                                d->im_sub_last_rgba = nr;
                                d->im_sub_last_cap = rneed;
                            }
                        }
                        Lienzo *rl = d->im_sub_last_rgba ? lienzo_nuevo(w_dec, 1) : NULL;
                        if (rl && lienzo_formato(rl) == LIENZO_U8) {
                            AEstado st = imagen_dibujar_color(
                                d->doc, im->objeto, rl,
                                (Matriz){(double)w_dec, 0.0, 0.0, 1.0, 0.0, 0.0},
                                (Rect){0.0, 0.0, (double)w_dec, 1.0},
                                (Color){0.0f, 0.0f, 0.0f, 1.0f});
                            if (st == A_OK) {
                                memcpy(d->im_sub_last_rgba, lienzo_datos_const(rl), rneed);
                                d->im_sub_last_obj = im->objeto;
                                d->im_sub_last_w = w_dec;
                            }
                            lienzo_libre(rl);
                        } else {
                            lienzo_libre(rl);
                        }
                    }
                    if (d->im_sub_last_obj == im->objeto && d->im_sub_last_w == w_dec &&
                        d->im_sub_last_rgba) {
                        if (d->im_sub_activo &&
                            (d->im_sub_destino != d->destino ||
                             (d->im_sub_cov_y1 > d->im_sub_cov_y0 &&
                              dst_r.y0 < d->im_sub_cov_y1 - 1e-4 &&
                              dst_r.y1 > d->im_sub_cov_y0 + 1e-4)))
                            im_sub_flush(d);
                        if (!d->im_sub_activo) {
                            size_t need = (size_t)lw * (size_t)lh * 4u;
                            if (d->im_sub_acc_cap < need) {
                                float *na = a_calloc(need, sizeof(float));
                                if (na) {
                                    free(d->im_sub_acc);
                                    d->im_sub_acc = na;
                                    d->im_sub_acc_cap = need;
                                }
                            }
                            if (d->im_sub_acc && d->im_sub_acc_cap >= need) {
                                d->im_sub_activo = 1;
                                d->im_sub_destino = d->destino;
                                d->im_sub_w = lw;
                                d->im_sub_h = lh;
                                d->im_sub_y0 = lh;
                                d->im_sub_y1 = -1;
                                d->im_sub_cov_y0 = 1e30;
                                d->im_sub_cov_y1 = -1e30;
                            }
                        }
                        if (d->im_sub_activo) {
                            double lx0 = box_dev.x0 - d->origen.x;
                            double lx1 = box_dev.x1 - d->origen.x;
                            int py0 = (int)floor(dst_r.y0), py1 = (int)ceil(dst_r.y1);
                            int px0 = (int)floor(dst_r.x0), px1 = (int)ceil(dst_r.x1);
                            if (py0 < 0) py0 = 0;
                            if (py1 > lh) py1 = lh;
                            if (px0 < 0) px0 = 0;
                            if (px1 > lw) px1 = lw;
                            double inv_bw = 1.0 / (lx1 - lx0);
                            int hit = 0;
                            for (int py = py0; py < py1; py++) {
                                double dy0 = fmax((double)py, dst_r.y0);
                                double dy1 = fmin((double)(py + 1), dst_r.y1);
                                double cy = dy1 - dy0;
                                if (!(cy > 0.0)) continue;
                                float *ar = d->im_sub_acc + (size_t)py * (size_t)lw * 4u;
                                for (int px = px0; px < px1; px++) {
                                    double dx0 = fmax((double)px, dst_r.x0);
                                    double dx1 = fmin((double)(px + 1), dst_r.x1);
                                    double cx = dx1 - dx0;
                                    if (!(cx > 0.0)) continue;
                                    double u = (((double)px + 0.5) - lx0) * inv_bw;
                                    int sx = (int)floor(u * (double)w_dec);
                                    if (sx < 0) sx = 0;
                                    else if (sx >= w_dec) sx = w_dec - 1;
                                    const uint8_t *sp = d->im_sub_last_rgba + (size_t)sx * 4u;
                                    float sa = (float)sp[3] * (1.0f / 255.0f);
                                    float cov = (float)(cx * cy) * sa;
                                    ar[(size_t)px * 4u + 0u] += (float)sp[0] * (float)(cx * cy);
                                    ar[(size_t)px * 4u + 1u] += (float)sp[1] * (float)(cx * cy);
                                    ar[(size_t)px * 4u + 2u] += (float)sp[2] * (float)(cx * cy);
                                    ar[(size_t)px * 4u + 3u] += cov;
                                    hit = 1;
                                }
                            }
                            if (hit) {
                                if (py0 < d->im_sub_y0) d->im_sub_y0 = py0;
                                if (py1 - 1 > d->im_sub_y1) d->im_sub_y1 = py1 - 1;
                                if (dst_r.y0 < d->im_sub_cov_y0) d->im_sub_cov_y0 = dst_r.y0;
                                if (dst_r.y1 > d->im_sub_cov_y1) d->im_sub_cov_y1 = dst_r.y1;
                                marcar_sucio(d, area);
                            }
                            return;
                        }
                    }
                }
            }
        }
    }
    im_sub_flush(d);
    if (!clip_rect || aislar_el) {
        if (im->objeto && !d->doc) return;
        Rect unidad = {0, 0, 1, 1};
        Matriz m_dev = matriz_mul(im->matriz, e->ctm);
        Rect area = rect_interseca(caja_transformada(unidad, m_dev),
                                   recorte_operacion(d, e, clip));
        if (rect_vacio_p(area)) return;
        float elem_op = 1.0f;
        ImagenPintada im_cp = *im;
        if (aislar_el && im->con_mascara) {
            Color cm = (im->color.a > 0.0f || im->opacidad > 0.0)
                           ? color_con_alfa(im->color, im->opacidad)
                           : color_con_alfa(e->relleno, e->opacidad_relleno);
            elem_op = cm.a < 0.0f ? 0.0f : (cm.a > 1.0f ? 1.0f : cm.a);
            im_cp.color = (Color){cm.r, cm.g, cm.b, 1.0f};
            im_cp.opacidad = 1.0;
        }
        OpImagenCtx o = {&im_cp};
        operar_con_mascara_o_ko(d, e, clip, area, !clip_rect, en_ko,
                                elem_op, op_imagen_cb, &o);
        return;
    }
    if (im->con_mascara && im->hay_patron && im->patron.objeto &&
        lienzo_formato(d->destino) == LIENZO_U8 && (!im->objeto || d->doc)) {
        Rect unidad = {0, 0, 1, 1};
        Matriz m_dev = matriz_mul(im->matriz, e->ctm);
        Rect area = rect_interseca(caja_transformada(unidad, m_dev),
                                   recorte_operacion(d, e, clip));
        if (rect_vacio_p(area)) return;
        Rect dst_area = rect_pixeles(rect_interseca(
            rect_trasladar(area, -d->origen.x, -d->origen.y), rect_lienzo(d->destino)));
        if (rect_vacio_p(dst_area)) return;
        int tx = (int)dst_area.x0, ty = (int)dst_area.y0;
        int tw = pixeles_de(dst_area.x1 - dst_area.x0);
        int th = pixeles_de(dst_area.y1 - dst_area.y0);
        if (tw <= 0 || th <= 0 || (int64_t)tw * th > 16777216) return;

        Lienzo *mask = lienzo_nuevo(tw, th);
        Lienzo *pat_l = lienzo_nuevo(tw, th);
        if (!mask || !pat_l) {
            lienzo_libre(mask);
            lienzo_libre(pat_l);
            return;
        }
        Lienzo *dest_ant = d->destino;
        Punto orig_ant = d->origen;
        Rect sucio_ant = d->sucio;
        Pintor *pincel_ant = d->pincel;
        Lienzo *pl_ant = d->pincel_lienzo;
        Rect clip_ant = e->clip;
        Matriz ctm_ant = e->ctm;
        double op_rel_ant = e->opacidad_relleno;
        Punto orig_tmp = {orig_ant.x + (double)tx, orig_ant.y + (double)ty};
        Rect clip_tmp = rect_trasladar((Rect){0, 0, (double)tw, (double)th},
                                       orig_tmp.x, orig_tmp.y);

        // 1. Rasterizar el esténcil ImageMask como alfa en mask.
        d->destino = mask;
        d->origen = orig_tmp;
        d->sucio = rect_vacio();
        d->pincel = NULL;
        d->pincel_lienzo = NULL;
        e->clip = clip_tmp;
        if (im->objeto) {
            Matriz m_l = matriz_mul(m_dev, traslacion(-orig_tmp.x, -orig_tmp.y));
            Rect ra = {0, 0, (double)tw, (double)th};
            AEstado st = imagen_dibujar_color_def(d->doc, im->objeto, mask, m_l, ra,
                                                  (Color){1, 1, 1, 1}, im->default_cs);
            anotar_error(d, st, "imagen");
        } else {
            ImagenPintada im_m = *im;
            im_m.hay_patron = 0;
            im_m.color = (Color){1, 1, 1, 1};
            im_m.opacidad = 1.0;
            imagen_inline(d, e, &im_m, NULL);
        }
        circ_flush(d);
        if (d->pincel) pintor_libre(d->pincel);

        // 2. Pintar el patrón activo sobre el cuadrado unidad transformado.
        Estado *e_s2 = estado_actual(d);
        d->destino = pat_l;
        d->origen = orig_tmp;
        d->sucio = rect_vacio();
        d->pincel = NULL;
        d->pincel_lienzo = NULL;
        e_s2->clip = clip_tmp;
        e_s2->ctm = d->estado[0].ctm;
        e_s2->opacidad_relleno = 1.0;
        Punto p0 = matriz_aplica(im->matriz, (Punto){0, 0});
        Punto p1 = matriz_aplica(im->matriz, (Punto){1, 0});
        Punto p2 = matriz_aplica(im->matriz, (Punto){1, 1});
        Punto p3 = matriz_aplica(im->matriz, (Punto){0, 1});
        if (isfinite(p0.x) && isfinite(p0.y) && isfinite(p1.x) && isfinite(p1.y) &&
            isfinite(p2.x) && isfinite(p2.y) && isfinite(p3.x) && isfinite(p3.y)) {
            Rect rbox = rect_vacio();
            rbox = rect_union(rbox, (Rect){p0.x, p0.y, p0.x, p0.y});
            rbox = rect_union(rbox, (Rect){p1.x, p1.y, p1.x, p1.y});
            rbox = rect_union(rbox, (Rect){p2.x, p2.y, p2.x, p2.y});
            rbox = rect_union(rbox, (Rect){p3.x, p3.y, p3.x, p3.y});
            Segmento rs[5] = {
                {SEG_MOVER, p0, p0, p0},
                {SEG_LINEA, p1, p1, p1},
                {SEG_LINEA, p2, p2, p2},
                {SEG_LINEA, p3, p3, p3},
                {SEG_CERRAR, p0, p0, p0},
            };
            RutaContenido rr = {rs, 5, 5, rbox};
            dispositivo_rellenar_patron(d, &rr, REGLA_NO_CERO, &im->patron, NULL);
        }
        circ_flush(d);
        if (d->pincel) pintor_libre(d->pincel);

        d->destino = dest_ant;
        d->origen = orig_ant;
        d->sucio = sucio_ant;
        d->pincel = pincel_ant;
        d->pincel_lienzo = pl_ant;
        // Re-obtener estado_actual(d): dispositivo_rellenar_patron pudo realojar d->estado.
        Estado *e_rest = estado_actual(d);
        e_rest->clip = clip_ant;
        e_rest->ctm = ctm_ant;
        e_rest->opacidad_relleno = op_rel_ant;

        // 3. Componer el patrón modulado por el alfa del esténcil.
        float op = (float)(im->opacidad < 0.0 ? 0.0 : (im->opacidad > 1.0 ? 1.0 : im->opacidad));
        if (op > 0.0f && lienzo_formato(mask) == LIENZO_U8 && lienzo_formato(pat_l) == LIENZO_U8) {
            uint8_t *dst = lienzo_datos(dest_ant);
            int dp = lienzo_paso(dest_ant);
            const uint8_t *mb = lienzo_datos_const(mask);
            int mp = lienzo_paso(mask);
            const uint8_t *sb = lienzo_datos_const(pat_l);
            int sp = lienzo_paso(pat_l);
            for (int y = 0; y < th; y++) {
                uint8_t *dr = dst + (size_t)(ty + y) * (size_t)dp + (size_t)tx * 4u;
                const uint8_t *mr = mb + (size_t)y * (size_t)mp;
                const uint8_t *sr = sb + (size_t)y * (size_t)sp;
                for (int x = 0; x < tw; x++) {
                    uint8_t ma = mr[x * 4 + 3];
                    if (!ma) continue;
                    uint8_t sa = sr[x * 4 + 3];
                    if (!sa) continue;
                    float f = ((float)ma * (1.0f / 255.0f)) * op;
                    float src_a = ((float)sa * (1.0f / 255.0f)) * f;
                    float ic = 1.0f - src_a;
                    uint8_t *q = dr + (size_t)x * 4u;
                    float ro = (float)sr[x * 4 + 0] * f + ic * (float)q[0] + 0.5f;
                    float go = (float)sr[x * 4 + 1] * f + ic * (float)q[1] + 0.5f;
                    float bo = (float)sr[x * 4 + 2] * f + ic * (float)q[2] + 0.5f;
                    float ao = src_a * 255.0f + ic * (float)q[3] + 0.5f;
                    q[0] = (uint8_t)(ro > 255.0f ? 255.0f : ro);
                    q[1] = (uint8_t)(go > 255.0f ? 255.0f : go);
                    q[2] = (uint8_t)(bo > 255.0f ? 255.0f : bo);
                    q[3] = (uint8_t)(ao > 255.0f ? 255.0f : ao);
                }
            }
            marcar_sucio(d, area);
        }
        pintores_banda_olvidar(d, mask);
        pintores_banda_olvidar(d, pat_l);
        lienzo_libre(mask);
        lienzo_libre(pat_l);
        return;
    }
    if (im->objeto) {
        if (!d->doc) return;
        Rect unidad = {0, 0, 1, 1};
        // im->matriz es el cuadrado unidad al espacio de usuario de la página.
        Matriz m_dev = matriz_mul(im->matriz, e->ctm);
        Rect area = rect_interseca(caja_transformada(unidad, m_dev),
                                   recorte_operacion(d, e, clip));
        if (rect_vacio_p(area)) return;
        marcar_sucio(d, area);
        Matriz m_l = matriz_mul(m_dev, traslacion(-d->origen.x, -d->origen.y));
        Rect ra = rect_trasladar(area, -d->origen.x, -d->origen.y);
        int req_w = 1, req_h = 1;
        imagen_req_tam(m_l, &req_w, &req_h);
        Color col_mask = (im->color.a > 0.0f || im->opacidad > 0.0)
                             ? color_con_alfa(im->color, im->opacidad)
                             : color_con_alfa(e->relleno, e->opacidad_relleno);
        uint32_t rgba_mask = im->con_mascara ? color_a_rgba32(col_mask) : 0u;
        const ImagenReducida *cached =
            img_cache_buscar(d, im->objeto, req_w, req_h, im->default_cs,
                             im->con_mascara, rgba_mask);
        if (cached) {
            AEstado estado = imagen_dibujar_reducida(cached, d->destino, m_l, ra);
            anotar_error(d, estado, "imagen");
            return;
        }
        int sin_def_cs = !im->default_cs[0] && !im->default_cs[1] && !im->default_cs[2];
        if (sin_def_cs) {
            ImagenReducida red_fast;
            memset(&red_fast, 0, sizeof red_fast);
            int64_t fast_sw = 0, fast_sh = 0;
            if (intentar_flate_rgb8_directo(d, im->objeto, m_l, ra,
                                            &red_fast, &fast_sw, &fast_sh)) {
                int64_t src_px = (fast_sw > 0 && fast_sh > 0 &&
                                  fast_sw <= INT64_MAX / fast_sh)
                                     ? fast_sw * fast_sh
                                     : 0;
                if (src_px >= IMAGEN_CACHE_MIN_PIXELS) {
                    img_cache_guardar(d, im->objeto, req_w, req_h, im->default_cs,
                                      im->con_mascara, rgba_mask, &red_fast);
                } else {
                    imagen_reducida_liberar(&red_fast);
                }
                return;
            }
        }
        FuenteImagen fuente;
        memset(&fuente, 0, sizeof fuente);
        AEstado estado = pdf_imagen_fuente_def(d->doc, im->objeto, &fuente, im->default_cs);
        if (estado == A_OK) {
            if (fuente.mascara) fuente.relleno = col_mask;
            ImagenReducida red;
            memset(&red, 0, sizeof red);
            estado = imagen_decodificar(&fuente, req_w, req_h, &red);
            if (estado == A_OK) {
                estado = imagen_dibujar_reducida(&red, d->destino, m_l, ra);
                int64_t src_px = (fuente.ancho > 0 && fuente.alto > 0 &&
                                  fuente.ancho <= INT64_MAX / fuente.alto)
                                     ? fuente.ancho * fuente.alto
                                     : 0;
                size_t red_bytes = (red.ancho > 0 && red.alto > 0)
                                       ? (size_t)red.ancho * (size_t)red.alto * 4u
                                       : (size_t)-1;
                int64_t min_px = (pdf_dict_get(im->objeto, "SMask") ||
                                  pdf_dict_get(im->objeto, "Mask"))
                                     ? INT64_C(4096)
                                     : IMAGEN_CACHE_MIN_PIXELS;
                if (src_px >= min_px && red_bytes <= IMAGEN_CACHE_MAX_BYTES) {
                    img_cache_guardar(d, im->objeto, req_w, req_h, im->default_cs,
                                      im->con_mascara, rgba_mask, &red);
                } else {
                    imagen_reducida_liberar(&red);
                }
            }
        }
        imagen_fuente_liberar(&fuente);
        anotar_error(d, estado, "imagen");
    } else {
        imagen_inline(d, e, im, clip);
    }
}

// ------------------------------------------------------------------ patrones

// Tope de patrones construidos por dispositivo: un PDF hostil con miles de
// patrones distintos no puede crecer sin límite. Al llegar, los nuevos no se
// construyen (se dejan de pintar) y los ya hechos se siguen usando.
#define PATRONES_MAX 4096

static const PdfObj *resolver_en(DispositivoAnacleto *d, const PdfObj *o) {
    return d->doc ? pdf_resolver(d->doc, o) : o;
}

// Construye (o reutiliza) el Patron de un objeto PDF de patrón de mosaico. Los
// hijos de /Resources /Pattern se construyen también y se guardan en la caché
// del dispositivo: cuando el contenido de una celda hace /A Do, el intérprete
// entrega el mismo objeto resuelto y se encuentra el mismo Patron.
//
// La /Matrix del patrón no se pone aquí: el intérprete la compone en la matriz
// que llega con el relleno, así que el Patron va con identidad.
//
// Los sombreados de patrón (/PatternType 2) no tienen celda que interpretar y
// no se construyen: se dejan sin pintar.
static int patron_indice_de(DispositivoAnacleto *d, const PdfObj *obj, int profundidad) {
    if (!d || !obj || profundidad > PATRON_PROFUNDIDAD) return -1;
    for (int i = 0; i < d->n_patrones; i++)
        if (d->patrones[i].objeto == obj) return i;
    if (d->n_patrones >= PATRONES_MAX) return -1;
    int tipo = pdf_tipo(obj);
    if (tipo != PDF_DIC && tipo != PDF_STREAM) return -1;
    if ((int)pdf_num(pdf_dict_get(obj, "PatternType"), 1) != 1) return -1;

    if (d->n_patrones == d->cap_patrones) {
        int cap = d->cap_patrones ? d->cap_patrones * 2 : 16;
        if (cap > PATRONES_MAX) cap = PATRONES_MAX;
        PatronConstruido *q = a_realloc(d->patrones, (size_t)cap * sizeof *q);
        if (!q) return -1;
        d->patrones = q;
        d->cap_patrones = cap;
    }
    Patron *p = patron_nuevo();
    if (!p) return -1;
    Rect caja = {0, 0, 1, 1};
    rect_de_array(pdf_dict_get(obj, "BBox"), &caja);
    patron_bbox(p, caja);
    patron_paso(p, pdf_num(pdf_dict_get(obj, "XStep"), 1),
                pdf_num(pdf_dict_get(obj, "YStep"), 1));
    patron_matriz(p, matriz_identidad());
    patron_recursos(p, pdf_dict_get(obj, "Resources"));
    uint8_t *datos = NULL;
    size_t n = 0;
    if (tipo == PDF_STREAM) datos = pdf_stream(obj, &n);
    patron_contenido(p, datos, n);

    // Se guarda antes de bajar: un ciclo del PDF (/A contiene /A) reencuentra
    // este mismo patrón y termina por el límite de profundidad.
    int entrada = d->n_patrones++;
    memset(&d->patrones[entrada], 0, sizeof d->patrones[entrada]);
    d->patrones[entrada].objeto = obj;
    d->patrones[entrada].patron = p;
    d->patrones[entrada].contenido = datos;

    const PdfObj *recursos = pdf_dict_get(obj, "Resources");
    const PdfObj *hijos = recursos ? pdf_dict_get(recursos, "Pattern") : NULL;
    for (int i = 0; hijos && pdf_dict_en(hijos, i, NULL, NULL); i++) {
        const char *nombre = NULL;
        const PdfObj *valor = NULL;
        if (!pdf_dict_en(hijos, i, &nombre, &valor) || !nombre || !nombre[0] || !valor)
            continue;
        int hi = patron_indice_de(d, resolver_en(d, valor), profundidad + 1);
        if (hi >= 0) {
            // El color medio exacto ya integra los hijos: peso 0 para que
            // patron.c devuelva directamente el fondo exacto del patrón.
            patron_hijo(d->patrones[entrada].patron, nombre, d->patrones[hi].patron, 0.0);
        }
    }
    return entrada;
}

// Calcula (y memoriza) el color medio exacto de una celda de patrón
// renderizándola una sola vez en un lienzo pequeño; los hijos anidados se
// sustituyen por su propio color medio ya calculado (programación dinámica).
static Color patron_color_medio_exacto(DispositivoAnacleto *d, const PdfObj *obj,
                                       int profundidad) {
    int idx = patron_indice_de(d, obj, profundidad);
    if (idx < 0) return (Color){0, 0, 0, 0};
    if (d->patrones[idx].tiene_media) return d->patrones[idx].media;
    if (d->patrones[idx].calculando_media) return (Color){0, 0, 0, 0};
    d->patrones[idx].calculando_media = 1;

    Patron *p = d->patrones[idx].patron;
    size_t len = 0;
    const uint8_t *datos = patron_contenido_de(p, &len);
    const void *recursos = patron_recursos_de(p);
    Rect caja = patron_bbox_de(p);
    double bw = caja.x1 - caja.x0, bh = caja.y1 - caja.y0;
    double sx = fabs(patron_xstep_de(p)), sy = fabs(patron_ystep_de(p));
    if (sx > 1e-12 && bw > sx) bw = sx;
    if (sy > 1e-12 && bh > sy) bh = sy;

    Color media = {0, 0, 0, 0};
    if (datos && len > 0 && bw > 0 && bh > 0 && isfinite(bw) && isfinite(bh)) {
        // Primero asegurar el color medio de todos los hijos (bottom-up).
        size_t nh = patron_num_hijos(p);
        for (size_t i = 0; i < nh; i++) {
            const char *hn = NULL;
            const Patron *hp = patron_hijo_en(p, i, &hn, NULL);
            if (!hp) continue;
            for (int j = 0; j < d->n_patrones; j++) {
                if (d->patrones[j].patron == hp) {
                    (void)patron_color_medio_exacto(d, d->patrones[j].objeto, profundidad + 1);
                    break;
                }
            }
        }
        // Renderizar la celda una vez sobre 32×32 con solo_media = 1.
        const int L = 32;
        Lienzo *tmp = d->media_lienzo;
        Pintor *mp = d->media_pincel;
        d->media_lienzo = NULL;
        d->media_pincel = NULL;
        if (tmp == NULL) {
            tmp = lienzo_nuevo(L, L);
        } else {
            lienzo_limpiar_zona(tmp, (Rect){0, 0, (double)L, (double)L});
        }
        if (tmp) {
            Lienzo *dest_ant = d->destino;
            Punto orig_ant = d->origen;
            Rect sucio_ant = d->sucio;
            Pintor *pincel_ant = d->pincel;
            Lienzo *pl_ant = d->pincel_lienzo;
            int solo_ant = d->solo_media;
            int saltar_ant = d->saltar;
            size_t base_n = d->n_estado;
            int pintado = 0;

            dispositivo_guardar(&d->base);
            if (d->n_estado > base_n) {
                d->destino = tmp;
                d->origen = (Punto){0, 0};
                d->sucio = rect_vacio();
                d->pincel = mp;
                d->pincel_lienzo = mp ? tmp : NULL;
                d->solo_media = 1;
                d->saltar = 0;
                pintado = 1;

                Estado *e = estado_actual(d);
                e->ctm = (Matriz){(double)L / bw, 0, 0, (double)L / bh,
                                  -caja.x0 * (double)L / bw, -caja.y0 * (double)L / bh};
                e->clip = (Rect){0, 0, (double)L, (double)L};
                e->opacidad_relleno = 1.0;
                e->opacidad_trazo = 1.0;

                contenido_ejecutar_bytes(d->doc, datos, len, (PdfObj *)recursos,
                                         &d->base, d, NULL);

                while (d->n_estado > base_n) dispositivo_restaurar(&d->base);
            }
            if (pintado) {
                if (d->pincel_lienzo == tmp) mp = d->pincel;
                else if (d->pincel) pintor_libre(d->pincel);
            }
            d->destino = dest_ant;
            d->origen = orig_ant;
            d->sucio = sucio_ant;
            d->pincel = pincel_ant;
            d->pincel_lienzo = pl_ant;
            d->solo_media = solo_ant;
            d->saltar = saltar_ant;

            double sr = 0, sg = 0, sb = 0, sa = 0;
            const uint8_t *px = lienzo_datos_const(tmp);
            int paso = lienzo_paso(tmp);
            if (px && paso >= L * 4) {
                for (int y = 0; y < L; y++) {
                    const uint8_t *fila = px + (size_t)y * (size_t)paso;
                    for (int x = 0; x < L; x++) {
                        sr += fila[x * 4];
                        sg += fila[x * 4 + 1];
                        sb += fila[x * 4 + 2];
                        sa += fila[x * 4 + 3];
                    }
                }
                double inv = 1.0 / (255.0 * (double)L * (double)L);
                media = (Color){(float)(sr * inv), (float)(sg * inv),
                                (float)(sb * inv), (float)(sa * inv)};
            }
            if (d->media_lienzo == NULL) {
                d->media_lienzo = tmp;
                d->media_pincel = mp;
            } else {
                pintor_libre(mp);
                lienzo_libre(tmp);
            }
        } else {
            pintor_libre(mp);
        }
    }
    // Reindexar por si d->patrones creció durante la recursión.
    idx = patron_indice_de(d, obj, profundidad);
    if (idx >= 0) {
        d->patrones[idx].media = media;
        d->patrones[idx].tiene_media = 1;
        d->patrones[idx].calculando_media = 0;
        patron_fondo(d->patrones[idx].patron, media);
    }
    return media;
}

// Renderiza (una sola vez) la textura 64×64 de un patrón para el atajo
// subpíxel. No se construye durante el cálculo del color medio.
static void patron_asegurar_tex(DispositivoAnacleto *d, int idx, int sin_color) {
    if (idx < 0 || idx >= d->n_patrones || d->patrones[idx].tex) return;
    const PdfObj *obj_pat = d->patrones[idx].objeto;
    Patron *p = d->patrones[idx].patron;
    if (!p) return;
    size_t len = 0;
    const uint8_t *datos = patron_contenido_de(p, &len);
    const void *recursos = patron_recursos_de(p);
    Rect caja = patron_bbox_de(p);
    double bw = caja.x1 - caja.x0, bh = caja.y1 - caja.y0;
    double sx = fabs(patron_xstep_de(p)), sy = fabs(patron_ystep_de(p));
    if (sx > 1e-12 && bw > sx) bw = sx;
    if (sy > 1e-12 && bh > sy) bh = sy;
    if (!datos || len == 0 || !(bw > 0) || !(bh > 0) || !isfinite(bw) || !isfinite(bh))
        return;

    const int L = 64;
    Pintor *pincel_tmp = NULL;
    Lienzo *tmp = lienzo_tomar(d, L, L, &pincel_tmp);
    if (!tmp) {
        pintor_libre(pincel_tmp);
        return;
    }
    lienzo_limpiar_zona(tmp, (Rect){0, 0, (double)L, (double)L});

    Lienzo *dest_ant = d->destino;
    Punto orig_ant = d->origen;
    Rect sucio_ant = d->sucio;
    Pintor *pincel_ant = d->pincel;
    Lienzo *pl_ant = d->pincel_lienzo;
    int solo_ant = d->solo_media;
    int saltar_ant = d->saltar;
    int prev_sc = d->celda.sin_color;
    int prev_sca = d->celda.sin_color_activo;
    Color prev_cb = d->celda.color_base;
    size_t base_n = d->n_estado;
    int pintado = 0;

    dispositivo_guardar(&d->base);
    if (d->n_estado > base_n) {
        d->destino = tmp;
        d->origen = (Punto){0, 0};
        d->sucio = rect_vacio();
        d->pincel = pincel_tmp;
        d->pincel_lienzo = pincel_tmp ? tmp : NULL;
        d->solo_media = 1;
        d->saltar = 0;
        if (sin_color) {
            d->celda.sin_color = 1;
            d->celda.sin_color_activo = 1;
            d->celda.color_base = (Color){1.0f, 1.0f, 1.0f, 1.0f};
        } else {
            d->celda.sin_color = 0;
            d->celda.sin_color_activo = 0;
        }
        pintado = 1;

        Estado *e = estado_actual(d);
        e->ctm = (Matriz){(double)L / bw, 0, 0, (double)L / bh,
                          -caja.x0 * (double)L / bw, -caja.y0 * (double)L / bh};
        e->clip = (Rect){0, 0, (double)L, (double)L};
        e->opacidad_relleno = 1.0;
        e->opacidad_trazo = 1.0;
        if (sin_color) {
            e->relleno = (Color){1.0f, 1.0f, 1.0f, 1.0f};
            e->trazo = (Color){1.0f, 1.0f, 1.0f, 1.0f};
        }

        contenido_ejecutar_bytes(d->doc, datos, len, (PdfObj *)recursos,
                                 &d->base, d, NULL);

        while (d->n_estado > base_n) dispositivo_restaurar(&d->base);
    }
    if (pintado) {
        if (d->pincel_lienzo == tmp) pincel_tmp = d->pincel;
        else if (d->pincel) pintor_libre(d->pincel);
    }
    d->destino = dest_ant;
    d->origen = orig_ant;
    d->sucio = sucio_ant;
    d->pincel = pincel_ant;
    d->pincel_lienzo = pl_ant;
    d->solo_media = solo_ant;
    d->saltar = saltar_ant;
    d->celda.sin_color = prev_sc;
    d->celda.sin_color_activo = prev_sca;
    d->celda.color_base = prev_cb;

    uint8_t *tex = a_malloc((size_t)L * (size_t)L * 4u);
    if (tex) {
        const uint8_t *px = lienzo_datos_const(tmp);
        int paso = lienzo_paso(tmp);
        if (px && paso >= L * 4) {
            for (int y = 0; y < L; y++)
                memcpy(tex + (size_t)y * (size_t)L * 4u,
                       px + (size_t)y * (size_t)paso, (size_t)L * 4u);
            // Reindexar por si d->patrones creció durante la ejecución del patrón.
            idx = -1;
            for (int j = 0; j < d->n_patrones; j++) {
                if (d->patrones[j].objeto == obj_pat) {
                    idx = j;
                    break;
                }
            }
            if (idx >= 0 && !d->patrones[idx].tex) {
                d->patrones[idx].tex = tex;
                d->patrones[idx].tex_w = L;
                d->patrones[idx].tex_h = L;
                d->patrones[idx].tex_es_mascara = sin_color ? 1 : 0;
                tex = NULL;
            }
        }
        free(tex);
    }
    lienzo_devolver(d, tmp, (Rect){0, 0, (double)L, (double)L}, pincel_tmp);
}

static Patron *patron_de_objeto(DispositivoAnacleto *d, const PdfObj *obj, int profundidad) {
    int idx = patron_indice_de(d, obj, profundidad);
    if (idx < 0) return NULL;
    if (!d->patrones[idx].tiene_media)
        (void)patron_color_medio_exacto(d, obj, profundidad);
    return d->patrones[idx].patron;
}

// Pinta el contenido de una celda de patrón con su matriz (espacio del patrón
// al lienzo del destino) y su región visible.
static void celda_pintar(void *ctx, const Patron *hijo, Matriz m, Rect region) {
    CtxCelda *c = (CtxCelda *)ctx;
    DispositivoAnacleto *d = c->d;
    if (c->profundidad >= PATRON_PROFUNDIDAD) return;
    size_t n = 0;
    const uint8_t *datos = patron_contenido_de(hijo, &n);
    if (!datos || n == 0) return;
    const void *recursos = patron_recursos_de(hijo);
    size_t base_n = d->n_estado;
    dispositivo_guardar(&d->base);
    if (d->n_estado <= base_n) return;
    Estado *e = estado_actual(d);
    int prev_inc = c->sin_color_activo;
    Color prev_col = c->color_base;
    if (c->sin_color) {
        e->relleno = c->color_base;
        e->trazo = c->color_base;
        c->sin_color_activo = 1;
    } else {
        c->sin_color_activo = 0;
    }
    // El contenido de la celda se interpreta como si su matriz fuese la CTM:
    // m va del espacio del patrón al del lienzo y se deshace la traslación del
    // origen para volver al espacio de dispositivo.
    e->ctm = matriz_mul(m, traslacion(d->origen.x, d->origen.y));
    e->clip = rect_interseca(e->clip, rect_trasladar(region, d->origen.x, d->origen.y));
    c->profundidad++;
    double t0 = perfil_ahora();
    contenido_ejecutar_bytes(d->doc, datos, n, (PdfObj *)recursos, &d->base, d, NULL);
    PERFIL(PERFIL_PATRONES, perfil_ns_desde(t0));
    c->profundidad--;
    c->sin_color_activo = prev_inc;
    c->color_base = prev_col;
    // Un contenido desequilibrado no debe dejar estados colgando.
    while (d->n_estado > base_n) dispositivo_restaurar(&d->base);
}

// Rellena una región con un color uniforme (celda menor que un píxel).
static void celda_color(void *ctx, Color color, Rect region) {
    CtxCelda *c = (CtxCelda *)ctx;
    DispositivoAnacleto *d = c->d;
    Pintor *p = pincel_de(d);
    if (!p) return;
    pintor_matriz(p, matriz_identidad());
    pintor_clip_reiniciar(p);
    pintor_clip_rect(p, region);
    pintor_color_relleno(p, color);
    pintor_color_trazo(p, color);
    Ruta *r = ruta_nueva();
    if (!r) return;
    ruta_rect(r, region.x0, region.y0, region.x1 - region.x0, region.y1 - region.y0);
    pintor_rellenar(p, r, REGLA_NO_NULA);
    ruta_libre(r);
    marcar_sucio(d, rect_trasladar(region, d->origen.x, d->origen.y));
}

static int subcamino_es_rect_alineado(const Segmento *seg, size_t n, Matriz m,
                                      Rect *out) {
    if (!seg || (n != 4 && n != 5)) return 0;
    if (seg[0].tipo != SEG_MOVER || seg[1].tipo != SEG_LINEA ||
        seg[2].tipo != SEG_LINEA || seg[3].tipo != SEG_LINEA)
        return 0;
    if (n == 5) {
        if (seg[4].tipo == SEG_LINEA) {
            double esc0 = fmax(1.0, fmax(fabs(seg[0].p0.x), fabs(seg[0].p0.y)));
            if (fabs(seg[4].p0.x - seg[0].p0.x) > 1e-6 * esc0 ||
                fabs(seg[4].p0.y - seg[0].p0.y) > 1e-6 * esc0)
                return 0;
        } else if (seg[4].tipo != SEG_CERRAR) {
            return 0;
        }
    }
    Punto p[4];
    for (int i = 0; i < 4; i++) {
        p[i] = matriz_aplica(m, seg[i].p0);
        if (!isfinite(p[i].x) || !isfinite(p[i].y)) return 0;
    }
    double minx = p[0].x, maxx = p[0].x, miny = p[0].y, maxy = p[0].y;
    for (int i = 0; i < 4; i++) {
        Punto a = p[i], b = p[(i + 1) & 3];
        double esc = fmax(1.0, fmax(fabs(a.x) + fabs(b.x), fabs(a.y) + fabs(b.y)));
        if (fabs(a.x - b.x) > 1e-6 * esc && fabs(a.y - b.y) > 1e-6 * esc) return 0;
        if (a.x < minx) minx = a.x;
        if (a.x > maxx) maxx = a.x;
        if (a.y < miny) miny = a.y;
        if (a.y > maxy) maxy = a.y;
    }
    if (!(maxx > minx && maxy > miny)) return 0;
    double area2 = (p[1].x - p[0].x) * (p[2].y - p[0].y) -
                   (p[1].y - p[0].y) * (p[2].x - p[0].x) +
                   (p[2].x - p[0].x) * (p[3].y - p[0].y) -
                   (p[2].y - p[0].y) * (p[3].x - p[0].x);
    double rect2 = 2.0 * (maxx - minx) * (maxy - miny);
    if (!(fabs(area2) >= rect2 * (1.0 - 1e-4))) return 0;
    if (out) *out = (Rect){minx, miny, maxx, maxy};
    return 1;
}

static int camino_es_rect_alineado(const RutaContenido *r, Matriz m) {
    return r && subcamino_es_rect_alineado(r->seg, r->n, m, NULL);
}

static int clip_todo_rect_alineado(const Clip *clip, Matriz m) {
    if (!clip || !clip->recortes) return 1;
    for (size_t i = 0; i < clip->n; i++) {
        const RutaContenido *cr = clip->recortes[i].ruta;
        if (cr && (!rect_finito(cr->caja) || !camino_es_rect_alineado(cr, m))) return 0;
    }
    return 1;
}

static int clip_anteriores_rect_alineado(const Clip *clip, Matriz m) {
    if (!clip || !clip->recortes || clip->n <= 1) return 1;
    for (size_t i = 0; i + 1 < clip->n; i++) {
        const RutaContenido *cr = clip->recortes[i].ruta;
        if (cr && (!rect_finito(cr->caja) || !camino_es_rect_alineado(cr, m))) return 0;
    }
    return 1;
}

static int camino_es_rect_con_agujero(const RutaContenido *r, Matriz m, int regla,
                                      Rect *out_ext, Rect *out_hueco,
                                      int *out_hay_hueco) {
    if (!r || !r->seg) return 0;
    if (subcamino_es_rect_alineado(r->seg, r->n, m, out_ext)) {
        *out_hueco = rect_vacio();
        *out_hay_hueco = 0;
        return 1;
    }
    if (regla != REGLA_PAR || r->n < 8 || r->n > 10) return 0;
    size_t s1 = 0;
    for (size_t i = 1; i < r->n; i++) {
        if (r->seg[i].tipo == SEG_MOVER) {
            s1 = i;
            break;
        }
    }
    if (s1 != 4 && s1 != 5) return 0;
    Rect r1, r2;
    if (!subcamino_es_rect_alineado(r->seg, s1, m, &r1)) return 0;
    if (!subcamino_es_rect_alineado(r->seg + s1, r->n - s1, m, &r2)) return 0;
    if (r2.x0 >= r1.x0 - 1e-6 && r2.y0 >= r1.y0 - 1e-6 &&
        r2.x1 <= r1.x1 + 1e-6 && r2.y1 <= r1.y1 + 1e-6) {
        *out_ext = r1;
        *out_hueco = r2;
        *out_hay_hueco = 1;
        return 1;
    }
    if (r1.x0 >= r2.x0 - 1e-6 && r1.y0 >= r2.y0 - 1e-6 &&
        r1.x1 <= r2.x1 + 1e-6 && r1.y1 <= r2.y1 + 1e-6) {
        *out_ext = r2;
        *out_hueco = r1;
        *out_hay_hueco = 1;
        return 1;
    }
    return 0;
}

typedef struct {
    uint8_t *dst;
    int paso;
    int ix0, iy0, ix1, iy1;
    int filas_banda;
    uint32_t rgba;
} RectBandaTarea;

static void rellenar_rect_banda(void *ctx, int i, int n) {
    (void)n;
    const RectBandaTarea *t = (const RectBandaTarea *)ctx;
    int y0 = t->iy0 + i * t->filas_banda;
    int y1 = y0 + t->filas_banda;
    if (y1 > t->iy1) y1 = t->iy1;
    int cnt = t->ix1 - t->ix0;
    if (y0 >= y1 || cnt <= 0) return;
    uint64_t par = (uint64_t)t->rgba | ((uint64_t)t->rgba << 32);
    for (int y = y0; y < y1; y++) {
        uint8_t *row = t->dst + (size_t)y * (size_t)t->paso + (size_t)t->ix0 * 4u;
        int x = 0;
        for (; x + 4 <= cnt; x += 4) {
            memcpy(row + (size_t)x * 4u, &par, 8);
            memcpy(row + (size_t)(x + 2) * 4u, &par, 8);
        }
        for (; x < cnt; x++) memcpy(row + (size_t)x * 4u, &t->rgba, 4);
    }
}

static inline void mezclar_px_opaco_cov(uint8_t *px, uint32_t rgba, double cov) {
    if (!(cov > 0.0)) return;
    if (cov >= 0.999999) {
        memcpy(px, &rgba, 4);
        return;
    }
    float a = (float)cov;
    float ic = 1.0f - a;
    float sr = (float)(rgba & 255u);
    float sg = (float)((rgba >> 8) & 255u);
    float sb = (float)((rgba >> 16) & 255u);
    float ro = a * sr + ic * (float)px[0] + 0.5f;
    float go = a * sg + ic * (float)px[1] + 0.5f;
    float bo = a * sb + ic * (float)px[2] + 0.5f;
    float ao = a * 255.0f + ic * (float)px[3] + 0.5f;
    px[0] = (uint8_t)(ro > 255.0f ? 255.0f : ro);
    px[1] = (uint8_t)(go > 255.0f ? 255.0f : go);
    px[2] = (uint8_t)(bo > 255.0f ? 255.0f : bo);
    px[3] = (uint8_t)(ao > 255.0f ? 255.0f : ao);
}

static int rellenar_rect_alineado_u8(DispositivoAnacleto *d, Estado *e,
                                     const RutaContenido *r, Color c, Rect area,
                                     const Clip *clip) {
    if (!d->destino || lienzo_formato(d->destino) != LIENZO_U8 ||
        d->hay_recorte_forma || c.a < 0.999f ||
        !clip_todo_rect_alineado(clip, e->ctm) ||
        !camino_es_rect_alineado(r, e->ctm))
        return 0;
    // r->caja está en espacio de página: si la forma está girada y sin_rotar
    // deshace el giro en e->ctm, caja_transformada(r->caja, e->ctm) queda
    // inflada. Recalcular la caja exacta con los vértices reales del camino.
    if (r->n > 0) {
        Rect rbox = rect_vacio();
        for (size_t i = 0; i < r->n; i++) {
            Punto q = matriz_aplica(e->ctm, r->seg[i].p0);
            rbox = rect_union(rbox, (Rect){q.x, q.y, q.x, q.y});
        }
        area = rect_interseca(area, rbox);
    }
    Rect local = rect_interseca(rect_trasladar(area, -d->origen.x, -d->origen.y),
                                rect_lienzo(d->destino));
    if (rect_vacio_p(local) || !(local.x1 > local.x0 && local.y1 > local.y0)) return 1;
    int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
    int px0 = (int)floor(local.x0), px1 = (int)ceil(local.x1);
    int py0 = (int)floor(local.y0), py1 = (int)ceil(local.y1);
    if (px0 < 0) px0 = 0;
    if (py0 < 0) py0 = 0;
    if (px1 > lw) px1 = lw;
    if (py1 > lh) py1 = lh;
    if (px0 >= px1 || py0 >= py1) return 1;
    int ix0 = (int)ceil(local.x0), ix1 = (int)floor(local.x1);
    int iy0 = (int)ceil(local.y0), iy1 = (int)floor(local.y1);
    if (ix0 < px0) ix0 = px0;
    if (ix1 > px1) ix1 = px1;
    if (iy0 < py0) iy0 = py0;
    if (iy1 > py1) iy1 = py1;

    uint32_t rgba = color_a_rgba8(c);
    uint8_t *base = lienzo_datos(d->destino);
    int paso = lienzo_paso(d->destino);
    marcar_sucio(d, area);

    if (ix0 >= ix1 || iy0 >= iy1) {
        for (int y = py0; y < py1; y++) {
            double dy = fmin(local.y1, (double)(y + 1)) - fmax(local.y0, (double)y);
            if (!(dy > 0.0)) continue;
            uint8_t *row = base + (size_t)y * (size_t)paso;
            for (int x = px0; x < px1; x++) {
                double dx = fmin(local.x1, (double)(x + 1)) - fmax(local.x0, (double)x);
                if (dx > 0.0) mezclar_px_opaco_cov(row + (size_t)x * 4u, rgba, dx * dy);
            }
        }
        return 1;
    }

    RectBandaTarea tb = {base, paso, ix0, iy0, ix1, iy1, iy1 - iy0, rgba};
    int ih = iy1 - iy0;
    if (d->pool && pool_nucleos(d->pool) >= 2 && ih >= 256 &&
        (int64_t)(ix1 - ix0) * ih >= 262144) {
        tb.filas_banda = 64;
        int n_bandas = (ih + 63) / 64;
        pool_paralelo(d->pool, rellenar_rect_banda, &tb, n_bandas);
    } else {
        rellenar_rect_banda(&tb, 0, 1);
    }

    // Franjas de borde subpíxel (cada esquina se mezcla una sola vez).
    if (py0 < iy0) {
        double dy = fmin(local.y1, (double)(py0 + 1)) - fmax(local.y0, (double)py0);
        uint8_t *row = base + (size_t)py0 * (size_t)paso;
        for (int x = px0; x < px1; x++) {
            double dx = fmin(local.x1, (double)(x + 1)) - fmax(local.x0, (double)x);
            mezclar_px_opaco_cov(row + (size_t)x * 4u, rgba, dx * dy);
        }
    }
    if (iy1 < py1) {
        double dy = fmin(local.y1, (double)(iy1 + 1)) - fmax(local.y0, (double)iy1);
        uint8_t *row = base + (size_t)iy1 * (size_t)paso;
        for (int x = px0; x < px1; x++) {
            double dx = fmin(local.x1, (double)(x + 1)) - fmax(local.x0, (double)x);
            mezclar_px_opaco_cov(row + (size_t)x * 4u, rgba, dx * dy);
        }
    }
    if (px0 < ix0) {
        double dx = fmin(local.x1, (double)(px0 + 1)) - fmax(local.x0, (double)px0);
        for (int y = iy0; y < iy1; y++) {
            uint8_t *row = base + (size_t)y * (size_t)paso;
            mezclar_px_opaco_cov(row + (size_t)px0 * 4u, rgba, dx);
        }
    }
    if (ix1 < px1) {
        double dx = fmin(local.x1, (double)(ix1 + 1)) - fmax(local.x0, (double)ix1);
        for (int y = iy0; y < iy1; y++) {
            uint8_t *row = base + (size_t)y * (size_t)paso;
            mezclar_px_opaco_cov(row + (size_t)ix1 * 4u, rgba, dx);
        }
    }
    return 1;
}

static int camino_cuad_convexo(const RutaContenido *r, Matriz m, double a[4],
                               double b[4], double c[4]) {
    if (!r || (r->n != 4 && r->n != 5)) return 0;
    if (r->seg[0].tipo != SEG_MOVER || r->seg[1].tipo != SEG_LINEA ||
        r->seg[2].tipo != SEG_LINEA || r->seg[3].tipo != SEG_LINEA)
        return 0;
    if (r->n == 5) {
        if (r->seg[4].tipo == SEG_LINEA) {
            double esc0 = fmax(1.0, fmax(fabs(r->seg[0].p0.x), fabs(r->seg[0].p0.y)));
            if (fabs(r->seg[4].p0.x - r->seg[0].p0.x) > 1e-6 * esc0 ||
                fabs(r->seg[4].p0.y - r->seg[0].p0.y) > 1e-6 * esc0)
                return 0;
        } else if (r->seg[4].tipo != SEG_CERRAR) {
            return 0;
        }
    }
    Punto p[4];
    for (int i = 0; i < 4; i++) {
        p[i] = matriz_aplica(m, r->seg[i].p0);
        if (!isfinite(p[i].x) || !isfinite(p[i].y)) return 0;
    }
    int pos = 0, neg = 0;
    for (int i = 0; i < 4; i++) {
        Punto u = p[i], v = p[(i + 1) & 3], w = p[(i + 2) & 3];
        double ex = v.x - u.x, ey = v.y - u.y;
        double cruz = ex * (w.y - u.y) - ey * (w.x - u.x);
        if (cruz > 0) pos++;
        else if (cruz < 0) neg++;
    }
    if ((pos > 0 && neg > 0) || (pos == 0 && neg == 0)) return 0;
    double signo = pos > 0 ? 1.0 : -1.0;
    for (int i = 0; i < 4; i++) {
        Punto u = p[i], v = p[(i + 1) & 3];
        double ex = v.x - u.x, ey = v.y - u.y;
        double len = hypot(ex, ey);
        if (!(len > 0.0)) return 0;
        // Normal interior unitaria: a*x + b*y + c >= 0 dentro del cuadrilátero.
        a[i] = (-ey * signo) / len;
        b[i] = (ex * signo) / len;
        c[i] = -(a[i] * u.x + b[i] * u.y);
    }
    return 1;
}

static int cuad_rango_fila(const double qa[4], const double qb[4], const double qc[4],
                           double py, int w, double x_base, int *ix0, int *ix1) {
    double xmin = x_base;
    double xmax = x_base + (double)(w - 1);
    for (int k = 0; k < 4; k++) {
        double a = qa[k];
        double rhs = -0.5 - (qb[k] * py + qc[k]);
        if (a > 1e-12) {
            double v = rhs / a;
            if (v > xmin) xmin = v;
        } else if (a < -1e-12) {
            double v = rhs / a;
            if (v < xmax) xmax = v;
        } else if (rhs > 0.0) {
            return 0;
        }
        if (xmin > xmax) return 0;
    }
    int c0 = (int)ceil(xmin - x_base);
    int c1 = (int)floor(xmax - x_base);
    if (c0 < 0) c0 = 0;
    if (c1 >= w) c1 = w - 1;
    if (c0 > c1) return 0;
    *ix0 = c0;
    *ix1 = c1;
    return 1;
}

static int cuad_contiene_rect(const double qa[4], const double qb[4],
                              const double qc[4], Rect r) {
    if (!(r.x1 - r.x0 >= 1.0 && r.y1 - r.y0 >= 1.0)) return 0;
    const Punto esq[4] = {
        {r.x0 + 0.5, r.y0 + 0.5},
        {r.x1 - 0.5, r.y0 + 0.5},
        {r.x0 + 0.5, r.y1 - 0.5},
        {r.x1 - 0.5, r.y1 - 0.5},
    };
    for (int i = 0; i < 4; i++) {
        for (int k = 0; k < 4; k++) {
            if (qa[k] * esq[i].x + qb[k] * esq[i].y + qc[k] < 0.5) return 0;
        }
    }
    return 1;
}

static int patron_pintar_tex_buf(DispositivoAnacleto *d, const Patron *p,
                                 const uint8_t *tex, int tw, int th,
                                 Matriz m_pat, const RutaContenido *r, int regla,
                                 Matriz ctm, Rect area, double opacidad,
                                 int tintar, Color color_tint) {
    if (!p || !tex || tw <= 0 || th <= 0 || !d->destino) return 0;
    if (lienzo_formato(d->destino) != LIENZO_U8) return 0;
    Rect caja = patron_bbox_de(p);
    double sx = fabs(patron_xstep_de(p)), sy = fabs(patron_ystep_de(p));
    double bw = caja.x1 - caja.x0, bh = caja.y1 - caja.y0;
    if (!(sx > 1e-12) || !(sy > 1e-12) || !(bw > 0) || !(bh > 0)) return 0;
    if (bw > sx) bw = sx;
    if (bh > sy) bh = sy;
    Matriz inv;
    if (!matriz_inversa_d(m_pat, &inv)) return 0;
    Rect dst_area = rect_pixeles(rect_interseca(rect_trasladar(area, -d->origen.x, -d->origen.y),
                                                rect_lienzo(d->destino)));
    if (rect_vacio_p(dst_area)) return 1;
    int x0 = (int)dst_area.x0, y0 = (int)dst_area.y0;
    int w = pixeles_de(dst_area.x1 - dst_area.x0);
    int h = pixeles_de(dst_area.y1 - dst_area.y0);
    if (w <= 0 || h <= 0) return 1;

    uint8_t *alfa_m = NULL;
    int es_rect = camino_es_rect_alineado(r, ctm);
    double qa[4] = {0}, qb[4] = {0}, qc[4] = {0};
    int es_cuad = !es_rect && camino_cuad_convexo(r, ctm, qa, qb, qc);
    if (es_cuad && cuad_contiene_rect(qa, qb, qc, rect_trasladar(dst_area, d->origen.x, d->origen.y))) {
        es_cuad = 0;
        es_rect = 1;
    }
    if (!es_rect && !es_cuad) {
        if ((int64_t)w * h > 4194304) return 0;
        Lienzo *ml = lienzo_nuevo(w, h);
        Pintor *mp = ml ? pintor_nuevo(ml) : NULL;
        alfa_m = a_malloc((size_t)w * (size_t)h);
        if (!ml || !mp || !alfa_m) {
            free(alfa_m);
            pintor_libre(mp);
            lienzo_libre(ml);
            return 0;
        }
        Punto orig_tmp = {d->origen.x + (double)x0, d->origen.y + (double)y0};
        pintor_matriz(mp, matriz_mul(ctm, traslacion(-orig_tmp.x, -orig_tmp.y)));
        Ruta *rr = ruta_raster_de(r);
        if (rr) {
            pintor_clip_ruta(mp, rr, regla ? REGLA_PAR_IMPAR : REGLA_NO_NULA);
            ruta_libre(rr);
        }
        pintor_matriz(mp, matriz_identidad());
        pintor_color_relleno(mp, (Color){1, 1, 1, 1});
        Ruta *cuadro = ruta_nueva();
        if (cuadro) {
            ruta_rect(cuadro, 0, 0, (double)w, (double)h);
            pintor_rellenar(mp, cuadro, REGLA_NO_NULA);
            ruta_libre(cuadro);
        }
        const uint8_t *md = lienzo_datos_const(ml);
        int mpaso = lienzo_paso(ml);
        for (int yy = 0; yy < h; yy++) {
            const uint8_t *fila = md + (size_t)yy * (size_t)mpaso;
            uint8_t *dst = alfa_m + (size_t)yy * (size_t)w;
            for (int xx = 0; xx < w; xx++) dst[xx] = fila[xx * 4 + 3];
        }
        pintor_libre(mp);
        lienzo_libre(ml);
    }

    uint8_t *dest = lienzo_datos(d->destino);
    int dpaso = lienzo_paso(d->destino);
    double inv_sx = 1.0 / sx, inv_sy = 1.0 / sy;
    double esc_x = (double)tw / bw, esc_y = (double)th / bh;
    double eff_op = tintar ? opacidad * (double)(color_tint.a < 0.0f ? 0.0f : (color_tint.a > 1.0f ? 1.0f : color_tint.a)) : opacidad;
    int op_u8 = (int)((float)eff_op * 255.0f + 0.5f);
    if (op_u8 < 0) op_u8 = 0;
    if (op_u8 > 255) op_u8 = 255;
    unsigned tr_u8 = (unsigned)(fmin(1.0, fmax(0.0, color_tint.r)) * 255.0 + 0.5);
    unsigned tg_u8 = (unsigned)(fmin(1.0, fmax(0.0, color_tint.g)) * 255.0 + 0.5);
    unsigned tb_u8 = (unsigned)(fmin(1.0, fmax(0.0, color_tint.b)) * 255.0 + 0.5);
    int full_x = fabs(bw - sx) <= 1e-9 * sx;
    int full_y = fabs(bh - sy) <= 1e-9 * sy;
    double dux_step = inv.a, duy_step = inv.b;
    int paso_chico = fabs(dux_step) < sx && fabs(duy_step) < sy;
    unsigned op_u8u = (unsigned)op_u8;
    int wrap64 = !tintar && !es_cuad && !alfa_m && tw == 64 && th == 64 &&
                 full_x && full_y &&
                 fabs(dux_step * esc_x) < 32768.0 && fabs(duy_step * esc_y) < 32768.0;
    for (int fy = 0; fy < h; fy++) {
        double py_dev = d->origen.y + (double)(y0 + fy) + 0.5;
        double px_dev0 = d->origen.x + (double)x0 + 0.5;
        int fx0 = 0, fx1 = w - 1;
        double d_ed[4] = {0};
        if (es_cuad) {
            if (!cuad_rango_fila(qa, qb, qc, py_dev, w, px_dev0, &fx0, &fx1)) continue;
            double px_start = px_dev0 + (double)fx0;
            for (int k = 0; k < 4; k++) d_ed[k] = qa[k] * px_start + qb[k] * py_dev + qc[k];
        }
        Punto u0 = matriz_aplica(inv, (Punto){(double)(x0 + fx0) + 0.5, (double)(y0 + fy) + 0.5});
        uint8_t *df = dest + (size_t)(y0 + fy) * (size_t)dpaso + (size_t)(x0 + fx0) * 4u;
        const uint8_t *mf = alfa_m ? alfa_m + (size_t)fy * (size_t)w : NULL;
        if (wrap64) {
            double u_f = (u0.x - caja.x0) * esc_x - 0.5;
            double v_f = (u0.y - caja.y0) * esc_y - 0.5;
            u_f -= floor(u_f * (1.0 / 64.0)) * 64.0;
            v_f -= floor(v_f * (1.0 / 64.0)) * 64.0;
            if (u_f < 0.0) u_f += 64.0;
            if (v_f < 0.0) v_f += 64.0;
            if (u_f >= 64.0) u_f -= 64.0;
            if (v_f >= 64.0) v_f -= 64.0;
            uint32_t u = (uint32_t)(u_f * 65536.0);
            uint32_t v = (uint32_t)(v_f * 65536.0);
            uint32_t du = (uint32_t)(int32_t)llround(dux_step * esc_x * 65536.0);
            uint32_t dv = (uint32_t)(int32_t)llround(duy_step * esc_y * 65536.0);
            for (int fx = fx0; fx <= fx1; fx++, df += 4) {
                uint32_t um = u & 0x3FFFFFu, vm = v & 0x3FFFFFu;
                unsigned ix0 = um >> 16, fxf = (um >> 8) & 255u;
                unsigned iy0 = vm >> 16, fyf = (vm >> 8) & 255u;
                unsigned ix1 = (ix0 + 1u) & 63u, iy1 = (iy0 + 1u) & 63u;
                u += du;
                v += dv;
                int ma = 255;
                if (mf) {
                    ma = mf[fx];
                    if (ma == 0) continue;
                }
                const uint8_t *p00 = tex + ((size_t)iy0 * 64u + (size_t)ix0) * 4u;
                const uint8_t *p10 = tex + ((size_t)iy0 * 64u + (size_t)ix1) * 4u;
                const uint8_t *p01 = tex + ((size_t)iy1 * 64u + (size_t)ix0) * 4u;
                const uint8_t *p11 = tex + ((size_t)iy1 * 64u + (size_t)ix1) * 4u;
                unsigned w00 = (256u - fxf) * (256u - fyf);
                unsigned w10 = fxf * (256u - fyf);
                unsigned w01 = (256u - fxf) * fyf;
                unsigned w11 = fxf * fyf;
                uint8_t sp[4];
                for (int c = 0; c < 4; c++)
                    sp[c] = (uint8_t)((p00[c] * w00 + p10[c] * w10 + p01[c] * w01 +
                                       p11[c] * w11 + 32768u) >> 16);
                unsigned sa = sp[3];
                if (sa == 0) continue;
                if (op_u8u == 255u && sp[3] == 255) {
                    df[0] = sp[0]; df[1] = sp[1]; df[2] = sp[2]; df[3] = 255;
                    continue;
                }
                unsigned tq = (unsigned)ma * op_u8u + 128u;
                unsigned k_q = (tq + (tq >> 8)) >> 8;
                unsigned tc = sa * k_q + 128u;
                unsigned cov = (tc + (tc >> 8)) >> 8;
                if (cov >= 255) {
                    df[0] = sp[0]; df[1] = sp[1]; df[2] = sp[2]; df[3] = 255;
                } else if (cov > 0) {
                    unsigned ia = 255u - cov;
                    unsigned tr = sp[0] * k_q + df[0] * ia + 128u;
                    unsigned tg = sp[1] * k_q + df[1] * ia + 128u;
                    unsigned tb = sp[2] * k_q + df[2] * ia + 128u;
                    unsigned ta = 255u * cov + df[3] * ia + 128u;
                    unsigned r_v = (tr + (tr >> 8)) >> 8;
                    unsigned g_v = (tg + (tg >> 8)) >> 8;
                    unsigned b_v = (tb + (tb >> 8)) >> 8;
                    unsigned a_v = (ta + (ta >> 8)) >> 8;
                    df[0] = r_v > 255 ? 255 : (uint8_t)r_v;
                    df[1] = g_v > 255 ? 255 : (uint8_t)g_v;
                    df[2] = b_v > 255 ? 255 : (uint8_t)b_v;
                    df[3] = a_v > 255 ? 255 : (uint8_t)a_v;
                }
            }
            continue;
        }
        double ux = u0.x - caja.x0, uy = u0.y - caja.y0;
        double tx_w = ux - floor(ux * inv_sx) * sx;
        double ty_w = uy - floor(uy * inv_sy) * sy;
        for (int fx = fx0; fx <= fx1; fx++, ux += dux_step, uy += duy_step, df += 4) {
            double tx, ty;
            if (paso_chico) {
                tx = tx_w; ty = ty_w;
                tx_w += dux_step;
                if (tx_w >= sx) tx_w -= sx;
                else if (tx_w < 0.0) tx_w += sx;
                ty_w += duy_step;
                if (ty_w >= sy) ty_w -= sy;
                else if (ty_w < 0.0) ty_w += sy;
            } else {
                tx = ux - floor(ux * inv_sx) * sx;
                ty = uy - floor(uy * inv_sy) * sy;
            }
            int ma = 255;
            if (es_cuad) {
                double mmin = d_ed[0];
                if (d_ed[1] < mmin) mmin = d_ed[1];
                if (d_ed[2] < mmin) mmin = d_ed[2];
                if (d_ed[3] < mmin) mmin = d_ed[3];
                d_ed[0] += qa[0]; d_ed[1] += qa[1]; d_ed[2] += qa[2]; d_ed[3] += qa[3];
                if (mmin <= -0.5) continue;
                if (mmin < 0.5) ma = (int)((mmin + 0.5) * 255.0 + 0.5);
            } else if (mf) {
                ma = mf[fx];
                if (ma == 0) continue;
            }
            if (tx >= bw || ty >= bh) continue;
            double sx_p = tx * esc_x - 0.5;
            double sy_p = ty * esc_y - 0.5;
            int ix0 = sx_p < 0.0 ? -1 : (int)sx_p;
            int iy0 = sy_p < 0.0 ? -1 : (int)sy_p;
            int fxf = (int)((sx_p - (double)ix0) * 256.0 + 0.5);
            int fyf = (int)((sy_p - (double)iy0) * 256.0 + 0.5);
            int ix1 = ix0 + 1, iy1 = iy0 + 1;
            if (full_x) {
                if (ix0 < 0) ix0 += tw; else if (ix0 >= tw) ix0 -= tw;
                if (ix1 < 0) ix1 += tw; else if (ix1 >= tw) ix1 -= tw;
            } else {
                if (ix0 < 0) ix0 = 0; else if (ix0 >= tw) ix0 = tw - 1;
                if (ix1 < 0) ix1 = 0; else if (ix1 >= tw) ix1 = tw - 1;
            }
            if (full_y) {
                if (iy0 < 0) iy0 += th; else if (iy0 >= th) iy0 -= th;
                if (iy1 < 0) iy1 += th; else if (iy1 >= th) iy1 -= th;
            } else {
                if (iy0 < 0) iy0 = 0; else if (iy0 >= th) iy0 = th - 1;
                if (iy1 < 0) iy1 = 0; else if (iy1 >= th) iy1 = th - 1;
            }
            const uint8_t *p00 = tex + ((size_t)iy0 * (size_t)tw + (size_t)ix0) * 4u;
            const uint8_t *p10 = tex + ((size_t)iy0 * (size_t)tw + (size_t)ix1) * 4u;
            const uint8_t *p01 = tex + ((size_t)iy1 * (size_t)tw + (size_t)ix0) * 4u;
            const uint8_t *p11 = tex + ((size_t)iy1 * (size_t)tw + (size_t)ix1) * 4u;
            int w00 = (256 - fxf) * (256 - fyf);
            int w10 = fxf * (256 - fyf);
            int w01 = (256 - fxf) * fyf;
            int w11 = fxf * fyf;
            uint8_t sp[4];
            if (tintar) {
                unsigned sa_v = (unsigned)((p00[3] * w00 + p10[3] * w10 + p01[3] * w01 + p11[3] * w11 + 32768) >> 16);
                if (sa_v == 0) continue;
                unsigned sr_t = tr_u8 * sa_v + 128u;
                unsigned sg_t = tg_u8 * sa_v + 128u;
                unsigned sb_t = tb_u8 * sa_v + 128u;
                sp[0] = (uint8_t)((sr_t + (sr_t >> 8)) >> 8);
                sp[1] = (uint8_t)((sg_t + (sg_t >> 8)) >> 8);
                sp[2] = (uint8_t)((sb_t + (sb_t >> 8)) >> 8);
                sp[3] = (uint8_t)sa_v;
            } else {
                for (int c = 0; c < 4; c++)
                    sp[c] = (uint8_t)((p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11 + 32768) >> 16);
            }
            unsigned sa = sp[3];
            if (sa == 0) continue;
            if (ma == 255 && op_u8 == 255 && sa == 255) {
                df[0] = sp[0]; df[1] = sp[1]; df[2] = sp[2]; df[3] = 255;
                continue;
            }
            unsigned tq = (unsigned)(ma * op_u8) + 128u;
            unsigned k_q = (tq + (tq >> 8)) >> 8;
            unsigned tc = sa * k_q + 128u;
            unsigned cov = (tc + (tc >> 8)) >> 8;
            if (cov >= 255) {
                df[0] = sp[0]; df[1] = sp[1]; df[2] = sp[2]; df[3] = 255;
            } else if (cov > 0) {
                unsigned ia = 255u - cov;
                unsigned tr = sp[0] * k_q + df[0] * ia + 128u;
                unsigned tg = sp[1] * k_q + df[1] * ia + 128u;
                unsigned tb = sp[2] * k_q + df[2] * ia + 128u;
                unsigned ta = 255u * cov + df[3] * ia + 128u;
                unsigned r_v = (tr + (tr >> 8)) >> 8;
                unsigned g_v = (tg + (tg >> 8)) >> 8;
                unsigned b_v = (tb + (tb >> 8)) >> 8;
                unsigned a_v = (ta + (ta >> 8)) >> 8;
                df[0] = r_v > 255 ? 255 : (uint8_t)r_v;
                df[1] = g_v > 255 ? 255 : (uint8_t)g_v;
                df[2] = b_v > 255 ? 255 : (uint8_t)b_v;
                df[3] = a_v > 255 ? 255 : (uint8_t)a_v;
            }
        }
    }
    free(alfa_m);
    marcar_sucio(d, area);
    return 1;
}

static int patron_pintar_tex(DispositivoAnacleto *d, const PatronConstruido *pc,
                             Matriz m_pat, const RutaContenido *r, int regla,
                             Matriz ctm, Rect area, double opacidad,
                             int tintar, Color color_tint) {
    if (!pc || !pc->patron || !pc->tex || pc->tex_w <= 0 || pc->tex_h <= 0) return 0;
    return patron_pintar_tex_buf(d, pc->patron, pc->tex, pc->tex_w, pc->tex_h,
                                 m_pat, r, regla, ctm, area, opacidad,
                                 tintar, color_tint);
}

static void pat_cell_cache_limpiar(DispositivoAnacleto *d) {
    if (!d) return;
    for (int i = 0; i < d->n_pat_cell_cache; i++) {
        free(d->pat_cell_cache[i].datos);
        d->pat_cell_cache[i].datos = NULL;
    }
    d->n_pat_cell_cache = 0;
    d->pat_cell_bytes = 0;
}

static void pat_cell_cache_soltar_vieja(DispositivoAnacleto *d) {
    if (!d || d->n_pat_cell_cache <= 0) return;
    int vieja = 0;
    for (int i = 1; i < d->n_pat_cell_cache; i++)
        if (d->pat_cell_cache[i].orden < d->pat_cell_cache[vieja].orden) vieja = i;
    d->pat_cell_bytes -= d->pat_cell_cache[vieja].bytes;
    free(d->pat_cell_cache[vieja].datos);
    d->pat_cell_cache[vieja] = d->pat_cell_cache[--d->n_pat_cell_cache];
}

static void grupo_inicio(void *base, const Grupo *grupo);
static void grupo_fin(void *base);

static const PatCellEntry *pat_cell_cache_obtener(DispositivoAnacleto *d,
                                                  const PdfObj *obj,
                                                  const Patron *p,
                                                  Matriz m_pat,
                                                  int sin_color,
                                                  Color color_base,
                                                  int tw, int th,
                                                  int solo_buscar) {
    if (!d || !obj || !p || tw < 4 || th < 4 ||
        tw > PAT_CELL_MAX_LADO || th > PAT_CELL_MAX_LADO)
        return NULL;
    size_t bytes = (size_t)tw * (size_t)th * 4u;
    if (bytes > PAT_CELL_MAX_BYTES) return NULL;
    if (!isfinite(m_pat.a) || !isfinite(m_pat.b) ||
        !isfinite(m_pat.c) || !isfinite(m_pat.d) ||
        fabs(m_pat.a) > 1e6 || fabs(m_pat.b) > 1e6 ||
        fabs(m_pat.c) > 1e6 || fabs(m_pat.d) > 1e6)
        return NULL;
    Rect caja = patron_bbox_de(p);
    double sx = fabs(patron_xstep_de(p)), sy = fabs(patron_ystep_de(p));
    if (!rect_finito(caja) || !isfinite(sx) || !isfinite(sy) ||
        fabs(sx) > 1e12 || fabs(sy) > 1e12 ||
        fabs(caja.x0) > 1e12 || fabs(caja.y0) > 1e12 ||
        fabs(caja.x1) > 1e12 || fabs(caja.y1) > 1e12)
        return NULL;
    double bw = caja.x1 - caja.x0, bh = caja.y1 - caja.y0;
    if (sx > 1e-12 && bw > sx) bw = sx;
    if (sy > 1e-12 && bh > sy) bh = sy;
    if (!(bw > 0.0) || !(bh > 0.0)) return NULL;

    int32_t ma = (int32_t)llround(m_pat.a * 256.0);
    int32_t mb = (int32_t)llround(m_pat.b * 256.0);
    int32_t mc = (int32_t)llround(m_pat.c * 256.0);
    int32_t md = (int32_t)llround(m_pat.d * 256.0);
    int64_t xstep_q = (int64_t)llround(sx * 1024.0);
    int64_t ystep_q = (int64_t)llround(sy * 1024.0);
    int64_t bx0_q = (int64_t)llround(caja.x0 * 1024.0);
    int64_t by0_q = (int64_t)llround(caja.y0 * 1024.0);
    int64_t bx1_q = (int64_t)llround(caja.x1 * 1024.0);
    int64_t by1_q = (int64_t)llround(caja.y1 * 1024.0);
    uint8_t sc_u8 = (uint8_t)(sin_color != 0);
    uint32_t col_u32 = sc_u8 ? color_a_rgba8(color_base) : 0u;

    for (int i = 0; i < d->n_pat_cell_cache; i++) {
        const PatCellEntry *e = &d->pat_cell_cache[i];
        if (e->objeto == obj && e->ma == ma && e->mb == mb &&
            e->mc == mc && e->md == md &&
            e->xstep_q == xstep_q && e->ystep_q == ystep_q &&
            e->bx0_q == bx0_q && e->by0_q == by0_q &&
            e->bx1_q == bx1_q && e->by1_q == by1_q &&
            e->sin_color == sc_u8 && e->color_rgba == col_u32 &&
            e->tw == tw && e->th == th && e->datos != NULL)
            return e;
    }
    if (solo_buscar) return NULL;

    size_t len = 0;
    const uint8_t *cont = patron_contenido_de(p, &len);
    const void *recursos = patron_recursos_de(p);
    if (!cont || len == 0) return NULL;

    Pintor *pincel_tmp = NULL;
    Lienzo *tmp = lienzo_tomar(d, tw, th, &pincel_tmp);
    if (!tmp) {
        pintor_libre(pincel_tmp);
        return NULL;
    }
    lienzo_limpiar_zona(tmp, (Rect){0, 0, (double)tw, (double)th});

    Lienzo *dest_ant = d->destino;
    Punto orig_ant = d->origen;
    Rect sucio_ant = d->sucio;
    Pintor *pincel_ant = d->pincel;
    Lienzo *pl_ant = d->pincel_lienzo;
    int solo_ant = d->solo_media;
    int saltar_ant = d->saltar;
    int prev_sc = d->celda.sin_color;
    int prev_sca = d->celda.sin_color_activo;
    Color prev_cb = d->celda.color_base;
    size_t base_n = d->n_estado;
    size_t grupos_base = d->n_grupos;
    int pintado = 0;
    Rect sucio_tmp = (Rect){0, 0, (double)tw, (double)th};

    dispositivo_guardar(&d->base);
    if (d->n_estado > base_n) {
        d->destino = tmp;
        d->origen = (Punto){0, 0};
        d->sucio = rect_vacio();
        d->pincel = pincel_tmp;
        d->pincel_lienzo = pincel_tmp ? tmp : NULL;
        d->solo_media = 0;
        d->saltar = 0;
        if (sc_u8) {
            d->celda.sin_color = 1;
            d->celda.sin_color_activo = 1;
            d->celda.color_base = color_base;
        } else {
            d->celda.sin_color = 0;
            d->celda.sin_color_activo = 0;
        }
        pintado = 1;

        Estado *e = estado_actual(d);
        e->ctm = (Matriz){(double)tw / bw, 0.0, 0.0, (double)th / bh,
                          -caja.x0 * (double)tw / bw, -caja.y0 * (double)th / bh};
        e->clip = (Rect){0, 0, (double)tw, (double)th};
        e->opacidad_relleno = 1.0;
        e->opacidad_trazo = 1.0;
        if (sc_u8) {
            e->relleno = color_base;
            e->trazo = color_base;
        }
        double t0 = perfil_ahora();
        contenido_ejecutar_bytes(d->doc, cont, len, (PdfObj *)recursos,
                                 &d->base, d, NULL);
        PERFIL(PERFIL_PATRONES, perfil_ns_desde(t0));
        circ_flush(d);
        while (d->n_grupos > grupos_base) grupo_fin(&d->base);
        while (d->n_estado > base_n) dispositivo_restaurar(&d->base);
        sucio_tmp = rect_union(sucio_tmp, d->sucio);
    }
    if (pintado) {
        if (d->pincel_lienzo == tmp) pincel_tmp = d->pincel;
        else if (d->pincel) pintor_libre(d->pincel);
    }
    d->destino = dest_ant;
    d->origen = orig_ant;
    d->sucio = sucio_ant;
    d->pincel = pincel_ant;
    d->pincel_lienzo = pl_ant;
    d->solo_media = solo_ant;
    d->saltar = saltar_ant;
    d->celda.sin_color = prev_sc;
    d->celda.sin_color_activo = prev_sca;
    d->celda.color_base = prev_cb;

    uint8_t *datos = a_malloc(bytes);
    if (!datos) {
        lienzo_devolver(d, tmp, sucio_tmp, pincel_tmp);
        return NULL;
    }
    const uint8_t *px = lienzo_datos_const(tmp);
    int paso = lienzo_paso(tmp);
    if (!px || paso < tw * 4) {
        free(datos);
        lienzo_devolver(d, tmp, sucio_tmp, pincel_tmp);
        return NULL;
    }
    for (int y = 0; y < th; y++)
        memcpy(datos + (size_t)y * (size_t)tw * 4u,
               px + (size_t)y * (size_t)paso, (size_t)tw * 4u);
    lienzo_devolver(d, tmp, sucio_tmp, pincel_tmp);

    while (d->n_pat_cell_cache > 0 &&
           (d->n_pat_cell_cache >= PAT_CELL_CACHE_MAX ||
            d->pat_cell_bytes + bytes > PAT_CELL_CACHE_BYTES_MAX))
        pat_cell_cache_soltar_vieja(d);

    PatCellEntry *ce = &d->pat_cell_cache[d->n_pat_cell_cache++];
    memset(ce, 0, sizeof *ce);
    ce->objeto = obj;
    ce->ma = ma;
    ce->mb = mb;
    ce->mc = mc;
    ce->md = md;
    ce->xstep_q = xstep_q;
    ce->ystep_q = ystep_q;
    ce->bx0_q = bx0_q;
    ce->by0_q = by0_q;
    ce->bx1_q = bx1_q;
    ce->by1_q = by1_q;
    ce->sin_color = sc_u8;
    ce->color_rgba = col_u32;
    ce->tw = tw;
    ce->th = th;
    ce->datos = datos;
    ce->bytes = bytes;
    ce->orden = ++d->pat_cell_orden;
    d->pat_cell_bytes += bytes;
    return ce;
}

// ------------------------------------------------------------------ evaluador DAG de patrones

typedef enum {
    PAT_CS_GRAY = 0,
    PAT_CS_RGB = 1,
    PAT_CS_PAT = 2,
} PatColorSpace;

typedef struct {
    Matriz ctm;
    double lw;
    PatColorSpace fill_cs;
    PatColorSpace stroke_cs;
    int fill_is_pat;
    int fill_pat_idx;
    float fill_rgb[3];
    float stroke_rgb[3];
    int stroke_is_pat;
} PatParseEstado;

typedef struct {
    double x0, y0, x1, y1;
    int closed;
} PatSubRect;

typedef struct {
    int es_circulo;
    double cx, cy, rx, ry;
    double x0, y0, x1, y1;
    Punto pts[64];
    int n_pts;
    int closed;
} PatSubPoly;

typedef struct {
    PatSubRect rects[64];
    int n_rects;
    PatSubPoly polys[16];
    int n_polys;
    Punto pts[64];
    int n_pts;
    int closed;
    int solo_curvas;
    int n_curvas;
    Punto c_p0[4], c_c1[4], c_c2[4], c_p3[4];
} PatParsePath;

typedef enum {
    PAT_OP_NUM = 0,
    PAT_OP_NAME = 1,
    PAT_OP_EMPTY_ARRAY = 2,
} PatOperandoTipo;

typedef struct {
    PatOperandoTipo tipo;
    double num;
    char nombre[64];
} PatOperando;

static int pat_es_espacio(unsigned char c) {
    return c == 0 || c == '\t' || c == '\n' || c == '\f' || c == '\r' || c == ' ';
}

static int pat_es_delimitador(unsigned char c) {
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' ||
           c == ']' || c == '{' || c == '}' || c == '/' || c == '%';
}

static int pat_hex_val(unsigned char c) {
    if (c >= '0' && c <= '9') return (int)(c - '0');
    if (c >= 'A' && c <= 'F') return (int)(c - 'A' + 10);
    if (c >= 'a' && c <= 'f') return (int)(c - 'a' + 10);
    return -1;
}

static float pat_clamp01(double v) {
    if (!(v > 0.0)) return 0.0f;
    if (v >= 1.0) return 1.0f;
    return (float)v;
}

static int pat_matriz_alineada(Matriz m) {
    if (!isfinite(m.a) || !isfinite(m.b) || !isfinite(m.c) ||
        !isfinite(m.d) || !isfinite(m.e) || !isfinite(m.f))
        return 0;
    double sa = fabs(m.a), sd = fabs(m.d);
    if (!(sa > 0.0) || !(sd > 0.0)) return 0;
    return fabs(m.b) <= 1e-12 * sa && fabs(m.c) <= 1e-12 * sd;
}

static int pat_matriz_finita(Matriz m) {
    return isfinite(m.a) && isfinite(m.b) && isfinite(m.c) &&
           isfinite(m.d) && isfinite(m.e) && isfinite(m.f);
}

static double pat_matriz_norma_lin(Matriz m) {
    return fmax(hypot(m.a, m.b), hypot(m.c, m.d));
}

// Inversa afín 2×2 con escalado por norma infinito: el determinante no
// desborda ni se anula por underflow ni siquiera a zoom 10^20.
static int pat_matriz_inv_exacta(Matriz m, Matriz *out) {
    if (!pat_matriz_finita(m) || !out) return 0;
    double s = fmax(fmax(fabs(m.a), fabs(m.b)), fmax(fabs(m.c), fabs(m.d)));
    if (!(s > 0.0)) return 0;
    double a = m.a / s, b = m.b / s, c = m.c / s, d = m.d / s;
    double det_n = a * d - b * c;
    if (!isfinite(det_n) || !(fabs(det_n) > 1e-12)) return 0;
    double inv_s = 1.0 / s;
    double inv_det = 1.0 / det_n;
    double oa = (d * inv_det) * inv_s;
    double ob = (-b * inv_det) * inv_s;
    double oc = (-c * inv_det) * inv_s;
    double od = (a * inv_det) * inv_s;
    double oe = fma(-m.e, oa, -m.f * oc);
    double of = fma(-m.e, ob, -m.f * od);
    if (!isfinite(oa) || !isfinite(ob) || !isfinite(oc) ||
        !isfinite(od) || !isfinite(oe) || !isfinite(of))
        return 0;
    out->a = oa;
    out->b = ob;
    out->c = oc;
    out->d = od;
    out->e = oe;
    out->f = of;
    return 1;
}

static inline void pat_aplicar_fma(Matriz m, double x, double y,
                                  double *ox, double *oy) {
    *ox = fma(m.a, x, fma(m.c, y, m.e));
    *oy = fma(m.b, x, fma(m.d, y, m.f));
}

static int pat_caja_transformada(Matriz m, double x0, double y0, double x1, double y1,
                                 double *vx0, double *vy0, double *vx1, double *vy1) {
    const double xs[4] = {x0, x1, x1, x0};
    const double ys[4] = {y0, y0, y1, y1};
    double minx = INFINITY, miny = INFINITY, maxx = -INFINITY, maxy = -INFINITY;
    for (int i = 0; i < 4; i++) {
        double qx, qy;
        pat_aplicar_fma(m, xs[i], ys[i], &qx, &qy);
        if (!isfinite(qx) || !isfinite(qy)) return 0;
        if (qx < minx) minx = qx;
        if (qx > maxx) maxx = qx;
        if (qy < miny) miny = qy;
        if (qy > maxy) maxy = qy;
    }
    *vx0 = minx;
    *vy0 = miny;
    *vx1 = maxx;
    *vy1 = maxy;
    return 1;
}

static int pat_leer_num(const uint8_t *s, size_t n, double *out) {
    if (n == 0) return 0;
    size_t i = 0;
    int neg = 0;
    if (s[i] == '+' || s[i] == '-') {
        neg = (s[i] == '-');
        i++;
        if (i >= n) return 0;
    }
    double v = 0.0;
    int digitos = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        v = v * 10.0 + (double)(s[i] - '0');
        digitos++;
        i++;
    }
    if (i < n && s[i] == '.') {
        i++;
        double frac = 0.0, div = 1.0;
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            if (div < 1e18) {
                frac = frac * 10.0 + (double)(s[i] - '0');
                div *= 10.0;
            }
            digitos++;
            i++;
        }
        v += frac / div;
    }
    if (digitos == 0 || i != n || !isfinite(v)) return 0;
    *out = neg ? -v : v;
    return 1;
}

static int pat_pts_a_rect(const Punto *pts, int n_pts, Matriz ctm,
                          double *ox0, double *oy0, double *ox1, double *oy1) {
    int np = n_pts;
    if (np == 5) {
        double dx = fabs(pts[4].x - pts[0].x);
        double dy = fabs(pts[4].y - pts[0].y);
        double esc = fmax(1.0, fmax(fabs(pts[0].x), fabs(pts[0].y)));
        if (dx > 1e-6 * esc || dy > 1e-6 * esc) return 0;
        np = 4;
    }
    if (np != 4) return 0;
    Punto q[4];
    double x0 = INFINITY, y0 = INFINITY, x1 = -INFINITY, y1 = -INFINITY;
    for (int i = 0; i < 4; i++) {
        q[i] = matriz_aplica(ctm, pts[i]);
        if (!isfinite(q[i].x) || !isfinite(q[i].y)) return 0;
        if (q[i].x < x0) x0 = q[i].x;
        if (q[i].x > x1) x1 = q[i].x;
        if (q[i].y < y0) y0 = q[i].y;
        if (q[i].y > y1) y1 = q[i].y;
    }
    double tol = 1e-6 * fmax(1.0, fmax(x1 - x0, y1 - y0));
    const Punto esq[4] = {{x0, y0}, {x1, y0}, {x1, y1}, {x0, y1}};
    unsigned mask = 0;
    for (int i = 0; i < 4; i++) {
        int found = -1;
        for (int k = 0; k < 4; k++) {
            if (fabs(q[i].x - esq[k].x) <= tol && fabs(q[i].y - esq[k].y) <= tol) {
                found = k;
                break;
            }
        }
        if (found < 0) return 0;
        mask |= 1u << (unsigned)found;
        Punto nxt = q[(i + 1) & 3];
        if (fabs(q[i].x - nxt.x) > tol && fabs(q[i].y - nxt.y) > tol) return 0;
    }
    if (mask != 0xFu) return 0;
    *ox0 = x0;
    *oy0 = y0;
    *ox1 = x1;
    *oy1 = y1;
    return 1;
}

static int pat_curvas_a_elipse(const Punto p0[4], const Punto c1[4],
                               const Punto c2[4], const Punto p3[4], Matriz ctm,
                               double *ocx, double *ocy, double *orx, double *ory) {
    Punto q0[4], q1[4], q2[4], q3[4];
    double minx = INFINITY, maxx = -INFINITY, miny = INFINITY, maxy = -INFINITY;
    for (int k = 0; k < 4; k++) {
        q0[k] = matriz_aplica(ctm, p0[k]);
        q1[k] = matriz_aplica(ctm, c1[k]);
        q2[k] = matriz_aplica(ctm, c2[k]);
        q3[k] = matriz_aplica(ctm, p3[k]);
        if (!isfinite(q0[k].x) || !isfinite(q0[k].y) ||
            !isfinite(q1[k].x) || !isfinite(q1[k].y) ||
            !isfinite(q2[k].x) || !isfinite(q2[k].y) ||
            !isfinite(q3[k].x) || !isfinite(q3[k].y))
            return 0;
        if (q0[k].x < minx) minx = q0[k].x;
        if (q0[k].x > maxx) maxx = q0[k].x;
        if (q0[k].y < miny) miny = q0[k].y;
        if (q0[k].y > maxy) maxy = q0[k].y;
    }
    double rx = 0.5 * (maxx - minx);
    double ry = 0.5 * (maxy - miny);
    if (!(rx > 1e-6) || !(ry > 1e-6)) return 0;
    double cx = 0.5 * (minx + maxx);
    double cy = 0.5 * (miny + maxy);
    double tol = 2e-3 * fmax(rx, ry);
    unsigned mask = 0;
    const Punto card[4] = {{cx + rx, cy}, {cx, cy + ry}, {cx - rx, cy}, {cx, cy - ry}};
    for (int k = 0; k < 4; k++) {
        Punto nxt = q0[(k + 1) & 3];
        if (fabs(q3[k].x - nxt.x) > tol || fabs(q3[k].y - nxt.y) > tol) return 0;
        int found = -1;
        for (int j = 0; j < 4; j++) {
            if (fabs(q0[k].x - card[j].x) <= tol && fabs(q0[k].y - card[j].y) <= tol) {
                found = j;
                break;
            }
        }
        if (found < 0) return 0;
        mask |= 1u << (unsigned)found;
        // Verificar tangentes y kappa (~0.5523) de cada arco de cuarto de elipse.
        double sx0 = (q0[k].x - cx) / rx, sy0 = (q0[k].y - cy) / ry;
        double sx3 = (q3[k].x - cx) / rx, sy3 = (q3[k].y - cy) / ry;
        if (fabs(sx0 * sx3 + sy0 * sy3) > 1e-2) return 0;  // deben ser ortogonales
        double c1x = (q1[k].x - cx) / rx, c1y = (q1[k].y - cy) / ry;
        double c2x = (q2[k].x - cx) / rx, c2y = (q2[k].y - cy) / ry;
        double k1, k2;
        if (fabs(sx0) > 0.5) {
            if (fabs(c1x - sx0) > 2e-2 || fabs(c2y - sy3) > 2e-2) return 0;
            k1 = c1y * sy3;
            k2 = c2x * sx0;
        } else {
            if (fabs(c1y - sy0) > 2e-2 || fabs(c2x - sx3) > 2e-2) return 0;
            k1 = c1x * sx3;
            k2 = c2y * sy0;
        }
        if (k1 < 0.52 || k1 > 0.58 || k2 < 0.52 || k2 > 0.58) return 0;
    }
    if (mask != 0xFu) return 0;
    *ocx = cx;
    *ocy = cy;
    *orx = rx;
    *ory = ry;
    return 1;
}

static int pat_path_cerrar_actual(PatParsePath *path, Matriz ctm) {
    if (path->n_pts == 0) return 1;
    if (path->solo_curvas && path->n_curvas == 4) {
        double cx, cy, rx, ry;
        if (pat_curvas_a_elipse(path->c_p0, path->c_c1, path->c_c2, path->c_p3, ctm,
                                &cx, &cy, &rx, &ry)) {
            if (path->n_polys >= 16) return 0;
            PatSubPoly *sp = &path->polys[path->n_polys++];
            memset(sp, 0, sizeof *sp);
            sp->es_circulo = 1;
            sp->cx = cx;
            sp->cy = cy;
            sp->rx = rx;
            sp->ry = ry;
            sp->x0 = cx - rx;
            sp->y0 = cy - ry;
            sp->x1 = cx + rx;
            sp->y1 = cy + ry;
            sp->closed = 1;
            path->n_pts = 0;
            path->closed = 0;
            path->solo_curvas = 0;
            path->n_curvas = 0;
            return 1;
        }
    }
    double x0, y0, x1, y1;
    if (pat_pts_a_rect(path->pts, path->n_pts, ctm, &x0, &y0, &x1, &y1)) {
        if (path->n_rects >= 64) return 0;
        path->rects[path->n_rects++] = (PatSubRect){x0, y0, x1, y1, path->closed};
        path->n_pts = 0;
        path->closed = 0;
        path->solo_curvas = 0;
        path->n_curvas = 0;
        return 1;
    }
    // Polígono general (triángulos, curvas aplanadas, hasta 64 vértices).
    if (path->n_pts < 3 || path->n_polys >= 16) return 0;
    PatSubPoly *sp = &path->polys[path->n_polys];
    memset(sp, 0, sizeof *sp);
    int nv = 0;
    double px0 = INFINITY, py0 = INFINITY, px1 = -INFINITY, py1 = -INFINITY;
    for (int i = 0; i < path->n_pts; i++) {
        Punto q = matriz_aplica(ctm, path->pts[i]);
        if (!isfinite(q.x) || !isfinite(q.y)) return 0;
        if (nv > 0 && fabs(q.x - sp->pts[nv - 1].x) <= 1e-9 &&
            fabs(q.y - sp->pts[nv - 1].y) <= 1e-9)
            continue;
        if (nv >= 64) return 0;
        sp->pts[nv++] = q;
        if (q.x < px0) px0 = q.x;
        if (q.x > px1) px1 = q.x;
        if (q.y < py0) py0 = q.y;
        if (q.y > py1) py1 = q.y;
    }
    if (nv >= 2 && fabs(sp->pts[nv - 1].x - sp->pts[0].x) <= 1e-9 &&
        fabs(sp->pts[nv - 1].y - sp->pts[0].y) <= 1e-9)
        nv--;
    if (nv < 3) return 0;
    sp->es_circulo = 0;
    sp->x0 = px0;
    sp->y0 = py0;
    sp->x1 = px1;
    sp->y1 = py1;
    sp->n_pts = nv;
    sp->closed = path->closed;
    path->n_polys++;
    path->n_pts = 0;
    path->closed = 0;
    path->solo_curvas = 0;
    path->n_curvas = 0;
    return 1;
}

static int pat_rects_solapan_estricto(PatSubRect a, PatSubRect b) {
    return a.x0 < b.x1 && a.x1 > b.x0 && a.y0 < b.y1 && a.y1 > b.y0;
}

static int pat_path_rects_solapan(const PatParsePath *path) {
    for (int i = 0; i < path->n_rects; i++) {
        for (int j = i + 1; j < path->n_rects; j++) {
            if (pat_rects_solapan_estricto(path->rects[i], path->rects[j]))
                return 1;
        }
    }
    return 0;
}

static int pat_path_subcaminos_solapan(const PatParsePath *path) {
    // Subcaminos poligonales disjuntos (p. ej. babel) son rellenos independientes;
    // si algún bbox se solapa con otro (p. ej. mosaico_agujero), usar rasterizador.
    for (int i = 0; i < path->n_polys; i++) {
        const PatSubPoly *p = &path->polys[i];
        for (int j = i + 1; j < path->n_polys; j++) {
            const PatSubPoly *q = &path->polys[j];
            if (p->x0 < q->x1 && p->x1 > q->x0 && p->y0 < q->y1 && p->y1 > q->y0)
                return 1;
        }
        for (int j = 0; j < path->n_rects; j++) {
            PatSubRect r = path->rects[j];
            if (p->x0 < r.x1 && p->x1 > r.x0 && p->y0 < r.y1 && p->y1 > r.y0)
                return 1;
        }
    }
    return 0;
}

static inline int pat_rects_solapan(double ax0, double ay0, double ax1, double ay1,
                                    double bx0, double by0, double bx1, double by1) {
    return ax0 <= bx1 && ax1 >= bx0 && ay0 <= by1 && ay1 >= by0;
}

static int pat_poly_contiene(const Punto *pts, int n, int par, double x, double y) {
    if (!pts || n < 3) return 0;
    if (par) {
        int inside = 0;
        for (int i = 0, j = n - 1; i < n; j = i++) {
            double yi = pts[i].y, yj = pts[j].y;
            if (((yi > y) != (yj > y))) {
                double xc = pts[i].x + (y - yi) * (pts[j].x - pts[i].x) / (yj - yi);
                if (x < xc) inside = !inside;
            }
        }
        return inside;
    }
    int winding = 0;
    for (int i = 0, j = n - 1; i < n; j = i++) {
        double yj = pts[j].y, yi = pts[i].y;
        if (yj <= y) {
            if (yi > y) {
                double cruz = (pts[i].x - pts[j].x) * (y - yj) -
                              (x - pts[j].x) * (yi - yj);
                if (cruz > 0.0) winding++;
            }
        } else if (yi <= y) {
            double cruz = (pts[i].x - pts[j].x) * (y - yj) -
                          (x - pts[j].x) * (yi - yj);
            if (cruz < 0.0) winding--;
        }
    }
    return winding != 0;
}

static int pat_poly_trazo_contiene(const Punto *pts, int n, int closed,
                                   double hlx, double hly, double x, double y) {
    if (!pts || n < 2 || !(hlx > 0.0) || !(hly > 0.0)) return 0;
    double ix = 1.0 / hlx, iy = 1.0 / hly;
    int m = closed ? n : (n - 1);
    for (int i = 0; i < m; i++) {
        Punto a = pts[i], b = pts[(i + 1) % n];
        double ax = (a.x - x) * ix, ay = (a.y - y) * iy;
        double bx = (b.x - x) * ix, by = (b.y - y) * iy;
        double dx = bx - ax, dy = by - ay;
        double l2 = dx * dx + dy * dy;
        double t = l2 > 1e-18 ? -(ax * dx + ay * dy) / l2 : 0.0;
        if (t < 0.0) t = 0.0;
        else if (t > 1.0) t = 1.0;
        double px = ax + t * dx, py = ay + t * dy;
        if (px * px + py * py <= 1.0) return 1;
    }
    return 0;
}

static inline int pat_cmd_contiene(const PatDagCmd *c, double x, double y) {
    switch (c->tipo) {
        case PAT_CMD_STROKE_RECT: {
            double hlx = c->lw_x * 0.5;
            double hly = c->lw_y * 0.5;
            if (x < c->x0 - hlx || x > c->x1 + hlx ||
                y < c->y0 - hly || y > c->y1 + hly)
                return 0;
            if (x > c->x0 + hlx && x < c->x1 - hlx &&
                y > c->y0 + hly && y < c->y1 - hly)
                return 0;
            return 1;
        }
        case PAT_CMD_FILL_CIRCLE: {
            if (x < c->x0 || x > c->x1 || y < c->y0 || y > c->y1) return 0;
            double dx = (x - c->cx) / c->rx;
            double dy = (y - c->cy) / c->ry;
            return dx * dx + dy * dy <= 1.0;
        }
        case PAT_CMD_FILL_POLY:
        case PAT_CMD_FILL_SUBPAT_POLY:
            if (x < c->x0 || x > c->x1 || y < c->y0 || y > c->y1) return 0;
            return pat_poly_contiene(c->pts, c->n_pts, c->poly_par, x, y);
        case PAT_CMD_STROKE_POLY: {
            double hlx = c->lw_x * 0.5, hly = c->lw_y * 0.5;
            if (x < c->x0 - hlx || x > c->x1 + hlx ||
                y < c->y0 - hly || y > c->y1 + hly)
                return 0;
            return pat_poly_trazo_contiene(c->pts, c->n_pts, c->poly_par, hlx, hly, x, y);
        }
        default:
            return x >= c->x0 && x <= c->x1 && y >= c->y0 && y <= c->y1;
    }
}

static inline int pat_cmd_contiene_rect(const PatDagCmd *c,
                                        double rx0, double ry0, double rx1, double ry1) {
    switch (c->tipo) {
        case PAT_CMD_STROKE_RECT: {
            double hlx = c->lw_x * 0.5;
            double hly = c->lw_y * 0.5;
            if (rx0 >= c->x0 - hlx && rx1 <= c->x1 + hlx &&
                ry0 >= c->y0 - hly && ry1 <= c->y0 + hly)
                return 1;
            if (rx0 >= c->x0 - hlx && rx1 <= c->x1 + hlx &&
                ry0 >= c->y1 - hly && ry1 <= c->y1 + hly)
                return 1;
            if (rx0 >= c->x0 - hlx && rx1 <= c->x0 + hlx &&
                ry0 >= c->y0 - hly && ry1 <= c->y1 + hly)
                return 1;
            if (rx0 >= c->x1 - hlx && rx1 <= c->x1 + hlx &&
                ry0 >= c->y0 - hly && ry1 <= c->y1 + hly)
                return 1;
            return 0;
        }
        case PAT_CMD_FILL_CIRCLE: {
            double dx0 = (rx0 - c->cx) / c->rx, dx1 = (rx1 - c->cx) / c->rx;
            double dy0 = (ry0 - c->cy) / c->ry, dy1 = (ry1 - c->cy) / c->ry;
            double mx = fabs(dx0) > fabs(dx1) ? dx0 : dx1;
            double my = fabs(dy0) > fabs(dy1) ? dy0 : dy1;
            return mx * mx + my * my <= 1.0;
        }
        case PAT_CMD_FILL_POLY:
        case PAT_CMD_STROKE_POLY:
        case PAT_CMD_FILL_SUBPAT_POLY:
            return 0;
        default:
            return rx0 >= c->x0 && rx1 <= c->x1 && ry0 >= c->y0 && ry1 <= c->y1;
    }
}

static inline int pat_cmd_interseca_rect(const PatDagCmd *c,
                                         double rx0, double ry0, double rx1, double ry1) {
    switch (c->tipo) {
        case PAT_CMD_STROKE_RECT: {
            double hlx = c->lw_x * 0.5;
            double hly = c->lw_y * 0.5;
            double ox0 = c->x0 - hlx, ox1 = c->x1 + hlx;
            double oy0 = c->y0 - hly, oy1 = c->y1 + hly;
            if (!pat_rects_solapan(rx0, ry0, rx1, ry1, ox0, oy0, ox1, oy1)) return 0;
            double ix0 = c->x0 + hlx, ix1 = c->x1 - hlx;
            double iy0 = c->y0 + hly, iy1 = c->y1 - hly;
            if (ix0 < ix1 && iy0 < iy1 &&
                rx0 > ix0 && rx1 < ix1 && ry0 > iy0 && ry1 < iy1)
                return 0;
            return 1;
        }
        case PAT_CMD_FILL_CIRCLE: {
            if (!pat_rects_solapan(rx0, ry0, rx1, ry1, c->x0, c->y0, c->x1, c->y1))
                return 0;
            double px = c->cx < rx0 ? rx0 : (c->cx > rx1 ? rx1 : c->cx);
            double py = c->cy < ry0 ? ry0 : (c->cy > ry1 ? ry1 : c->cy);
            double dx = (px - c->cx) / c->rx;
            double dy = (py - c->cy) / c->ry;
            return dx * dx + dy * dy <= 1.0;
        }
        case PAT_CMD_STROKE_POLY: {
            double hlx = c->lw_x * 0.5, hly = c->lw_y * 0.5;
            return pat_rects_solapan(rx0, ry0, rx1, ry1,
                                     c->x0 - hlx, c->y0 - hly, c->x1 + hlx, c->y1 + hly);
        }
        default:
            return pat_rects_solapan(rx0, ry0, rx1, ry1, c->x0, c->y0, c->x1, c->y1);
    }
}

static void pat_dag_cmds_liberar(PatDagCmd *cmds, int n_cmds) {
    if (!cmds) return;
    for (int i = 0; i < n_cmds; i++) free(cmds[i].pts);
    free(cmds);
}

static int pat_cmd_agregar(PatDagCmd **cmds, int *n_cmds, int *cap_cmds,
                           const PatDagCmd *cmd) {
    if (*n_cmds >= PAT_DAG_MAX_CMDS) return 0;
    if (*n_cmds == *cap_cmds) {
        int nc = *cap_cmds ? *cap_cmds * 2 : 8;
        if (nc > PAT_DAG_MAX_CMDS) nc = PAT_DAG_MAX_CMDS;
        if ((size_t)nc > SIZE_MAX / sizeof(PatDagCmd)) return 0;
        PatDagCmd *p = a_realloc(*cmds, (size_t)nc * sizeof(PatDagCmd));
        if (!p) return 0;
        *cmds = p;
        *cap_cmds = nc;
    }
    (*cmds)[(*n_cmds)++] = *cmd;
    return 1;
}

static void pat_sort(double *a, int n) {
    for (int i = 1; i < n; i++) {
        double v = a[i];
        int j = i - 1;
        while (j >= 0 && a[j] > v) {
            a[j + 1] = a[j];
            j--;
        }
        a[j + 1] = v;
    }
}

static void pat_push_uniq(double *arr, int *n, int cap,
                          double v, double lo, double hi, int *overflow) {
    if (*overflow || !isfinite(v)) return;
    if (v < lo) v = lo;
    else if (v > hi) v = hi;
    double tol = 1e-12 * fmax(1.0, fabs(v));
    for (int i = 0; i < *n; i++) {
        if (fabs(arr[i] - v) <= tol) return;
    }
    if (*n >= cap) {
        *overflow = 1;
        return;
    }
    arr[(*n)++] = v;
}

static int pat_buscar_idx(const double *u, int n, double v) {
    double tol = 1e-12 * fmax(1.0, fabs(v));
    int lo = 0, hi = n - 1;
    while (lo < hi) {
        int mid = lo + (hi - lo) / 2;
        if (u[mid] < v - tol) lo = mid + 1;
        else hi = mid;
    }
    return lo;
}

static inline int pat_grid_buscar_celda(const double *u, int n, double v) {
    if (n < 2 || v < u[0] || v > u[n - 1]) return -1;
    int lo = 0, hi = n - 2;
    while (lo < hi) {
        int mid = lo + (hi - lo + 1) / 2;
        if (u[mid] <= v) lo = mid;
        else hi = mid - 1;
    }
    return lo;
}

typedef struct {
    float r, g, b, a;
    uint8_t op;
    int16_t top;
} PatAvgCell;

static void pat_avg_pintar_rect(PatAvgCell *grid, const double *ux, int nx,
                                const double *uy, int ny,
                                double bx0, double by0, double bx1, double by1,
                                double x0, double y0, double x1, double y1,
                                int cmd_idx, int is_sub, const PatDagNode *sub,
                                const float rgb[3]) {
    if (x0 < bx0) x0 = bx0;
    if (x1 > bx1) x1 = bx1;
    if (y0 < by0) y0 = by0;
    if (y1 > by1) y1 = by1;
    if (!(x1 > x0) || !(y1 > y0)) return;
    int ncx = nx - 1, ncy = ny - 1;
    int ix0 = pat_buscar_idx(ux, nx, x0);
    int ix1 = pat_buscar_idx(ux, nx, x1);
    int iy0 = pat_buscar_idx(uy, ny, y0);
    int iy1 = pat_buscar_idx(uy, ny, y1);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > ncx) ix1 = ncx;
    if (iy1 > ncy) iy1 = ncy;
    for (int j = iy0; j < iy1; j++) {
        PatAvgCell *row = grid + (size_t)j * (size_t)ncx;
        if (!is_sub) {
            for (int i = ix0; i < ix1; i++) {
                row[i].r = rgb[0];
                row[i].g = rgb[1];
                row[i].b = rgb[2];
                row[i].a = 1.0f;
                row[i].op = 1u;
                row[i].top = (int16_t)cmd_idx;
            }
        } else if (sub->opaque) {
            for (int i = ix0; i < ix1; i++) {
                row[i].r = sub->avg_rgb[0];
                row[i].g = sub->avg_rgb[1];
                row[i].b = sub->avg_rgb[2];
                row[i].a = 1.0f;
                row[i].op = 1u;
                row[i].top = (int16_t)cmd_idx;
            }
        } else {
            float ic = 1.0f - sub->avg_a;
            for (int i = ix0; i < ix1; i++) {
                row[i].r = sub->avg_rgb[0] + ic * row[i].r;
                row[i].g = sub->avg_rgb[1] + ic * row[i].g;
                row[i].b = sub->avg_rgb[2] + ic * row[i].b;
                row[i].a = sub->avg_a + ic * row[i].a;
                row[i].op = 0u;
                row[i].top = -2;
            }
        }
    }
}

static void pat_dag_calcular_media(PatDagNode *nodes, int idx) {
    PatDagNode *node = &nodes[idx];
    if (node->has_avg) return;
    double bx0 = node->bbox.x0, by0 = node->bbox.y0;
    double bx1 = node->bbox.x1, by1 = node->bbox.y1;
    double period_area = node->xstep * node->ystep;
    if (!(period_area > 0.0) || !isfinite(period_area) || node->n_cmds == 0) {
        node->avg_rgb[0] = node->avg_rgb[1] = node->avg_rgb[2] = 0.0f;
        node->avg_a = 0.0f;
        node->opaque = 0;
        node->binary_alpha = 1u;
        node->has_avg = 1;
        return;
    }

    int hay_no_rect = 0;
    for (int k = 0; k < node->n_cmds; k++) {
        PatCmdTipo ct = node->cmds[k].tipo;
        if (ct != PAT_CMD_FILL_RECT && ct != PAT_CMD_STROKE_RECT &&
            ct != PAT_CMD_FILL_SUBPAT_RECT) {
            hay_no_rect = 1;
            break;
        }
    }

    double ux[256], uy[256];
    int nx = 0, ny = 0, overflow = hay_no_rect;
    if (!overflow) {
        pat_push_uniq(ux, &nx, 256, bx0, bx0, bx1, &overflow);
        pat_push_uniq(ux, &nx, 256, bx1, bx0, bx1, &overflow);
        pat_push_uniq(uy, &ny, 256, by0, by0, by1, &overflow);
        pat_push_uniq(uy, &ny, 256, by1, by0, by1, &overflow);
        for (int k = 0; k < node->n_cmds && !overflow; k++) {
            const PatDagCmd *c = &node->cmds[k];
            if (c->tipo == PAT_CMD_STROKE_RECT) {
                double hlx = c->lw_x * 0.5, hly = c->lw_y * 0.5;
                pat_push_uniq(ux, &nx, 256, c->x0 - hlx, bx0, bx1, &overflow);
                pat_push_uniq(ux, &nx, 256, c->x0 + hlx, bx0, bx1, &overflow);
                pat_push_uniq(ux, &nx, 256, c->x1 - hlx, bx0, bx1, &overflow);
                pat_push_uniq(ux, &nx, 256, c->x1 + hlx, bx0, bx1, &overflow);
                pat_push_uniq(uy, &ny, 256, c->y0 - hly, by0, by1, &overflow);
                pat_push_uniq(uy, &ny, 256, c->y0 + hly, by0, by1, &overflow);
                pat_push_uniq(uy, &ny, 256, c->y1 - hly, by0, by1, &overflow);
                pat_push_uniq(uy, &ny, 256, c->y1 + hly, by0, by1, &overflow);
            } else {
                pat_push_uniq(ux, &nx, 256, c->x0, bx0, bx1, &overflow);
                pat_push_uniq(ux, &nx, 256, c->x1, bx0, bx1, &overflow);
                pat_push_uniq(uy, &ny, 256, c->y0, by0, by1, &overflow);
                pat_push_uniq(uy, &ny, 256, c->y1, by0, by1, &overflow);
            }
        }
    }

    double sr = 0.0, sg = 0.0, sb = 0.0, sa = 0.0;
    int all_opaque = 0;
    int hecho_exacto = 0;
    if (!overflow && nx >= 2 && ny >= 2) {
        int ncx = nx - 1, ncy = ny - 1;
        size_t ncells = (size_t)ncx * (size_t)ncy;
        if (ncells <= 16384u) {
            PatAvgCell *grid = a_calloc(ncells, sizeof *grid);
            if (grid) {
                pat_sort(ux, nx);
                pat_sort(uy, ny);
                for (size_t t = 0; t < ncells; t++) grid[t].top = -1;
                for (int k = 0; k < node->n_cmds; k++) {
                    const PatDagCmd *c = &node->cmds[k];
                    if (c->tipo == PAT_CMD_STROKE_RECT) {
                        double hlx = c->lw_x * 0.5, hly = c->lw_y * 0.5;
                        pat_avg_pintar_rect(grid, ux, nx, uy, ny, bx0, by0, bx1, by1,
                                            c->x0 - hlx, c->y0 - hly, c->x1 + hlx, c->y0 + hly,
                                            k, 0, NULL, c->rgb);
                        pat_avg_pintar_rect(grid, ux, nx, uy, ny, bx0, by0, bx1, by1,
                                            c->x0 - hlx, c->y1 - hly, c->x1 + hlx, c->y1 + hly,
                                            k, 0, NULL, c->rgb);
                        pat_avg_pintar_rect(grid, ux, nx, uy, ny, bx0, by0, bx1, by1,
                                            c->x0 - hlx, c->y0 - hly, c->x0 + hlx, c->y1 + hly,
                                            k, 0, NULL, c->rgb);
                        pat_avg_pintar_rect(grid, ux, nx, uy, ny, bx0, by0, bx1, by1,
                                            c->x1 - hlx, c->y0 - hly, c->x1 + hlx, c->y1 + hly,
                                            k, 0, NULL, c->rgb);
                    } else if (c->tipo == PAT_CMD_FILL_SUBPAT_RECT) {
                        const PatDagNode *sub = &nodes[c->sub_pat_idx];
                        pat_avg_pintar_rect(grid, ux, nx, uy, ny, bx0, by0, bx1, by1,
                                            c->x0, c->y0, c->x1, c->y1,
                                            k, 1, sub, NULL);
                    } else {
                        pat_avg_pintar_rect(grid, ux, nx, uy, ny, bx0, by0, bx1, by1,
                                            c->x0, c->y0, c->x1, c->y1,
                                            k, 0, NULL, c->rgb);
                    }
                }
                all_opaque = 1;
                for (int j = 0; j < ncy; j++) {
                    double dh = uy[j + 1] - uy[j];
                    const PatAvgCell *row = grid + (size_t)j * (size_t)ncx;
                    for (int i = 0; i < ncx; i++) {
                        double area = (ux[i + 1] - ux[i]) * dh;
                        if (!row[i].op) all_opaque = 0;
                        sr += area * (double)row[i].r;
                        sg += area * (double)row[i].g;
                        sb += area * (double)row[i].b;
                        sa += area * (double)row[i].a;
                    }
                }
                if (node->n_cmds >= 8 && ncells <= 4096u) {
                    double *gux = a_malloc((size_t)nx * sizeof *gux);
                    double *guy = a_malloc((size_t)ny * sizeof *guy);
                    int16_t *gtop = a_malloc(ncells * sizeof *gtop);
                    if (gux && guy && gtop) {
                        memcpy(gux, ux, (size_t)nx * sizeof *gux);
                        memcpy(guy, uy, (size_t)ny * sizeof *guy);
                        for (size_t t = 0; t < ncells; t++) gtop[t] = grid[t].top;
                        node->grid_ux = gux;
                        node->grid_uy = guy;
                        node->grid_nx = nx;
                        node->grid_ny = ny;
                        node->grid_top = gtop;
                    } else {
                        free(gux);
                        free(guy);
                        free(gtop);
                    }
                }
                free(grid);
                hecho_exacto = 1;
            }
        }
    }

    if (!hecho_exacto) {
        // ponytail: media de celdas con círculos/polígonos sobre rejilla 64×64;
        // techo de error ~0.0005 en área, mejorable con integración analítica.
        const int G = 64;
        double bw = bx1 - bx0, bh = by1 - by0;
        double w_cell = (bw * bh) / (double)(G * G);
        uint8_t *tex = (node->full_cell && bw > 0.0 && bh > 0.0)
                           ? a_malloc((size_t)G * (size_t)G * 4u)
                           : NULL;
        int todas_opacas = 1;
        for (int j = 0; j < G; j++) {
            double my = by0 + ((double)j + 0.5) * bh / (double)G;
            for (int i = 0; i < G; i++) {
                double mx = bx0 + ((double)i + 0.5) * bw / (double)G;
                double cr = 0.0, cg = 0.0, cb = 0.0, ca = 0.0;
                double rem = 1.0;
                for (int k = node->n_cmds - 1; k >= 0; k--) {
                    const PatDagCmd *c = &node->cmds[k];
                    if (!pat_cmd_contiene(c, mx, my)) continue;
                    if (c->tipo == PAT_CMD_FILL_SUBPAT_RECT ||
                        c->tipo == PAT_CMD_FILL_SUBPAT_POLY) {
                        const PatDagNode *sub = &nodes[c->sub_pat_idx];
                        cr += rem * (double)sub->avg_rgb[0];
                        cg += rem * (double)sub->avg_rgb[1];
                        cb += rem * (double)sub->avg_rgb[2];
                        ca += rem * (double)sub->avg_a;
                        if (sub->opaque) {
                            rem = 0.0;
                            break;
                        }
                        rem *= (1.0 - (double)sub->avg_a);
                        if (rem <= 1e-6) break;
                    } else {
                        cr += rem * (double)c->rgb[0];
                        cg += rem * (double)c->rgb[1];
                        cb += rem * (double)c->rgb[2];
                        ca += rem;
                        rem = 0.0;
                        break;
                    }
                }
                if (tex) {
                    uint8_t *tp = tex + ((size_t)j * (size_t)G + (size_t)i) * 4u;
                    tp[0] = (uint8_t)(pat_clamp01(cr) * 255.0f + 0.5f);
                    tp[1] = (uint8_t)(pat_clamp01(cg) * 255.0f + 0.5f);
                    tp[2] = (uint8_t)(pat_clamp01(cb) * 255.0f + 0.5f);
                    tp[3] = (uint8_t)(pat_clamp01(ca) * 255.0f + 0.5f);
                }
                if (ca < 0.9999) todas_opacas = 0;
                sr += w_cell * cr;
                sg += w_cell * cg;
                sb += w_cell * cb;
                sa += w_cell * ca;
            }
        }
        node->cell_rgba = tex;
        all_opaque = todas_opacas;
        if (!all_opaque) {
            for (int k = 0; k < node->n_cmds; k++) {
                const PatDagCmd *c = &node->cmds[k];
                if (c->tipo != PAT_CMD_FILL_RECT && c->tipo != PAT_CMD_FILL_SUBPAT_RECT)
                    continue;
                if (c->x0 <= bx0 && c->x1 >= bx1 && c->y0 <= by0 && c->y1 >= by1) {
                    if (c->tipo == PAT_CMD_FILL_RECT ||
                        nodes[c->sub_pat_idx].opaque) {
                        all_opaque = 1;
                        break;
                    }
                }
            }
        }
    }

    double leaf_umbral = fmax(node->xstep, node->ystep) / 16.0;
    for (int k = 0; k < node->n_cmds; k++) {
        const PatDagCmd *c = &node->cmds[k];
        if (c->tipo == PAT_CMD_FILL_SUBPAT_RECT || c->tipo == PAT_CMD_FILL_SUBPAT_POLY) {
            const PatDagNode *sub = &nodes[c->sub_pat_idx];
            if (c->sub_scale > 0.0) {
                double u = 6.0 * fmax(sub->xstep, sub->ystep) / c->sub_scale;
                if (!isfinite(u) || u > leaf_umbral) leaf_umbral = u;
            } else {
                leaf_umbral = INFINITY;
            }
        }
    }
    node->leaf_scale_umbral = leaf_umbral;

    if (!node->cell_rgba && node->full_cell && bx1 > bx0 && by1 > by0) {
        const int G = 64;
        double bw = bx1 - bx0, bh = by1 - by0;
        uint8_t *tex = a_malloc((size_t)G * (size_t)G * 4u);
        if (tex) {
            for (int j = 0; j < G; j++) {
                double my = by0 + ((double)j + 0.5) * bh / (double)G;
                int gy = node->grid_top
                             ? pat_grid_buscar_celda(node->grid_uy, node->grid_ny, my)
                             : -1;
                for (int i = 0; i < G; i++) {
                    double mx = bx0 + ((double)i + 0.5) * bw / (double)G;
                    int next_k = node->n_cmds - 1;
                    if (node->grid_top && gy >= 0) {
                        int gx = pat_grid_buscar_celda(node->grid_ux, node->grid_nx, mx);
                        if (gx >= 0) {
                            int16_t top = node->grid_top[(size_t)gy * (size_t)(node->grid_nx - 1) +
                                                         (size_t)gx];
                            if (top >= -1) next_k = (int)top;
                        }
                    }
                    double cr = 0.0, cg = 0.0, cb = 0.0, ca = 0.0;
                    double rem = 1.0;
                    for (int k = next_k; k >= 0; k--) {
                        const PatDagCmd *c = &node->cmds[k];
                        if (!pat_cmd_contiene(c, mx, my)) continue;
                        if (c->tipo == PAT_CMD_FILL_SUBPAT_RECT ||
                            c->tipo == PAT_CMD_FILL_SUBPAT_POLY) {
                            const PatDagNode *sub = &nodes[c->sub_pat_idx];
                            cr += rem * (double)sub->avg_rgb[0];
                            cg += rem * (double)sub->avg_rgb[1];
                            cb += rem * (double)sub->avg_rgb[2];
                            ca += rem * (double)sub->avg_a;
                            if (sub->opaque) {
                                rem = 0.0;
                                break;
                            }
                            rem *= (1.0 - (double)sub->avg_a);
                            if (rem <= 1e-6) break;
                        } else {
                            cr += rem * (double)c->rgb[0];
                            cg += rem * (double)c->rgb[1];
                            cb += rem * (double)c->rgb[2];
                            ca += rem;
                            rem = 0.0;
                            break;
                        }
                    }
                    uint8_t *tp = tex + ((size_t)j * (size_t)G + (size_t)i) * 4u;
                    tp[0] = (uint8_t)(pat_clamp01(cr) * 255.0f + 0.5f);
                    tp[1] = (uint8_t)(pat_clamp01(cg) * 255.0f + 0.5f);
                    tp[2] = (uint8_t)(pat_clamp01(cb) * 255.0f + 0.5f);
                    tp[3] = (uint8_t)(pat_clamp01(ca) * 255.0f + 0.5f);
                }
            }
            node->cell_rgba = tex;
        }
    }

    double inv = 1.0 / period_area;
    node->avg_rgb[0] = pat_clamp01(sr * inv);
    node->avg_rgb[1] = pat_clamp01(sg * inv);
    node->avg_rgb[2] = pat_clamp01(sb * inv);
    node->avg_a = pat_clamp01(sa * inv);
    node->opaque = all_opaque && node->full_cell;
    uint8_t bin_a = 1u;
    for (int k = 0; k < node->n_cmds; k++) {
        const PatDagCmd *c = &node->cmds[k];
        if (c->tipo == PAT_CMD_FILL_SUBPAT_RECT || c->tipo == PAT_CMD_FILL_SUBPAT_POLY) {
            if (!nodes[c->sub_pat_idx].binary_alpha) {
                bin_a = 0u;
                break;
            }
        }
    }
    node->binary_alpha = bin_a;
    node->has_avg = 1;
}

static int pat_dag_obtener(DispositivoAnacleto *d, const PdfObj *obj, int profundidad);

static int pat_dag_emitir_relleno_rect(DispositivoAnacleto *d, const PatParseEstado *st,
                                      PatSubRect rect, PatDagCmd **cmds,
                                      int *n_cmds, int *cap_cmds) {
    if (!(rect.x1 > rect.x0 && rect.y1 > rect.y0)) return 1;
    PatDagCmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.x0 = rect.x0;
    cmd.y0 = rect.y0;
    cmd.x1 = rect.x1;
    cmd.y1 = rect.y1;
    if (st->fill_is_pat) {
        if (st->fill_pat_idx < 0 || st->fill_pat_idx >= d->n_pat_dag ||
            !d->pat_dag[st->fill_pat_idx].valid)
            return 0;
        Matriz sub_m = d->pat_dag[st->fill_pat_idx].matrix;
        Matriz sub_to_pat = matriz_mul(sub_m, st->ctm);
        if (!pat_matriz_inv_exacta(sub_to_pat, &cmd.pat_to_sub)) return 0;
        cmd.sub_scale = fmax(hypot(cmd.pat_to_sub.a, cmd.pat_to_sub.b),
                             hypot(cmd.pat_to_sub.c, cmd.pat_to_sub.d));
        if (!isfinite(cmd.sub_scale) || !(cmd.sub_scale > 0.0)) return 0;
        cmd.tipo = PAT_CMD_FILL_SUBPAT_RECT;
        cmd.sub_pat_idx = st->fill_pat_idx;
    } else {
        cmd.tipo = PAT_CMD_FILL_RECT;
        cmd.rgb[0] = st->fill_rgb[0];
        cmd.rgb[1] = st->fill_rgb[1];
        cmd.rgb[2] = st->fill_rgb[2];
    }
    return pat_cmd_agregar(cmds, n_cmds, cap_cmds, &cmd);
}

static int pat_dag_emitir_relleno_poly(DispositivoAnacleto *d, const PatParseEstado *st,
                                       const PatSubPoly *poly, int even_odd,
                                       PatDagCmd **cmds, int *n_cmds, int *cap_cmds) {
    if (!(poly->x1 > poly->x0 && poly->y1 > poly->y0)) return 1;
    PatDagCmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.x0 = poly->x0;
    cmd.y0 = poly->y0;
    cmd.x1 = poly->x1;
    cmd.y1 = poly->y1;
    if (poly->es_circulo) {
        if (st->fill_is_pat) return 0;  // círculo con subpatrón: caer a patron_pintar
        cmd.tipo = PAT_CMD_FILL_CIRCLE;
        cmd.cx = poly->cx;
        cmd.cy = poly->cy;
        cmd.rx = poly->rx;
        cmd.ry = poly->ry;
        cmd.rgb[0] = st->fill_rgb[0];
        cmd.rgb[1] = st->fill_rgb[1];
        cmd.rgb[2] = st->fill_rgb[2];
        return pat_cmd_agregar(cmds, n_cmds, cap_cmds, &cmd);
    }
    if (poly->n_pts < 3) return 1;
    Punto *pts = a_malloc((size_t)poly->n_pts * sizeof *pts);
    if (!pts) return 0;
    memcpy(pts, poly->pts, (size_t)poly->n_pts * sizeof *pts);
    cmd.pts = pts;
    cmd.n_pts = poly->n_pts;
    cmd.poly_par = even_odd ? 1 : 0;
    if (st->fill_is_pat) {
        if (st->fill_pat_idx < 0 || st->fill_pat_idx >= d->n_pat_dag ||
            !d->pat_dag[st->fill_pat_idx].valid) {
            free(pts);
            return 0;
        }
        Matriz sub_m = d->pat_dag[st->fill_pat_idx].matrix;
        Matriz sub_to_pat = matriz_mul(sub_m, st->ctm);
        if (!pat_matriz_inv_exacta(sub_to_pat, &cmd.pat_to_sub)) {
            free(pts);
            return 0;
        }
        cmd.sub_scale = fmax(hypot(cmd.pat_to_sub.a, cmd.pat_to_sub.b),
                             hypot(cmd.pat_to_sub.c, cmd.pat_to_sub.d));
        if (!isfinite(cmd.sub_scale) || !(cmd.sub_scale > 0.0)) {
            free(pts);
            return 0;
        }
        cmd.tipo = PAT_CMD_FILL_SUBPAT_POLY;
        cmd.sub_pat_idx = st->fill_pat_idx;
    } else {
        cmd.tipo = PAT_CMD_FILL_POLY;
        cmd.rgb[0] = st->fill_rgb[0];
        cmd.rgb[1] = st->fill_rgb[1];
        cmd.rgb[2] = st->fill_rgb[2];
    }
    if (!pat_cmd_agregar(cmds, n_cmds, cap_cmds, &cmd)) {
        free(pts);
        return 0;
    }
    return 1;
}

static int pat_dag_emitir_relleno(DispositivoAnacleto *d, const PatParseEstado *st,
                                  const PatParsePath *path, int even_odd,
                                  PatDagCmd **cmds, int *n_cmds, int *cap_cmds) {
    for (int i = 0; i < path->n_rects; i++) {
        if (!pat_dag_emitir_relleno_rect(d, st, path->rects[i], cmds, n_cmds, cap_cmds))
            return 0;
    }
    for (int i = 0; i < path->n_polys; i++) {
        if (!pat_dag_emitir_relleno_poly(d, st, &path->polys[i], even_odd,
                                         cmds, n_cmds, cap_cmds))
            return 0;
    }
    return 1;
}

static int pat_dag_emitir_trazo_rect(const PatParseEstado *st, PatSubRect rect,
                                     PatDagCmd **cmds, int *n_cmds, int *cap_cmds) {
    if (st->stroke_is_pat || !isfinite(st->lw) || st->lw <= 0.0) return 0;
    if (!rect.closed) return 0;
    if (!(rect.x1 > rect.x0 && rect.y1 > rect.y0)) return 0;
    double lw_x = st->lw * fabs(st->ctm.a);
    double lw_y = st->lw * fabs(st->ctm.d);
    if (!isfinite(lw_x) || !isfinite(lw_y) || lw_x <= 0.0 || lw_y <= 0.0) return 0;
    PatDagCmd cmd;
    memset(&cmd, 0, sizeof cmd);
    cmd.tipo = PAT_CMD_STROKE_RECT;
    cmd.x0 = rect.x0;
    cmd.y0 = rect.y0;
    cmd.x1 = rect.x1;
    cmd.y1 = rect.y1;
    cmd.lw_x = lw_x;
    cmd.lw_y = lw_y;
    cmd.rgb[0] = st->stroke_rgb[0];
    cmd.rgb[1] = st->stroke_rgb[1];
    cmd.rgb[2] = st->stroke_rgb[2];
    return pat_cmd_agregar(cmds, n_cmds, cap_cmds, &cmd);
}

static int pat_dag_emitir_trazo_poly(const PatParseEstado *st, const PatSubPoly *poly,
                                     PatDagCmd **cmds, int *n_cmds, int *cap_cmds) {
    // El evaluador DAG mide distancia al segmento (uniones redondas); caer al
    // rasterizador exacto para preservar uniones en inglete y bisel (mosaico_inglete).
    (void)st;
    (void)poly;
    (void)cmds;
    (void)n_cmds;
    (void)cap_cmds;
    return 0;
}

static int pat_dag_emitir_trazo(const PatParseEstado *st, const PatParsePath *path,
                                PatDagCmd **cmds, int *n_cmds, int *cap_cmds) {
    for (int i = 0; i < path->n_rects; i++) {
        if (!pat_dag_emitir_trazo_rect(st, path->rects[i], cmds, n_cmds, cap_cmds))
            return 0;
    }
    for (int i = 0; i < path->n_polys; i++) {
        if (!pat_dag_emitir_trazo_poly(st, &path->polys[i], cmds, n_cmds, cap_cmds))
            return 0;
    }
    return 1;
}

static int pat_dag_parsear(DispositivoAnacleto *d, const uint8_t *datos, size_t len,
                           const PdfObj *recursos, int profundidad,
                           PatDagCmd **out_cmds, int *out_n, int *out_cap) {
    const PdfObj *pat_dict = recursos ? pdf_dict_get(recursos, "Pattern") : NULL;
    PatParseEstado pila[PAT_DAG_MAX_DEPTH + 1];
    int sp = 0;
    memset(&pila[0], 0, sizeof pila[0]);
    pila[0].ctm = matriz_identidad();
    pila[0].lw = 1.0;
    pila[0].fill_cs = PAT_CS_GRAY;
    pila[0].stroke_cs = PAT_CS_GRAY;
    pila[0].fill_pat_idx = -1;

    PatParsePath path;
    memset(&path, 0, sizeof path);

    PatOperando ops[16];
    int n_ops = 0;

    PatDagCmd *cmds = NULL;
    int n_cmds = 0, cap_cmds = 0;

    size_t pos = 0;
    while (pos < len) {
        while (pos < len) {
            if (pat_es_espacio(datos[pos])) {
                pos++;
            } else if (datos[pos] == '%') {
                while (pos < len && datos[pos] != '\n' && datos[pos] != '\r') pos++;
            } else {
                break;
            }
        }
        if (pos >= len) break;

        unsigned char ch = datos[pos];
        if (ch == '/') {
            pos++;
            char nombre[64];
            size_t ni = 0;
            while (pos < len && !pat_es_espacio(datos[pos]) && !pat_es_delimitador(datos[pos])) {
                unsigned char c = datos[pos++];
                if (c == '#') {
                    if (pos + 2 > len) goto fallo;
                    int hi = pat_hex_val(datos[pos]);
                    int lo = pat_hex_val(datos[pos + 1]);
                    if (hi < 0 || lo < 0) goto fallo;
                    int dec = (hi << 4) | lo;
                    if (dec == 0) goto fallo;
                    c = (unsigned char)dec;
                    pos += 2;
                }
                if (ni >= 63) goto fallo;
                nombre[ni++] = (char)c;
            }
            if (ni == 0 || n_ops >= 16) goto fallo;
            nombre[ni] = '\0';
            ops[n_ops].tipo = PAT_OP_NAME;
            memcpy(ops[n_ops].nombre, nombre, ni + 1);
            n_ops++;
            continue;
        }
        if (ch == '[') {
            pos++;
            while (pos < len) {
                if (pat_es_espacio(datos[pos])) {
                    pos++;
                } else if (datos[pos] == '%') {
                    while (pos < len && datos[pos] != '\n' && datos[pos] != '\r') pos++;
                } else {
                    break;
                }
            }
            if (pos >= len || datos[pos] != ']' || n_ops >= 16) goto fallo;
            pos++;
            ops[n_ops].tipo = PAT_OP_EMPTY_ARRAY;
            ops[n_ops].num = 0.0;
            ops[n_ops].nombre[0] = '\0';
            n_ops++;
            continue;
        }
        if (pat_es_delimitador(ch)) goto fallo;

        size_t ini = pos;
        while (pos < len && !pat_es_espacio(datos[pos]) && !pat_es_delimitador(datos[pos]))
            pos++;
        size_t tlen = pos - ini;
        if (tlen == 0) goto fallo;

        double val = 0.0;
        if (pat_leer_num(datos + ini, tlen, &val)) {
            if (n_ops >= 16) goto fallo;
            ops[n_ops].tipo = PAT_OP_NUM;
            ops[n_ops].num = val;
            ops[n_ops].nombre[0] = '\0';
            n_ops++;
            continue;
        }

        if (tlen >= 16) goto fallo;
        char op[16];
        memcpy(op, datos + ini, tlen);
        op[tlen] = '\0';

        PatParseEstado *st = &pila[sp];

        if (strcmp(op, "q") == 0) {
            if (n_ops != 0 || sp >= PAT_DAG_MAX_DEPTH) goto fallo;
            pila[sp + 1] = pila[sp];
            sp++;
        } else if (strcmp(op, "Q") == 0) {
            if (n_ops != 0 || sp <= 0) goto fallo;
            sp--;
        } else if (strcmp(op, "cm") == 0) {
            if (n_ops != 6) goto fallo;
            for (int k = 0; k < 6; k++)
                if (ops[k].tipo != PAT_OP_NUM) goto fallo;
            Matriz m = {ops[0].num, ops[1].num, ops[2].num,
                        ops[3].num, ops[4].num, ops[5].num};
            if (!pat_matriz_alineada(m)) goto fallo;
            Matriz next = matriz_mul(m, st->ctm);
            if (!pat_matriz_alineada(next)) goto fallo;
            st->ctm = next;
        } else if (strcmp(op, "w") == 0) {
            if (n_ops != 1 || ops[0].tipo != PAT_OP_NUM) goto fallo;
            if (!isfinite(ops[0].num) || ops[0].num < 0.0) goto fallo;
            st->lw = ops[0].num;
        } else if (strcmp(op, "d") == 0) {
            if (n_ops != 2 || ops[0].tipo != PAT_OP_EMPTY_ARRAY ||
                ops[1].tipo != PAT_OP_NUM || !isfinite(ops[1].num))
                goto fallo;
        } else if (strcmp(op, "J") == 0) {
            if (n_ops != 1 || ops[0].tipo != PAT_OP_NUM) goto fallo;
            if (ops[0].num != 0.0 && ops[0].num != 1.0 && ops[0].num != 2.0) goto fallo;
        } else if (strcmp(op, "j") == 0) {
            if (n_ops != 1 || ops[0].tipo != PAT_OP_NUM || ops[0].num != 0.0) goto fallo;
        } else if (strcmp(op, "M") == 0) {
            if (n_ops != 1 || ops[0].tipo != PAT_OP_NUM ||
                !isfinite(ops[0].num) || ops[0].num < 1.41421356)
                goto fallo;
        } else if (strcmp(op, "g") == 0) {
            if (n_ops != 1 || ops[0].tipo != PAT_OP_NUM) goto fallo;
            float g = pat_clamp01(ops[0].num);
            st->fill_cs = PAT_CS_GRAY;
            st->fill_is_pat = 0;
            st->fill_pat_idx = -1;
            st->fill_rgb[0] = st->fill_rgb[1] = st->fill_rgb[2] = g;
        } else if (strcmp(op, "G") == 0) {
            if (n_ops != 1 || ops[0].tipo != PAT_OP_NUM) goto fallo;
            float g = pat_clamp01(ops[0].num);
            st->stroke_cs = PAT_CS_GRAY;
            st->stroke_is_pat = 0;
            st->stroke_rgb[0] = st->stroke_rgb[1] = st->stroke_rgb[2] = g;
        } else if (strcmp(op, "rg") == 0) {
            if (n_ops != 3 || ops[0].tipo != PAT_OP_NUM ||
                ops[1].tipo != PAT_OP_NUM || ops[2].tipo != PAT_OP_NUM)
                goto fallo;
            st->fill_cs = PAT_CS_RGB;
            st->fill_is_pat = 0;
            st->fill_pat_idx = -1;
            st->fill_rgb[0] = pat_clamp01(ops[0].num);
            st->fill_rgb[1] = pat_clamp01(ops[1].num);
            st->fill_rgb[2] = pat_clamp01(ops[2].num);
        } else if (strcmp(op, "RG") == 0) {
            if (n_ops != 3 || ops[0].tipo != PAT_OP_NUM ||
                ops[1].tipo != PAT_OP_NUM || ops[2].tipo != PAT_OP_NUM)
                goto fallo;
            st->stroke_cs = PAT_CS_RGB;
            st->stroke_is_pat = 0;
            st->stroke_rgb[0] = pat_clamp01(ops[0].num);
            st->stroke_rgb[1] = pat_clamp01(ops[1].num);
            st->stroke_rgb[2] = pat_clamp01(ops[2].num);
        } else if (strcmp(op, "cs") == 0) {
            if (n_ops != 1 || ops[0].tipo != PAT_OP_NAME) goto fallo;
            if (strcmp(ops[0].nombre, "DeviceRGB") == 0) {
                st->fill_cs = PAT_CS_RGB;
                st->fill_is_pat = 0;
                st->fill_pat_idx = -1;
                st->fill_rgb[0] = st->fill_rgb[1] = st->fill_rgb[2] = 0.0f;
            } else if (strcmp(ops[0].nombre, "DeviceGray") == 0) {
                st->fill_cs = PAT_CS_GRAY;
                st->fill_is_pat = 0;
                st->fill_pat_idx = -1;
                st->fill_rgb[0] = st->fill_rgb[1] = st->fill_rgb[2] = 0.0f;
            } else if (strcmp(ops[0].nombre, "Pattern") == 0) {
                st->fill_cs = PAT_CS_PAT;
                st->fill_is_pat = 0;
                st->fill_pat_idx = -1;
            } else {
                goto fallo;
            }
        } else if (strcmp(op, "CS") == 0) {
            if (n_ops != 1 || ops[0].tipo != PAT_OP_NAME) goto fallo;
            if (strcmp(ops[0].nombre, "DeviceRGB") == 0) {
                st->stroke_cs = PAT_CS_RGB;
                st->stroke_is_pat = 0;
                st->stroke_rgb[0] = st->stroke_rgb[1] = st->stroke_rgb[2] = 0.0f;
            } else if (strcmp(ops[0].nombre, "DeviceGray") == 0) {
                st->stroke_cs = PAT_CS_GRAY;
                st->stroke_is_pat = 0;
                st->stroke_rgb[0] = st->stroke_rgb[1] = st->stroke_rgb[2] = 0.0f;
            } else {
                goto fallo;
            }
        } else if (strcmp(op, "sc") == 0 || strcmp(op, "scn") == 0) {
            if (st->fill_cs == PAT_CS_PAT) {
                if (n_ops != 1 || ops[0].tipo != PAT_OP_NAME || !pat_dict) goto fallo;
                const PdfObj *sub_obj = resolver_en(d, pdf_dict_get(pat_dict, ops[0].nombre));
                if (!sub_obj) goto fallo;
                int sub_idx = pat_dag_obtener(d, sub_obj, profundidad + 1);
                if (sub_idx < 0 || !d->pat_dag[sub_idx].valid) goto fallo;
                st->fill_is_pat = 1;
                st->fill_pat_idx = sub_idx;
            } else if (st->fill_cs == PAT_CS_RGB) {
                if (n_ops != 3 || ops[0].tipo != PAT_OP_NUM ||
                    ops[1].tipo != PAT_OP_NUM || ops[2].tipo != PAT_OP_NUM)
                    goto fallo;
                st->fill_is_pat = 0;
                st->fill_pat_idx = -1;
                st->fill_rgb[0] = pat_clamp01(ops[0].num);
                st->fill_rgb[1] = pat_clamp01(ops[1].num);
                st->fill_rgb[2] = pat_clamp01(ops[2].num);
            } else {
                if (n_ops != 1 || ops[0].tipo != PAT_OP_NUM) goto fallo;
                float g = pat_clamp01(ops[0].num);
                st->fill_is_pat = 0;
                st->fill_pat_idx = -1;
                st->fill_rgb[0] = st->fill_rgb[1] = st->fill_rgb[2] = g;
            }
        } else if (strcmp(op, "SC") == 0 || strcmp(op, "SCN") == 0) {
            if (st->stroke_cs == PAT_CS_RGB) {
                if (n_ops != 3 || ops[0].tipo != PAT_OP_NUM ||
                    ops[1].tipo != PAT_OP_NUM || ops[2].tipo != PAT_OP_NUM)
                    goto fallo;
                st->stroke_is_pat = 0;
                st->stroke_rgb[0] = pat_clamp01(ops[0].num);
                st->stroke_rgb[1] = pat_clamp01(ops[1].num);
                st->stroke_rgb[2] = pat_clamp01(ops[2].num);
            } else if (st->stroke_cs == PAT_CS_GRAY) {
                if (n_ops != 1 || ops[0].tipo != PAT_OP_NUM) goto fallo;
                float g = pat_clamp01(ops[0].num);
                st->stroke_is_pat = 0;
                st->stroke_rgb[0] = st->stroke_rgb[1] = st->stroke_rgb[2] = g;
            } else {
                goto fallo;
            }
        } else if (strcmp(op, "re") == 0) {
            if (n_ops != 4) goto fallo;
            if (path.n_pts > 0 && !pat_path_cerrar_actual(&path, st->ctm)) goto fallo;
            for (int k = 0; k < 4; k++)
                if (ops[k].tipo != PAT_OP_NUM) goto fallo;
            double x = ops[0].num, y = ops[1].num, rw = ops[2].num, rh = ops[3].num;
            if (!isfinite(x + rw) || !isfinite(y + rh)) goto fallo;
            Punto a = matriz_aplica(st->ctm, (Punto){x, y});
            Punto b = matriz_aplica(st->ctm, (Punto){x + rw, y + rh});
            if (!isfinite(a.x) || !isfinite(a.y) || !isfinite(b.x) || !isfinite(b.y))
                goto fallo;
            if (path.n_rects >= 64) goto fallo;
            path.rects[path.n_rects++] = (PatSubRect){
                fmin(a.x, b.x), fmin(a.y, b.y), fmax(a.x, b.x), fmax(a.y, b.y), 1};
        } else if (strcmp(op, "m") == 0) {
            if (n_ops != 2 || ops[0].tipo != PAT_OP_NUM || ops[1].tipo != PAT_OP_NUM)
                goto fallo;
            if (!pat_path_cerrar_actual(&path, st->ctm)) goto fallo;
            path.pts[0] = (Punto){ops[0].num, ops[1].num};
            path.n_pts = 1;
            path.closed = 0;
            path.solo_curvas = 1;
            path.n_curvas = 0;
        } else if (strcmp(op, "l") == 0) {
            if (n_ops != 2 || ops[0].tipo != PAT_OP_NUM || ops[1].tipo != PAT_OP_NUM)
                goto fallo;
            if (path.n_pts < 1 || path.n_pts >= 64 || path.closed) goto fallo;
            path.solo_curvas = 0;
            path.pts[path.n_pts++] = (Punto){ops[0].num, ops[1].num};
        } else if (strcmp(op, "c") == 0) {
            if (n_ops != 6) goto fallo;
            for (int k = 0; k < 6; k++)
                if (ops[k].tipo != PAT_OP_NUM) goto fallo;
            if (path.n_pts < 1 || path.closed) goto fallo;
            Punto p0 = path.pts[path.n_pts - 1];
            Punto c1 = {ops[0].num, ops[1].num};
            Punto c2 = {ops[2].num, ops[3].num};
            Punto p3 = {ops[4].num, ops[5].num};
            if (path.solo_curvas && path.n_curvas < 4) {
                path.c_p0[path.n_curvas] = p0;
                path.c_c1[path.n_curvas] = c1;
                path.c_c2[path.n_curvas] = c2;
                path.c_p3[path.n_curvas] = p3;
                path.n_curvas++;
            } else {
                path.solo_curvas = 0;
            }
            // Aplanar la cúbica en 8 tramos para el caso general de polígono.
            const int SEG = 8;
            if (path.n_pts + SEG > 64) goto fallo;
            for (int s = 1; s <= SEG; s++) {
                double t = (double)s / (double)SEG;
                double it = 1.0 - t;
                double b0 = it * it * it;
                double b1 = 3.0 * it * it * t;
                double b2 = 3.0 * it * t * t;
                double b3 = t * t * t;
                path.pts[path.n_pts++] = (Punto){
                    b0 * p0.x + b1 * c1.x + b2 * c2.x + b3 * p3.x,
                    b0 * p0.y + b1 * c1.y + b2 * c2.y + b3 * p3.y,
                };
            }
        } else if (strcmp(op, "h") == 0) {
            if (n_ops != 0 || path.n_pts < 3) goto fallo;
            path.closed = 1;
            if (!pat_path_cerrar_actual(&path, st->ctm)) goto fallo;
        } else if (strcmp(op, "f") == 0 || strcmp(op, "F") == 0 || strcmp(op, "f*") == 0) {
            if (n_ops != 0) goto fallo;
            int even_odd = (op[1] == '*');
            if (!pat_path_cerrar_actual(&path, st->ctm)) goto fallo;
            if (even_odd && path.n_rects > 1 && pat_path_rects_solapan(&path))
                goto fallo;
            // Subcaminos múltiples con polígonos que se solapan pueden crear agujeros
            // tanto en par-impar como en no-cero (p. ej. mosaico_agujero): usar rasterizador exacto.
            if (path.n_polys > 0 && (path.n_rects > 0 || path.n_polys > 1) &&
                pat_path_subcaminos_solapan(&path))
                goto fallo;
            if (!pat_dag_emitir_relleno(d, st, &path, even_odd, &cmds, &n_cmds, &cap_cmds))
                goto fallo;
            memset(&path, 0, sizeof path);
        } else if (strcmp(op, "S") == 0 || strcmp(op, "s") == 0) {
            if (n_ops != 0) goto fallo;
            int force_close = (op[0] == 's');
            if (force_close && path.n_pts > 0) path.closed = 1;
            if (!pat_path_cerrar_actual(&path, st->ctm)) goto fallo;
            if (!pat_dag_emitir_trazo(st, &path, &cmds, &n_cmds, &cap_cmds))
                goto fallo;
            memset(&path, 0, sizeof path);
        } else if (strcmp(op, "B") == 0 || strcmp(op, "B*") == 0 ||
                   strcmp(op, "b") == 0 || strcmp(op, "b*") == 0) {
            if (n_ops != 0) goto fallo;
            int force_close = (op[0] == 'b');
            int even_odd = (strcmp(op, "B*") == 0 || strcmp(op, "b*") == 0);
            if (force_close && path.n_pts > 0) path.closed = 1;
            if (!pat_path_cerrar_actual(&path, st->ctm)) goto fallo;
            if (even_odd && path.n_rects > 1 && pat_path_rects_solapan(&path))
                goto fallo;
            if (path.n_polys > 0 && (path.n_rects > 0 || path.n_polys > 1) &&
                pat_path_subcaminos_solapan(&path))
                goto fallo;
            if (!pat_dag_emitir_relleno(d, st, &path, even_odd, &cmds, &n_cmds, &cap_cmds))
                goto fallo;
            if (!pat_dag_emitir_trazo(st, &path, &cmds, &n_cmds, &cap_cmds))
                goto fallo;
            memset(&path, 0, sizeof path);
        } else if (strcmp(op, "n") == 0) {
            if (n_ops != 0) goto fallo;
            memset(&path, 0, sizeof path);
        } else {
            goto fallo;
        }
        n_ops = 0;
    }

    if (n_ops != 0 || sp != 0) goto fallo;
    *out_cmds = cmds;
    *out_n = n_cmds;
    *out_cap = cap_cmds;
    return 1;

fallo:
    pat_dag_cmds_liberar(cmds, n_cmds);
    return 0;
}

static int pat_dag_obtener(DispositivoAnacleto *d, const PdfObj *obj, int profundidad) {
    if (!d || !obj || profundidad > PAT_DAG_MAX_DEPTH) return -1;
    for (int i = 0; i < d->n_pat_dag; i++) {
        if (d->pat_dag[i].objeto == obj) {
            if (d->pat_dag[i].parsing) return -1;  // ciclo
            return d->pat_dag[i].valid ? i : -1;
        }
    }
    if (d->n_pat_dag >= PAT_DAG_MAX_NODES) return -1;
    if (d->n_pat_dag == d->cap_pat_dag) {
        int nc = d->cap_pat_dag ? d->cap_pat_dag * 2 : 16;
        if (nc > PAT_DAG_MAX_NODES) nc = PAT_DAG_MAX_NODES;
        PatDagNode *p = a_realloc(d->pat_dag, (size_t)nc * sizeof *p);
        if (!p) return -1;
        d->pat_dag = p;
        d->cap_pat_dag = nc;
    }
    int idx = d->n_pat_dag++;
    PatDagNode *node = &d->pat_dag[idx];
    memset(node, 0, sizeof *node);
    node->objeto = obj;
    node->valid = 0;
    node->parsing = 1;

    if (pdf_tipo(obj) != PDF_STREAM) goto invalido;
    if (pdf_num(pdf_dict_get(obj, "PatternType"), 0.0) != 1.0) goto invalido;
    if (pdf_num(pdf_dict_get(obj, "PaintType"), 0.0) != 1.0) goto invalido;

    Rect bbox;
    if (!rect_de_array(pdf_dict_get(obj, "BBox"), &bbox) ||
        !rect_finito(bbox) || !(bbox.x1 > bbox.x0 && bbox.y1 > bbox.y0))
        goto invalido;

    const PdfObj *xo = pdf_dict_get(obj, "XStep");
    const PdfObj *yo = pdf_dict_get(obj, "YStep");
    if (!xo || !yo) goto invalido;
    double xstep = fabs(pdf_num(xo, 0.0));
    double ystep = fabs(pdf_num(yo, 0.0));
    if (!isfinite(xstep) || !isfinite(ystep) || !(xstep > 1e-12) || !(ystep > 1e-12))
        goto invalido;

    double bw = bbox.x1 - bbox.x0, bh = bbox.y1 - bbox.y0;
    if (bw > xstep * (1.0 + 1e-9) || bh > ystep * (1.0 + 1e-9)) goto invalido;

    Matriz mat = matriz_de_array(pdf_dict_get(obj, "Matrix"));
    Matriz inv_tmp;
    if (!pat_matriz_inv_exacta(mat, &inv_tmp)) goto invalido;
    (void)inv_tmp;

    size_t len = 0;
    uint8_t *datos = pdf_stream(obj, &len);
    if (!datos && len > 0) goto invalido;

    PatDagCmd *cmds = NULL;
    int n_cmds = 0, cap_cmds = 0;
    int ok = pat_dag_parsear(d, datos ? datos : (const uint8_t *)"", len,
                             pdf_dict_get(obj, "Resources"), profundidad,
                             &cmds, &n_cmds, &cap_cmds);
    free(datos);
    if (!ok) goto invalido;

    // Reindexar: pat_dag_parsear puede haber realojado d->pat_dag.
    node = &d->pat_dag[idx];
    node->bbox = bbox;
    node->xstep = xstep;
    node->ystep = ystep;
    node->full_cell = (bw >= xstep * (1.0 - 1e-9) && bh >= ystep * (1.0 - 1e-9));
    node->matrix = mat;
    node->cmds = cmds;
    node->n_cmds = n_cmds;
    node->cap_cmds = cap_cmds;
    pat_dag_calcular_media(d->pat_dag, idx);
    node->valid = 1;
    node->parsing = 0;
    return idx;

invalido:
    d->pat_dag[idx].valid = 0;
    d->pat_dag[idx].parsing = 0;
    return -1;
}

static inline int pat_dag_plegar(const PatDagNode *node, double px, double py,
                                 double *olx, double *oly) {
    double ox = floor((px - node->bbox.x0) / node->xstep);
    double oy = floor((py - node->bbox.y0) / node->ystep);
    if (!isfinite(ox) || !isfinite(oy)) return 0;
    double lx = px - ox * node->xstep;
    double ly = py - oy * node->ystep;
    if (lx < node->bbox.x0) lx += node->xstep;
    else if (lx >= node->bbox.x0 + node->xstep) lx -= node->xstep;
    if (ly < node->bbox.y0) ly += node->ystep;
    else if (ly >= node->bbox.y0 + node->ystep) ly -= node->ystep;
    if (!isfinite(lx) || !isfinite(ly)) return 0;
    *olx = lx;
    *oly = ly;
    return 1;
}

typedef struct {
    int node_idx;
    double lx, ly;
    double sx, sy;
    int next_cmd;
    int memo_slot;
    int memo_valido;
    float cr, cg, cb, ca;
    float rem;
} PatEvalFrame;

typedef struct {
    uint32_t gen;
    int node_idx;
    uint64_t lx_b, ly_b, sx_b, sy_b;
    float r, g, b, a;
} PatEvalMemo;

#define PAT_EVAL_MEMO_CAP 256u
#define PAT_EVAL_MAX_PASOS 4096

typedef struct {
    PatEvalMemo slots[PAT_EVAL_MEMO_CAP];
    uint32_t gen;
} PatEvalMemoBuf;

static void pat_dag_eval_punto(const PatDagNode *nodes, int n_nodes,
                               int root_idx, double root_px, double root_py,
                               double root_sx, double root_sy,
                               PatEvalMemoBuf *mb, float out_rgba[4]) {
    PatEvalFrame st[PAT_DAG_MAX_DEPTH + 1];
    PatEvalMemo *memo = mb->slots;
    uint32_t gen = ++mb->gen;
    if (gen == 0u) {
        memset(mb->slots, 0, sizeof mb->slots);
        gen = mb->gen = 1u;
    }
    int sp = 0;
    int pasos = 0;
    int cur_idx = root_idx;
    double cur_px = root_px, cur_py = root_py;
    double cur_sx = root_sx, cur_sy = root_sy;
    int tiene_ret = 0;
    float ret_r = 0.0f, ret_g = 0.0f, ret_b = 0.0f, ret_a = 0.0f;

    for (;;) {
        if (!tiene_ret) {
            if (cur_idx < 0 || cur_idx >= n_nodes) {
                ret_r = ret_g = ret_b = ret_a = 0.0f;
                tiene_ret = 1;
            } else {
                const PatDagNode *node = &nodes[cur_idx];
                // Solo promediar cuando AMBOS ejes son subpíxel: un mosaico
                // estrecho pero alto (mosaico_estrecho) conserva sus bandas.
                if ((6.0 * node->xstep < cur_sx && 6.0 * node->ystep < cur_sy) ||
                    pasos++ >= PAT_EVAL_MAX_PASOS) {
                    ret_r = node->avg_rgb[0];
                    ret_g = node->avg_rgb[1];
                    ret_b = node->avg_rgb[2];
                    ret_a = node->avg_a;
                    tiene_ret = 1;
                } else {
                    double lx, ly;
                    if (!pat_dag_plegar(node, cur_px, cur_py, &lx, &ly) ||
                        (!node->full_cell && (lx > node->bbox.x1 || ly > node->bbox.y1))) {
                        ret_r = ret_g = ret_b = ret_a = 0.0f;
                        tiene_ret = 1;
                    } else if (node->cell_rgba &&
                               cur_sx > node->leaf_scale_umbral &&
                               cur_sy > node->leaf_scale_umbral) {
                        double bw = node->bbox.x1 - node->bbox.x0;
                        double bh = node->bbox.y1 - node->bbox.y0;
                        int gx = (int)floor((lx - node->bbox.x0) * (64.0 / bw));
                        int gy = (int)floor((ly - node->bbox.y0) * (64.0 / bh));
                        if (gx < 0) gx = 0;
                        else if (gx > 63) gx = 63;
                        if (gy < 0) gy = 0;
                        else if (gy > 63) gy = 63;
                        const uint8_t *cp =
                            node->cell_rgba + ((size_t)gy * 64u + (size_t)gx) * 4u;
                        ret_r = (float)cp[0] * (1.0f / 255.0f);
                        ret_g = (float)cp[1] * (1.0f / 255.0f);
                        ret_b = (float)cp[2] * (1.0f / 255.0f);
                        ret_a = (float)cp[3] * (1.0f / 255.0f);
                        tiene_ret = 1;
                    } else {
                        uint64_t lx_b = bits_double(lx), ly_b = bits_double(ly);
                        uint64_t sx_b = bits_double(cur_sx), sy_b = bits_double(cur_sy);
                        uint64_t mh = UINT64_C(1469598103934665603);
                        mh = clave_mezcla(mh, (uint64_t)(unsigned)cur_idx);
                        mh = clave_mezcla(mh, lx_b);
                        mh = clave_mezcla(mh, ly_b);
                        mh = clave_mezcla(mh, sx_b);
                        mh = clave_mezcla(mh, sy_b);
                        int mslot = (int)(mh & (PAT_EVAL_MEMO_CAP - 1u));
                        const PatEvalMemo *me = &memo[mslot];
                        if (me->gen == gen && me->node_idx == cur_idx &&
                            me->lx_b == lx_b && me->ly_b == ly_b &&
                            me->sx_b == sx_b && me->sy_b == sy_b) {
                            ret_r = me->r;
                            ret_g = me->g;
                            ret_b = me->b;
                            ret_a = me->a;
                            tiene_ret = 1;
                        } else {
                            PatEvalFrame *f = &st[sp++];
                            f->node_idx = cur_idx;
                            f->lx = lx;
                            f->ly = ly;
                            f->sx = cur_sx;
                            f->sy = cur_sy;
                            f->memo_slot = mslot;
                            f->memo_valido = 1;
                            int next_cmd = node->n_cmds - 1;
                            if (node->grid_top) {
                                int gx = pat_grid_buscar_celda(node->grid_ux, node->grid_nx, lx);
                                int gy = pat_grid_buscar_celda(node->grid_uy, node->grid_ny, ly);
                                if (gx >= 0 && gy >= 0 &&
                                    lx > node->grid_ux[gx] && lx < node->grid_ux[gx + 1] &&
                                    ly > node->grid_uy[gy] && ly < node->grid_uy[gy + 1]) {
                                    int16_t top = node->grid_top[(size_t)gy * (size_t)(node->grid_nx - 1) +
                                                                 (size_t)gx];
                                    if (top >= -1) next_cmd = (int)top;
                                }
                            }
                            f->next_cmd = next_cmd;
                            f->cr = f->cg = f->cb = f->ca = 0.0f;
                            f->rem = 1.0f;
                        }
                    }
                }
            }
        }

        if (tiene_ret) {
            if (sp == 0) {
                out_rgba[0] = ret_r;
                out_rgba[1] = ret_g;
                out_rgba[2] = ret_b;
                out_rgba[3] = ret_a;
                return;
            }
            PatEvalFrame *par = &st[sp - 1];
            par->cr += par->rem * ret_r;
            par->cg += par->rem * ret_g;
            par->cb += par->rem * ret_b;
            par->ca += par->rem * ret_a;
            par->rem *= (1.0f - ret_a);
            if (par->rem <= 1e-4f) {
                ret_r = par->cr;
                ret_g = par->cg;
                ret_b = par->cb;
                ret_a = par->ca;
                if (par->memo_valido) {
                    PatEvalMemo *me = &memo[par->memo_slot];
                    me->gen = gen;
                    me->node_idx = par->node_idx;
                    me->lx_b = bits_double(par->lx);
                    me->ly_b = bits_double(par->ly);
                    me->sx_b = bits_double(par->sx);
                    me->sy_b = bits_double(par->sy);
                    me->r = ret_r; me->g = ret_g; me->b = ret_b; me->a = ret_a;
                }
                sp--;
                tiene_ret = 1;
                continue;
            }
            tiene_ret = 0;
        }

        PatEvalFrame *f = &st[sp - 1];
        const PatDagNode *node = &nodes[f->node_idx];
        int bajo = 0;
        while (f->next_cmd >= 0) {
            const PatDagCmd *c = &node->cmds[f->next_cmd--];
            if (!pat_cmd_contiene(c, f->lx, f->ly)) continue;
            if (c->tipo == PAT_CMD_FILL_SUBPAT_RECT || c->tipo == PAT_CMD_FILL_SUBPAT_POLY) {
                const PatDagNode *sub = &nodes[c->sub_pat_idx];
                double ssx = f->sx * c->sub_scale;
                double ssy = f->sy * c->sub_scale;
                if (sp >= PAT_DAG_MAX_DEPTH ||
                    !isfinite(ssx) || !(ssx > 0.0) ||
                    !isfinite(ssy) || !(ssy > 0.0) ||
                    (6.0 * sub->xstep < ssx && 6.0 * sub->ystep < ssy)) {
                    f->cr += f->rem * sub->avg_rgb[0];
                    f->cg += f->rem * sub->avg_rgb[1];
                    f->cb += f->rem * sub->avg_rgb[2];
                    f->ca += f->rem * sub->avg_a;
                    if (sub->opaque) {
                        f->rem = 0.0f;
                        break;
                    }
                    f->rem *= (1.0f - sub->avg_a);
                    if (f->rem <= 1e-4f) break;
                    continue;
                }
                double spx = fma(c->pat_to_sub.a, f->lx,
                                 fma(c->pat_to_sub.c, f->ly, c->pat_to_sub.e));
                double spy = fma(c->pat_to_sub.b, f->lx,
                                 fma(c->pat_to_sub.d, f->ly, c->pat_to_sub.f));
                if (!isfinite(spx) || !isfinite(spy)) {
                    f->cr += f->rem * sub->avg_rgb[0];
                    f->cg += f->rem * sub->avg_rgb[1];
                    f->cb += f->rem * sub->avg_rgb[2];
                    f->ca += f->rem * sub->avg_a;
                    f->rem *= (1.0f - sub->avg_a);
                    if (f->rem <= 1e-4f) break;
                    continue;
                }
                cur_idx = c->sub_pat_idx;
                cur_px = spx;
                cur_py = spy;
                cur_sx = ssx;
                cur_sy = ssy;
                bajo = 1;
                break;
            }
            f->cr += f->rem * c->rgb[0];
            f->cg += f->rem * c->rgb[1];
            f->cb += f->rem * c->rgb[2];
            f->ca += f->rem;
            f->rem = 0.0f;
            break;
        }
        if (bajo) continue;
        ret_r = f->cr;
        ret_g = f->cg;
        ret_b = f->cb;
        ret_a = f->ca;
        if (f->memo_valido) {
            PatEvalMemo *me = &memo[f->memo_slot];
            me->gen = gen;
            me->node_idx = f->node_idx;
            me->lx_b = bits_double(f->lx);
            me->ly_b = bits_double(f->ly);
            me->sx_b = bits_double(f->sx);
            me->sy_b = bits_double(f->sy);
            me->r = ret_r; me->g = ret_g; me->b = ret_b; me->a = ret_a;
        }
        sp--;
        tiene_ret = 1;
    }
}

typedef struct {
    const PatDagNode *nodes;
    int n_nodes;
    int root_idx;
    Matriz inv;
    uint8_t *dst;
    int dst_paso;
    int ix0, iy0, ix1, iy1;
    Rect dst_area;
    int hay_hueco;
    Rect dst_hueco;
    float opacidad;
    int band_rows;
} PatDagTarea;

static void pat_dag_fill_tile(const PatDagTarea *t, int x0, int y0, int x1, int y1,
                              float r, float g, float b, float a) {
    float aa = a * t->opacidad;
    if (aa <= 0.0f) return;
    r *= t->opacidad;
    g *= t->opacidad;
    b *= t->opacidad;
    if (r < 0.0f) r = 0.0f;
    else if (r > 1.0f) r = 1.0f;
    if (g < 0.0f) g = 0.0f;
    else if (g > 1.0f) g = 1.0f;
    if (b < 0.0f) b = 0.0f;
    else if (b > 1.0f) b = 1.0f;
    if (aa < 0.0f) aa = 0.0f;
    else if (aa > 1.0f) aa = 1.0f;
    if (aa >= 0.999f) {
        uint8_t rb = (uint8_t)(r * 255.0f + 0.5f);
        uint8_t gb = (uint8_t)(g * 255.0f + 0.5f);
        uint8_t bb = (uint8_t)(b * 255.0f + 0.5f);
        uint32_t col = (uint32_t)rb | ((uint32_t)gb << 8) |
                       ((uint32_t)bb << 16) | 0xFF000000u;
        for (int y = y0; y < y1; y++) {
            uint8_t *row = t->dst + (size_t)y * (size_t)t->dst_paso;
            for (int x = x0; x < x1; x++) {
                memcpy(row + (size_t)x * 4u, &col, 4);
            }
        }
        return;
    }
    for (int y = y0; y < y1; y++) {
        uint8_t *row = t->dst + (size_t)y * (size_t)t->dst_paso;
        for (int x = x0; x < x1; x++) {
            uint8_t *px = row + (size_t)x * 4u;
            float ic = 1.0f - aa;
            float ro = r * 255.0f + ic * (float)px[0] + 0.5f;
            float go = g * 255.0f + ic * (float)px[1] + 0.5f;
            float bo = b * 255.0f + ic * (float)px[2] + 0.5f;
            float ao = aa * 255.0f + ic * (float)px[3] + 0.5f;
            px[0] = (uint8_t)(ro > 255.0f ? 255.0f : ro);
            px[1] = (uint8_t)(go > 255.0f ? 255.0f : go);
            px[2] = (uint8_t)(bo > 255.0f ? 255.0f : bo);
            px[3] = (uint8_t)(ao > 255.0f ? 255.0f : ao);
        }
    }
}

static void pat_dag_eval_tile(const PatDagTarea *t, int cur_idx, Matriz cur_m,
                              double cur_sx, double cur_sy, int x0, int y0, int x1, int y1,
                              int depth, PatEvalMemoBuf *mb) {
    for (; depth < PAT_DAG_MAX_DEPTH; depth++) {
        if (cur_idx < 0 || cur_idx >= t->n_nodes) return;
        if (!isfinite(cur_sx) || !(cur_sx > 0.0) ||
            !isfinite(cur_sy) || !(cur_sy > 0.0) || !pat_matriz_finita(cur_m))
            return;
        const PatDagNode *node = &t->nodes[cur_idx];
        if (6.0 * node->xstep < cur_sx && 6.0 * node->ystep < cur_sy) {
            pat_dag_fill_tile(t, x0, y0, x1, y1, node->avg_rgb[0], node->avg_rgb[1],
                              node->avg_rgb[2], node->avg_a);
            return;
        }
        double qx0, qy0, qx1, qy1, qx2, qy2, qx3, qy3;
        pat_aplicar_fma(cur_m, (double)x0, (double)y0, &qx0, &qy0);
        pat_aplicar_fma(cur_m, (double)x1, (double)y0, &qx1, &qy1);
        pat_aplicar_fma(cur_m, (double)x1, (double)y1, &qx2, &qy2);
        pat_aplicar_fma(cur_m, (double)x0, (double)y1, &qx3, &qy3);
        if (!isfinite(qx0) || !isfinite(qy0) || !isfinite(qx1) || !isfinite(qy1) ||
            !isfinite(qx2) || !isfinite(qy2) || !isfinite(qx3) || !isfinite(qy3))
            break;
        double minx = qx0, maxx = qx0, miny = qy0, maxy = qy0;
        if (qx1 < minx) minx = qx1;
        if (qx1 > maxx) maxx = qx1;
        if (qy1 < miny) miny = qy1;
        if (qy1 > maxy) maxy = qy1;
        if (qx2 < minx) minx = qx2;
        if (qx2 > maxx) maxx = qx2;
        if (qy2 < miny) miny = qy2;
        if (qy2 > maxy) maxy = qy2;
        if (qx3 < minx) minx = qx3;
        if (qx3 > maxx) maxx = qx3;
        if (qy3 < miny) miny = qy3;
        if (qy3 > maxy) maxy = qy3;
        double cx0 = floor((minx - node->bbox.x0) / node->xstep);
        double cx1 = floor((maxx - node->bbox.x0) / node->xstep);
        double cy0 = floor((miny - node->bbox.y0) / node->ystep);
        double cy1 = floor((maxy - node->bbox.y0) / node->ystep);
        if (!isfinite(cx0) || !isfinite(cx1) || !isfinite(cy0) || !isfinite(cy1) ||
            cx0 != cx1 || cy0 != cy1 || fabs(cx0) >= 1e15 || fabs(cy0) >= 1e15)
            break;
        double u0 = minx - cx0 * node->xstep;
        double u1 = maxx - cx0 * node->xstep;
        double v0 = miny - cy0 * node->ystep;
        double v1 = maxy - cy0 * node->ystep;
        if (!node->full_cell) {
            if (u0 >= node->bbox.x1 || u1 <= node->bbox.x0 ||
                v0 >= node->bbox.y1 || v1 <= node->bbox.y0)
                return;
            if (u0 < node->bbox.x0 || u1 > node->bbox.x1 ||
                v0 < node->bbox.y0 || v1 > node->bbox.y1)
                break;
        }
        int hit = -1;
        int solid_cover = 0;
        int used_grid = 0;
        if (node->grid_top && node->grid_ux && node->grid_uy &&
            node->grid_nx >= 2 && node->grid_ny >= 2 && u0 < u1 && v0 < v1) {
            int gx = pat_grid_buscar_celda(node->grid_ux, node->grid_nx, u0);
            int gy = pat_grid_buscar_celda(node->grid_uy, node->grid_ny, v0);
            if (gx >= 0 && gy >= 0 &&
                u0 >= node->grid_ux[gx] && u1 <= node->grid_ux[gx + 1] &&
                v0 >= node->grid_uy[gy] && v1 <= node->grid_uy[gy + 1]) {
                int16_t top = node->grid_top[(size_t)gy * (size_t)(node->grid_nx - 1) +
                                             (size_t)gx];
                if (top >= -1) {
                    hit = (int)top;
                    solid_cover = (top >= 0);
                    used_grid = 1;
                }
            }
        }
        if (!used_grid && node->cmds) {
            for (int k = node->n_cmds - 1; k >= 0; k--) {
                const PatDagCmd *c = &node->cmds[k];
                if (!pat_cmd_interseca_rect(c, u0, v0, u1, v1)) continue;
                hit = k;
                if (pat_cmd_contiene_rect(c, u0, v0, u1, v1)) solid_cover = 1;
                break;
            }
        }
        if (hit < 0) return;
        if (!solid_cover) break;
        if (!node->cmds || hit >= node->n_cmds) break;
        const PatDagCmd *c = &node->cmds[hit];
        if (c->tipo != PAT_CMD_FILL_SUBPAT_RECT && c->tipo != PAT_CMD_FILL_SUBPAT_POLY) {
            pat_dag_fill_tile(t, x0, y0, x1, y1, c->rgb[0], c->rgb[1], c->rgb[2], 1.0f);
            return;
        }
        if (c->sub_pat_idx < 0 || c->sub_pat_idx >= t->n_nodes) break;
        const PatDagNode *sub = &t->nodes[c->sub_pat_idx];
        if (!sub->opaque) {
            if (!sub->binary_alpha || !node->cmds) break;
            int idemp = 1;
            for (int k = 0; k < hit; k++) {
                const PatDagCmd *ck = &node->cmds[k];
                if (!pat_cmd_interseca_rect(ck, u0, v0, u1, v1)) continue;
                if ((ck->tipo != PAT_CMD_FILL_SUBPAT_RECT &&
                     ck->tipo != PAT_CMD_FILL_SUBPAT_POLY) ||
                    ck->sub_pat_idx != c->sub_pat_idx ||
                    !matriz_exacta_igual(ck->pat_to_sub, c->pat_to_sub) ||
                    !pat_cmd_contiene_rect(ck, u0, v0, u1, v1)) {
                    idemp = 0;
                    break;
                }
            }
            if (!idemp) break;
        }
        double ssx = cur_sx * c->sub_scale;
        double ssy = cur_sy * c->sub_scale;
        if (!isfinite(ssx) || !(ssx > 0.0) || !isfinite(ssy) || !(ssy > 0.0) ||
            (6.0 * sub->xstep < ssx && 6.0 * sub->ystep < ssy)) {
            pat_dag_fill_tile(t, x0, y0, x1, y1, sub->avg_rgb[0], sub->avg_rgb[1],
                              sub->avg_rgb[2], sub->avg_a);
            return;
        }
        Matriz cur_m_shifted = cur_m;
        cur_m_shifted.e -= cx0 * node->xstep;
        cur_m_shifted.f -= cy0 * node->ystep;
        Matriz next_m = matriz_mul(cur_m_shifted, c->pat_to_sub);
        double nrm = pat_matriz_norma_lin(next_m);
        if (!pat_matriz_finita(next_m) || !isfinite(nrm) || !(nrm > 0.0)) break;
        cur_m = next_m;
        cur_sx = hypot(next_m.a, next_m.c);
        cur_sy = hypot(next_m.b, next_m.d);
        cur_idx = c->sub_pat_idx;
    }
    if (depth >= PAT_DAG_MAX_DEPTH) {
        if (cur_idx < 0 || cur_idx >= t->n_nodes) return;
        const PatDagNode *node = &t->nodes[cur_idx];
        pat_dag_fill_tile(t, x0, y0, x1, y1, node->avg_rgb[0], node->avg_rgb[1],
                          node->avg_rgb[2], node->avg_a);
        return;
    }
    int tw = x1 - x0, th = y1 - y0;
    if (tw > 1 || th > 1) {
        int mx = tw > 1 ? x0 + tw / 2 : x1;
        int my = th > 1 ? y0 + th / 2 : y1;
        if (mx > x0 && my > y0)
            pat_dag_eval_tile(t, cur_idx, cur_m, cur_sx, cur_sy, x0, y0, mx, my, depth, mb);
        if (mx < x1 && my > y0)
            pat_dag_eval_tile(t, cur_idx, cur_m, cur_sx, cur_sy, mx, y0, x1, my, depth, mb);
        if (mx > x0 && my < y1)
            pat_dag_eval_tile(t, cur_idx, cur_m, cur_sx, cur_sy, x0, my, mx, y1, depth, mb);
        if (mx < x1 && my < y1)
            pat_dag_eval_tile(t, cur_idx, cur_m, cur_sx, cur_sy, mx, my, x1, y1, depth, mb);
        return;
    }
    const PatDagNode *cn = (cur_idx >= 0 && cur_idx < t->n_nodes) ? &t->nodes[cur_idx] : NULL;
    int subcelda = cn && (cur_sx >= 0.5 * cn->xstep || cur_sy >= 0.5 * cn->ystep);
    if (subcelda) {
        const int s_n = 8;
        const double inv_s = 1.0 / 8.0;
        float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;
        for (int sy = 0; sy < s_n; sy++) {
            double py = (double)y0 + ((double)sy + 0.5) * inv_s;
            for (int sx = 0; sx < s_n; sx++) {
                double spx, spy;
                pat_aplicar_fma(cur_m, (double)x0 + ((double)sx + 0.5) * inv_s, py,
                                &spx, &spy);
                float srgba[4];
                if (!isfinite(spx) || !isfinite(spy) ||
                    !isfinite(cur_sx) || !(cur_sx > 0.0) ||
                    !isfinite(cur_sy) || !(cur_sy > 0.0) ||
                    cur_idx < 0 || cur_idx >= t->n_nodes) {
                    srgba[0] = srgba[1] = srgba[2] = srgba[3] = 0.0f;
                } else {
                    pat_dag_eval_punto(t->nodes, t->n_nodes, cur_idx, spx, spy,
                                       cur_sx, cur_sy, mb, srgba);
                }
                sr += srgba[0];
                sg += srgba[1];
                sb += srgba[2];
                sa += srgba[3];
            }
        }
        const float peso = 1.0f / 64.0f;
        pat_dag_fill_tile(t, x0, y0, x1, y1, sr * peso, sg * peso, sb * peso,
                          sa * peso);
        return;
    }
    static const double OFF[4] = {0.125, 0.375, 0.625, 0.875};
    float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;
    float rmin = 1.0f, rmax = 0.0f, gmin = 1.0f, gmax = 0.0f;
    float bmin = 1.0f, bmax = 0.0f, amin = 1.0f, amax = 0.0f;
    for (int sy = 0; sy < 4; sy++) {
        for (int sx = 0; sx < 4; sx++) {
            double spx, spy;
            pat_aplicar_fma(cur_m, (double)x0 + OFF[sx], (double)y0 + OFF[sy],
                            &spx, &spy);
            float srgba[4];
            if (!isfinite(spx) || !isfinite(spy) ||
                !isfinite(cur_sx) || !(cur_sx > 0.0) ||
                !isfinite(cur_sy) || !(cur_sy > 0.0) ||
                cur_idx < 0 || cur_idx >= t->n_nodes) {
                srgba[0] = srgba[1] = srgba[2] = srgba[3] = 0.0f;
            } else {
                pat_dag_eval_punto(t->nodes, t->n_nodes, cur_idx, spx, spy,
                                   cur_sx, cur_sy, mb, srgba);
            }
            sr += srgba[0];
            sg += srgba[1];
            sb += srgba[2];
            sa += srgba[3];
            if (srgba[0] < rmin) rmin = srgba[0];
            if (srgba[0] > rmax) rmax = srgba[0];
            if (srgba[1] < gmin) gmin = srgba[1];
            if (srgba[1] > gmax) gmax = srgba[1];
            if (srgba[2] < bmin) bmin = srgba[2];
            if (srgba[2] > bmax) bmax = srgba[2];
            if (srgba[3] < amin) amin = srgba[3];
            if (srgba[3] > amax) amax = srgba[3];
        }
    }
    float diff = rmax - rmin;
    if (gmax - gmin > diff) diff = gmax - gmin;
    if (bmax - bmin > diff) diff = bmax - bmin;
    if (amax - amin > diff) diff = amax - amin;
    if (diff > 0.02f) {
        const int s_n = 8;
        const double inv_s = 1.0 / 8.0;
        sr = sg = sb = sa = 0.0f;
        for (int sy = 0; sy < s_n; sy++) {
            double py = (double)y0 + ((double)sy + 0.5) * inv_s;
            for (int sx = 0; sx < s_n; sx++) {
                double spx, spy;
                pat_aplicar_fma(cur_m, (double)x0 + ((double)sx + 0.5) * inv_s, py,
                                &spx, &spy);
                float srgba[4];
                if (!isfinite(spx) || !isfinite(spy) ||
                    !isfinite(cur_sx) || !(cur_sx > 0.0) ||
                    !isfinite(cur_sy) || !(cur_sy > 0.0) ||
                    cur_idx < 0 || cur_idx >= t->n_nodes) {
                    srgba[0] = srgba[1] = srgba[2] = srgba[3] = 0.0f;
                } else {
                    pat_dag_eval_punto(t->nodes, t->n_nodes, cur_idx, spx, spy,
                                       cur_sx, cur_sy, mb, srgba);
                }
                sr += srgba[0];
                sg += srgba[1];
                sb += srgba[2];
                sa += srgba[3];
            }
        }
        const float peso = 1.0f / 64.0f;
        pat_dag_fill_tile(t, x0, y0, x1, y1, sr * peso, sg * peso, sb * peso,
                          sa * peso);
        return;
    }
    const float peso = 1.0f / 16.0f;
    pat_dag_fill_tile(t, x0, y0, x1, y1, sr * peso, sg * peso, sb * peso,
                      sa * peso);
}

static void pat_dag_banda(void *ctx, int i, int n) {
    (void)n;
    const PatDagTarea *t = (const PatDagTarea *)ctx;
    int by0 = t->iy0 + i * t->band_rows;
    int by1 = by0 + t->band_rows;
    if (by1 > t->iy1) by1 = t->iy1;
    if (by0 >= by1) return;

    Matriz cur_m = t->inv;
    double scale_x = hypot(cur_m.a, cur_m.c);
    double scale_y = hypot(cur_m.b, cur_m.d);
    static const double OFF[4] = {0.125, 0.375, 0.625, 0.875};
    PatEvalMemoBuf mb;
    memset(&mb, 0, sizeof mb);

    for (int ty0 = by0; ty0 < by1; ty0 += 16) {
        int ty1 = ty0 + 16;
        if (ty1 > by1) ty1 = by1;
        int tile_y_full = ((double)ty0 >= t->dst_area.y0 &&
                           (double)ty1 <= t->dst_area.y1);
        for (int tx0 = t->ix0; tx0 < t->ix1; tx0 += 16) {
            int tx1 = tx0 + 16;
            if (tx1 > t->ix1) tx1 = t->ix1;
            if (t->hay_hueco &&
                (double)tx0 >= t->dst_hueco.x0 && (double)tx1 <= t->dst_hueco.x1 &&
                (double)ty0 >= t->dst_hueco.y0 && (double)ty1 <= t->dst_hueco.y1)
                continue;
            int tile_toca_hueco =
                t->hay_hueco &&
                (double)tx1 > t->dst_hueco.x0 && (double)tx0 < t->dst_hueco.x1 &&
                (double)ty1 > t->dst_hueco.y0 && (double)ty0 < t->dst_hueco.y1;
            int tile_full = tile_y_full && !tile_toca_hueco &&
                            ((double)tx0 >= t->dst_area.x0 &&
                             (double)tx1 <= t->dst_area.x1);
            if (tile_full) {
                pat_dag_eval_tile(t, t->root_idx, cur_m, scale_x, scale_y, tx0, ty0, tx1, ty1, 0, &mb);
                continue;
            }
            for (int y = ty0; y < ty1; y++) {
                uint8_t *row = t->dst + (size_t)y * (size_t)t->dst_paso;
                for (int x = tx0; x < tx1; x++) {
                    float sr = 0.0f, sg = 0.0f, sb = 0.0f, sa = 0.0f;
                    for (int sy = 0; sy < 4; sy++) {
                        double sy_d = (double)y + OFF[sy];
                        if (sy_d < t->dst_area.y0 || sy_d >= t->dst_area.y1) continue;
                        for (int sx = 0; sx < 4; sx++) {
                            double sx_d = (double)x + OFF[sx];
                            if (sx_d < t->dst_area.x0 || sx_d >= t->dst_area.x1) continue;
                            if (t->hay_hueco &&
                                sx_d >= t->dst_hueco.x0 && sx_d < t->dst_hueco.x1 &&
                                sy_d >= t->dst_hueco.y0 && sy_d < t->dst_hueco.y1)
                                continue;
                            double spx, spy;
                            pat_aplicar_fma(cur_m, sx_d, sy_d, &spx, &spy);
                            float srgba[4];
                            if (!isfinite(spx) || !isfinite(spy) ||
                                !isfinite(scale_x) || !(scale_x > 0.0) ||
                                !isfinite(scale_y) || !(scale_y > 0.0)) {
                                srgba[0] = srgba[1] = srgba[2] = srgba[3] = 0.0f;
                            } else {
                                pat_dag_eval_punto(t->nodes, t->n_nodes, t->root_idx,
                                                   spx, spy, scale_x, scale_y, &mb, srgba);
                            }
                            sr += srgba[0];
                            sg += srgba[1];
                            sb += srgba[2];
                            sa += srgba[3];
                        }
                    }
                    float rgba[4];
                    rgba[0] = sr * (1.0f / 16.0f);
                    rgba[1] = sg * (1.0f / 16.0f);
                    rgba[2] = sb * (1.0f / 16.0f);
                    rgba[3] = sa * (1.0f / 16.0f);
                    float a = rgba[3] * t->opacidad;
                    if (a <= 0.0f) continue;
                    float r = rgba[0] * t->opacidad;
                    float g = rgba[1] * t->opacidad;
                    float b = rgba[2] * t->opacidad;
                    if (a > 1.0f) a = 1.0f;
                    if (r > 1.0f) r = 1.0f;
                    if (g > 1.0f) g = 1.0f;
                    if (b > 1.0f) b = 1.0f;
                    uint8_t *px = row + (size_t)x * 4u;
                    if (a >= 0.999f) {
                        px[0] = (uint8_t)(r * 255.0f + 0.5f);
                        px[1] = (uint8_t)(g * 255.0f + 0.5f);
                        px[2] = (uint8_t)(b * 255.0f + 0.5f);
                        px[3] = 255u;
                    } else {
                        float ic = 1.0f - a;
                        float ro = r * 255.0f + ic * (float)px[0] + 0.5f;
                        float go = g * 255.0f + ic * (float)px[1] + 0.5f;
                        float bo = b * 255.0f + ic * (float)px[2] + 0.5f;
                        float ao = a * 255.0f + ic * (float)px[3] + 0.5f;
                        px[0] = (uint8_t)(ro > 255.0f ? 255.0f : ro);
                        px[1] = (uint8_t)(go > 255.0f ? 255.0f : go);
                        px[2] = (uint8_t)(bo > 255.0f ? 255.0f : bo);
                        px[3] = (uint8_t)(ao > 255.0f ? 255.0f : ao);
                    }
                }
            }
        }
    }
}

static int pat_dag_pintar(DispositivoAnacleto *d, const Estado *e,
                          const RutaContenido *r, int regla,
                          const PatronRelleno *patron, Rect area, const Clip *clip) {
    Rect ext_dev, hueco_dev;
    int hay_hueco = 0;
    if (!camino_es_rect_con_agujero(r, e->ctm, regla, &ext_dev, &hueco_dev, &hay_hueco))
        return 0;
    if (!clip_todo_rect_alineado(clip, e->ctm)) return 0;
    Matriz m_pat = matriz_mul(patron->matriz, matriz_lienzo(d, e));
    Matriz inv;
    if (!pat_matriz_inv_exacta(m_pat, &inv)) return 0;

    int root_idx = pat_dag_obtener(d, patron->objeto, 0);
    if (root_idx < 0) return 0;

    // Celdas grandes con trazos finos (< 1.5 px): el muestreo puntual de
    // pat_dag puede saltarse el borde (mosaico_lineas); usar rasterizador exacto.
    {
        const PatDagNode *rn = &d->pat_dag[root_idx];
        double dev_sx = hypot(m_pat.a, m_pat.b);
        double dev_sy = hypot(m_pat.c, m_pat.d);
        if (rn->xstep * dev_sx >= 4.0 && rn->ystep * dev_sy >= 4.0 &&
            rn->n_cmds > 0 && rn->cmds) {
            int hay_subpat = 0;
            int hay_fino = 0;
            for (int k = 0; k < rn->n_cmds; k++) {
                const PatDagCmd *c = &rn->cmds[k];
                if (c->tipo == PAT_CMD_FILL_SUBPAT_RECT ||
                    c->tipo == PAT_CMD_FILL_SUBPAT_POLY) {
                    hay_subpat = 1;
                    break;
                }
                if (c->tipo == PAT_CMD_STROKE_RECT &&
                    (c->lw_x * dev_sx < 1.5 || c->lw_y * dev_sy < 1.5)) {
                    hay_fino = 1;
                }
            }
            if (!hay_subpat && hay_fino) return 0;
        }
    }

    Rect dst_area = rect_interseca(rect_trasladar(area, -d->origen.x, -d->origen.y),
                                   rect_lienzo(d->destino));
    if (rect_vacio_p(dst_area)) return 1;
    int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
    int ix0 = (int)floor(dst_area.x0), iy0 = (int)floor(dst_area.y0);
    int ix1 = (int)ceil(dst_area.x1), iy1 = (int)ceil(dst_area.y1);
    if (ix0 < 0) ix0 = 0;
    if (iy0 < 0) iy0 = 0;
    if (ix1 > lw) ix1 = lw;
    if (iy1 > lh) iy1 = lh;
    if (ix0 >= ix1 || iy0 >= iy1) return 1;
    int w = ix1 - ix0, h = iy1 - iy0;
    if (w > LADO_MAX || h > LADO_MAX) return 0;

    float op = (float)(e->opacidad_relleno < 0.0 ? 0.0
                       : (e->opacidad_relleno > 1.0 ? 1.0 : e->opacidad_relleno));
    if (op <= 0.0f) return 1;

    // Salto de escala exacto en doble precisión para zoom profundo (10^20x).
    const PatDagNode *nodes = d->pat_dag;
    int cur_idx = root_idx;
    for (int step = 0; step < PAT_DAG_SKIP_MAX_DEPTH; step++) {
        const PatDagNode *node = &nodes[cur_idx];
        if (!node->valid || node->n_cmds == 0) break;
        double vx0, vy0, vx1, vy1;
        if (!pat_caja_transformada(inv, (double)ix0, (double)iy0,
                                   (double)ix1, (double)iy1,
                                   &vx0, &vy0, &vx1, &vy1))
            break;
        double cx0 = floor((vx0 - node->bbox.x0) / node->xstep);
        double cx1 = floor((vx1 - node->bbox.x0) / node->xstep);
        double cy0 = floor((vy0 - node->bbox.y0) / node->ystep);
        double cy1 = floor((vy1 - node->bbox.y0) / node->ystep);
        if (!isfinite(cx0) || !isfinite(cx1) || !isfinite(cy0) || !isfinite(cy1)) break;
        if (!(cx0 == cx1 && cy0 == cy1 && fabs(cx0) < 1e15 && fabs(cy0) < 1e15)) break;
        double off_x = cx0 * node->xstep;
        double off_y = cy0 * node->ystep;
        double lx0 = vx0 - off_x, lx1 = vx1 - off_x;
        double ly0 = vy0 - off_y, ly1 = vy1 - off_y;
        if (lx0 < node->bbox.x0 || lx1 > node->bbox.x1 ||
            ly0 < node->bbox.y0 || ly1 > node->bbox.y1)
            break;
        int chosen = -1;
        for (int k = node->n_cmds - 1; k >= 0; k--) {
            const PatDagCmd *c = &node->cmds[k];
            if (!pat_cmd_interseca_rect(c, lx0, ly0, lx1, ly1)) continue;
            if (c->tipo == PAT_CMD_FILL_SUBPAT_RECT &&
                lx0 >= c->x0 && lx1 <= c->x1 && ly0 >= c->y0 && ly1 <= c->y1) {
                chosen = k;
            }
            break;
        }
        if (chosen < 0) break;
        const PatDagCmd *c = &node->cmds[chosen];
        const PatDagNode *sub = &nodes[c->sub_pat_idx];
        if (!sub->valid) break;
        if (!sub->opaque) {
            int bloqueado = 0;
            for (int k = 0; k < chosen; k++) {
                if (pat_cmd_interseca_rect(&node->cmds[k], lx0, ly0, lx1, ly1)) {
                    bloqueado = 1;
                    break;
                }
            }
            if (bloqueado) break;
        }
        Matriz inv_shifted = inv;
        inv_shifted.e -= off_x;
        inv_shifted.f -= off_y;
        Matriz next_inv = matriz_mul(inv_shifted, c->pat_to_sub);
        double nrm = pat_matriz_norma_lin(next_inv);
        if (!pat_matriz_finita(next_inv) || !isfinite(nrm) || !(nrm > 0.0))
            break;
        inv = next_inv;
        cur_idx = c->sub_pat_idx;
    }

    marcar_sucio(d, area);
    PatDagTarea tarea;
    memset(&tarea, 0, sizeof tarea);
    tarea.nodes = nodes;
    tarea.n_nodes = d->n_pat_dag;
    tarea.root_idx = cur_idx;
    tarea.inv = inv;
    tarea.dst = lienzo_datos(d->destino);
    tarea.dst_paso = lienzo_paso(d->destino);
    tarea.ix0 = ix0;
    tarea.iy0 = iy0;
    tarea.ix1 = ix1;
    tarea.iy1 = iy1;
    tarea.dst_area = dst_area;
    tarea.hay_hueco = hay_hueco;
    if (hay_hueco) tarea.dst_hueco = rect_trasladar(hueco_dev, -d->origen.x, -d->origen.y);
    tarea.opacidad = op;

    if (d->pool && pool_nucleos(d->pool) >= 2 && w >= 64 && h >= 64) {
        tarea.band_rows = 16;
        int n_bands = (h + tarea.band_rows - 1) / tarea.band_rows;
        pool_paralelo(d->pool, pat_dag_banda, &tarea, n_bands);
    } else {
        tarea.band_rows = h;
        pat_dag_banda(&tarea, 0, 1);
    }
    return 1;
}

static int ciclo_contiene(const DispositivoAnacleto *d, const PdfObj *obj) {
    if (!d || !obj) return 0;
    for (int i = 0; i < d->ciclo_prof; i++)
        if (d->ciclo_objs[i] == obj) return 1;
    return 0;
}

static int ciclo_entrar(DispositivoAnacleto *d, const PdfObj *obj) {
    if (!obj) return 1;
    if (d->ciclo_prof >= CICLO_OBJ_MAX || ciclo_contiene(d, obj)) return 0;
    if (d->ciclo_prof == d->ciclo_cap) {
        int nc = d->ciclo_cap ? d->ciclo_cap * 2 : CICLO_OBJ_INICIAL;
        if (nc > CICLO_OBJ_MAX) nc = CICLO_OBJ_MAX;
        const PdfObj **p = a_realloc((void *)d->ciclo_objs, (size_t)nc * sizeof *p);
        if (!p) return 0;
        d->ciclo_objs = p;
        d->ciclo_cap = nc;
    }
    d->ciclo_objs[d->ciclo_prof++] = obj;
    return 1;
}

static void ciclo_salir(DispositivoAnacleto *d, const PdfObj *obj) {
    if (!obj || d->ciclo_prof <= 0) return;
    if (d->ciclo_objs[d->ciclo_prof - 1] == obj) {
        d->ciclo_prof--;
        return;
    }
    for (int i = d->ciclo_prof - 1; i >= 0; i--) {
        if (d->ciclo_objs[i] == obj) {
            for (int j = i; j + 1 < d->ciclo_prof; j++)
                d->ciclo_objs[j] = d->ciclo_objs[j + 1];
            d->ciclo_prof--;
            return;
        }
    }
}

typedef struct {
    const RutaContenido *r;
    int regla;
    const PatronRelleno *patron;
    int en_ko;
} OpPatronCtx;

static void dispositivo_rellenar_patron_impl(void *ctx, const RutaContenido *r, int regla,
                                             const PatronRelleno *patron, const Clip *clip);

static void op_patron_cb(DispositivoAnacleto *d, void *ctx) {
    const OpPatronCtx *o = (const OpPatronCtx *)ctx;
    Estado *e = estado_actual(d);
    double op_ant = e->opacidad_relleno;
    if (o->en_ko) e->opacidad_relleno = 1.0;
    dispositivo_rellenar_patron_impl(d, o->r, o->regla, o->patron, NULL);
    estado_actual(d)->opacidad_relleno = op_ant;
}

static void dispositivo_rellenar_patron(void *ctx, const RutaContenido *r, int regla,
                                       const PatronRelleno *patron, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)ctx;
    if (!d || d->saltar || !d->destino || !r || !patron) return;
    const PdfObj *obj = patron->objeto;
    if (obj && !ciclo_entrar(d, obj)) return;
    dispositivo_rellenar_patron_impl(ctx, r, regla, patron, clip);
    if (obj) ciclo_salir(d, obj);
}

static const char *bm_de_pdf_obj(PdfDoc *doc, const PdfObj *bm_o) {
    bm_o = doc ? pdf_resolver(doc, bm_o) : bm_o;
    if (!bm_o) return "Normal";
    if (pdf_tipo(bm_o) == PDF_NOMBRE) {
        const char *n = pdf_nombre(bm_o);
        return (n && n[0]) ? n : "Normal";
    }
    if (pdf_tipo(bm_o) == PDF_ARRAY) {
        int len = pdf_array_len(bm_o);
        for (int i = 0; i < len; i++) {
            const PdfObj *el = pdf_array_get(bm_o, i);
            if (!el || pdf_tipo(el) != PDF_NOMBRE) continue;
            const char *n = pdf_nombre(el);
            if (!n || !n[0]) continue;
            if (strcmp(n, "Normal") == 0 || strcmp(n, "Compatible") == 0) return n;
            if (trans_modo_por_nombre(n) != TRANS_NORMAL) return n;
        }
    }
    return "Normal";
}

static int patron_tiene_bm_no_normal_rec(PdfDoc *doc, const PdfObj *obj,
                                         const PdfObj *vistos[32], int *n_vistos,
                                         int prof) {
    obj = doc ? pdf_resolver(doc, obj) : obj;
    if (!obj || prof >= 16) return 0;
    for (int i = 0; i < *n_vistos; i++)
        if (vistos[i] == obj) return 0;
    if (*n_vistos < 32) vistos[(*n_vistos)++] = obj;
    const PdfObj *res = pdf_dict_get(obj, "Resources");
    res = doc ? pdf_resolver(doc, res) : res;
    if (!res || (pdf_tipo(res) != PDF_DIC && pdf_tipo(res) != PDF_STREAM)) return 0;
    const PdfObj *egs = pdf_dict_get(res, "ExtGState");
    egs = doc ? pdf_resolver(doc, egs) : egs;
    if (egs && pdf_tipo(egs) == PDF_DIC) {
        for (int i = 0;; i++) {
            const char *k = NULL;
            const PdfObj *v = NULL;
            if (!pdf_dict_en(egs, i, &k, &v)) break;
            v = doc ? pdf_resolver(doc, v) : v;
            if (!v || pdf_tipo(v) != PDF_DIC) continue;
            const PdfObj *bm = pdf_dict_get(v, "BM");
            bm = doc ? pdf_resolver(doc, bm) : bm;
            if (!bm) continue;
            if (pdf_tipo(bm) == PDF_NOMBRE) {
                const char *bn = pdf_nombre(bm);
                if (bn && strcmp(bn, "Normal") != 0 && strcmp(bn, "Compatible") != 0)
                    return 1;
            } else if (pdf_tipo(bm) == PDF_ARRAY) {
                int len = pdf_array_len(bm);
                for (int j = 0; j < len; j++) {
                    const PdfObj *el = pdf_array_get(bm, j);
                    if (!el || pdf_tipo(el) != PDF_NOMBRE) continue;
                    const char *bn = pdf_nombre(el);
                    if (bn && strcmp(bn, "Normal") != 0 && strcmp(bn, "Compatible") != 0)
                        return 1;
                }
            }
        }
    }
    const PdfObj *pats = pdf_dict_get(res, "Pattern");
    pats = doc ? pdf_resolver(doc, pats) : pats;
    if (pats && pdf_tipo(pats) == PDF_DIC) {
        for (int i = 0;; i++) {
            const char *k = NULL;
            const PdfObj *v = NULL;
            if (!pdf_dict_en(pats, i, &k, &v)) break;
            if (patron_tiene_bm_no_normal_rec(doc, v, vistos, n_vistos, prof + 1))
                return 1;
        }
    }
    const PdfObj *xos = pdf_dict_get(res, "XObject");
    xos = doc ? pdf_resolver(doc, xos) : xos;
    if (xos && pdf_tipo(xos) == PDF_DIC) {
        for (int i = 0;; i++) {
            const char *k = NULL;
            const PdfObj *v = NULL;
            if (!pdf_dict_en(xos, i, &k, &v)) break;
            v = doc ? pdf_resolver(doc, v) : v;
            if (!v || pdf_tipo(v) != PDF_STREAM) continue;
            const char *sub = pdf_nombre(pdf_dict_get(v, "Subtype"));
            if (sub && strcmp(sub, "Form") == 0 &&
                patron_tiene_bm_no_normal_rec(doc, v, vistos, n_vistos, prof + 1))
                return 1;
        }
    }
    return 0;
}

static int patron_tiene_bm_no_normal_cache(DispositivoAnacleto *d, const PdfObj *obj) {
    if (!d || !obj) return 0;
    for (int i = 0; i < d->n_patrones; i++) {
        if (d->patrones[i].objeto == obj) {
            if (d->patrones[i].bm_no_normal == 0) {
                const PdfObj *vistos[32] = {0};
                int nv = 0;
                d->patrones[i].bm_no_normal =
                    patron_tiene_bm_no_normal_rec(d->doc, obj, vistos, &nv, 0) ? 2 : 1;
            }
            return d->patrones[i].bm_no_normal == 2;
        }
    }
    const PdfObj *vistos[32] = {0};
    int nv = 0;
    return patron_tiene_bm_no_normal_rec(d->doc, obj, vistos, &nv, 0);
}

static void dispositivo_rellenar_patron_impl(void *ctx, const RutaContenido *r, int regla,
                                             const PatronRelleno *patron, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)ctx;
    if (d->saltar) return;  // contenido de una textura ya dibujada
    circ_flush(d);
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;
    Estado *e = estado_actual(d);
    if (!d->destino || !r || !patron) return;
    e->toco_lienzo = 1;
    Matriz ctm_orig = e->ctm;
    double op_orig = e->opacidad_relleno;
    Rect area = rect_interseca(caja_transformada(r->caja, ctm_orig),
                               recorte_operacion(d, e, clip));
    if (rect_vacio_p(area)) return;
    // Patrón de sombreado (/PatternType 2): el contenido es un sombreado
    // pintado con la matriz del patrón. patron->matriz ya está en espacio de
    // página (/Matrix * CTM del intérprete), igual que Sombreado.matriz, así
    // que sombreado() le añade solo la CTM página→dispositivo.
    if (!d->solo_media && patron->objeto &&
        pdf_num(pdf_dict_get(patron->objeto, "PatternType"), 1) == 2.0) {
        const PdfObj *sh = pdf_dict_get(patron->objeto, "Shading");
        if (sh) {
            Sombreado so = {sh, patron->matriz};
            const PdfObj *eg = resolver_en(d, pdf_dict_get(patron->objeto, "ExtGState"));
            const char *bm = "Normal";
            double ca = 1.0;
            const PdfObj *smask = NULL;
            int mask_lum = 0;
            if (eg && pdf_tipo(eg) == PDF_DIC) {
                bm = bm_de_pdf_obj(d->doc, pdf_dict_get(eg, "BM"));
                const PdfObj *ca_o = resolver_en(d, pdf_dict_get(eg, "ca"));
                if (ca_o && pdf_tipo(ca_o) == PDF_NUM) {
                    ca = pdf_num(ca_o, 1.0);
                    if (ca < 0.0) ca = 0.0;
                    else if (ca > 1.0) ca = 1.0;
                }
                const PdfObj *sm_o = resolver_en(d, pdf_dict_get(eg, "SMask"));
                if (sm_o && pdf_tipo(sm_o) == PDF_DIC) {
                    smask = sm_o;
                    const char *sn = pdf_nombre(pdf_dict_get(sm_o, "S"));
                    mask_lum = (sn && strcmp(sn, "Luminosity") == 0) ? 1 : 0;
                }
            }
            int usar_grupo = (trans_modo_por_nombre(bm) != TRANS_NORMAL ||
                              ca < 0.999 || smask != NULL);
            // Recorte temporal: el vigente más el camino que se rellena.
            size_t n = clip ? clip->n : 0;
            Recorte *rr = a_malloc((n + 1) * sizeof *rr);
            if (rr) {
                if (n) memcpy(rr, clip->recortes, n * sizeof *rr);
                rr[n] = (Recorte){r, regla ? REGLA_PAR : REGLA_NO_CERO};
                Rect caja = (clip && rect_finito(clip->caja))
                                ? rect_interseca(clip->caja, r->caja)
                                : r->caja;
                Clip c2 = {rr, n + 1, caja};
                if (usar_grupo) {
                    Grupo gr;
                    memset(&gr, 0, sizeof gr);
                    gr.aislado = 0;
                    gr.fusion = bm;
                    gr.alfa = ca;
                    gr.mascara = smask;
                    gr.mascara_luminancia = mask_lum;
                    gr.caja = r->caja;
                    grupo_inicio(d, &gr);
                    sombreado_interno(d, &so, &c2, 1, 0);
                    grupo_fin(d);
                } else {
                    sombreado_interno(d, &so, &c2, 1, 0);
                }
                free(rr);
            }
        }
        return;
    }
    if (!d->solo_media) {
        int en_ko = ko_activo(d);
        int en_ras = rastreo_activo(d);
        int aislar_el = en_ko || en_ras;
        int clip_rect = clip_todo_rect_alineado(clip, e->ctm);
        if (!clip_rect || aislar_el) {
            float op = (float)(e->opacidad_relleno < 0.0 ? 0.0
                               : (e->opacidad_relleno > 1.0 ? 1.0 : e->opacidad_relleno));
            OpPatronCtx o = {r, regla, patron, aislar_el};
            // ISO 32000-1 §11.4.6: en knockout, la forma del mosaico es el
            // contorno relleno `r` (no el alfa interno de la celda).
            operar_con_mascara_o_ko_forma(d, e, clip, area, !clip_rect, en_ko,
                                          aislar_el ? op : 1.0f,
                                          en_ko ? r : NULL, regla,
                                          op_patron_cb, &o);
            return;
        }
    }
    int tiene_bm = (!d->solo_media && patron->objeto &&
                    patron_tiene_bm_no_normal_cache(d, patron->objeto));
    if (!tiene_bm && !d->solo_media && !patron->sin_color && patron->objeto &&
        lienzo_formato(d->destino) == LIENZO_U8 &&
        pat_dag_pintar(d, e, r, regla, patron, area, clip))
        return;
    if (d->solo_media) {
        Color media = patron_color_medio_exacto(d, patron->objeto, 0);
        rellenar(ctx, r, regla, media, 1.0, clip);
        return;
    }
    Patron *p = patron_de_objeto(d, patron->objeto, 0);
    if (!p) return;
    // Re-obtener e: patron_de_objeto puede haber realojado d->estado.
    e = estado_actual(d);
    Matriz m_pat = matriz_mul(patron->matriz, matriz_lienzo(d, e));
    // Atajo subpíxel con recorte exacto: si la celda con subpatrones mide menos
    // que 3.5 px, rellenar el camino con el color medio exacto es más rápido y
    // respeta el borde exacto del polígono.
    double lx = fabs(patron_xstep_de(p)) * hypot(m_pat.a, m_pat.b);
    double ly = fabs(patron_ystep_de(p)) * hypot(m_pat.c, m_pat.d);
    double lado_p = fmax(lx, ly);
    double umbral_p = (patron_num_hijos(p) > 0 && patron_contenido_de(p, NULL) != NULL) ? 3.5 : 0.6;
    if (lado_p > 0.0 && lado_p < umbral_p) {
        rellenar(ctx, r, regla, patron_fondo_de(p), op_orig, clip);
        return;
    }
    Rect pb = patron_bbox_de(p);
    double sx_p = fabs(patron_xstep_de(p)), sy_p = fabs(patron_ystep_de(p));
    int no_solapa = sx_p > 1e-12 && sy_p > 1e-12 &&
                    (pb.x1 - pb.x0) <= sx_p * (1.0 + 1e-6) &&
                    (pb.y1 - pb.y0) <= sy_p * (1.0 + 1e-6);
    double nceldas_est = (lx > 0.0 && ly > 0.0)
                             ? ((area.x1 - area.x0) / lx) * ((area.y1 - area.y0) / ly)
                             : 0.0;
    // Caché FIFO de celdas rasterizadas para patrones hoja no solapados
    // (p. ej. 7384872|1 con cientos de rellenos usando la misma celda imagen).
    if (!tiene_bm && patron->objeto && !d->solo_media && patron_num_hijos(p) == 0 && no_solapa &&
        lienzo_formato(d->destino) == LIENZO_U8 && lado_p >= umbral_p) {
        double bw_p = pb.x1 - pb.x0, bh_p = pb.y1 - pb.y0;
        if (bw_p > sx_p) bw_p = sx_p;
        if (bh_p > sy_p) bh_p = sy_p;
        int tw_c = pixeles_de(bw_p * hypot(m_pat.a, m_pat.b));
        int th_c = pixeles_de(bh_p * hypot(m_pat.c, m_pat.d));
        if (tw_c < 4) tw_c = 4;
        if (th_c < 4) th_c = 4;
        if (tw_c <= PAT_CELL_MAX_LADO && th_c <= PAT_CELL_MAX_LADO &&
            (size_t)tw_c * (size_t)th_c * 4u <= PAT_CELL_MAX_BYTES) {
            int idx_c = patron_indice_de(d, patron->objeto, 0);
            if (idx_c >= 0 && idx_c < d->n_patrones) d->patrones[idx_c].usos++;
            unsigned usos_p = (idx_c >= 0 && idx_c < d->n_patrones)
                                  ? d->patrones[idx_c].usos
                                  : 1u;
            const PatCellEntry *ce = pat_cell_cache_obtener(
                d, patron->objeto, p, m_pat, patron->sin_color ? 1 : 0,
                patron->color_base, tw_c, th_c, 1);
            if (!ce && (nceldas_est >= 1.5 || usos_p >= 2u)) {
                ce = pat_cell_cache_obtener(
                    d, patron->objeto, p, m_pat, patron->sin_color ? 1 : 0,
                    patron->color_base, tw_c, th_c, 0);
            }
            if (ce && patron_pintar_tex_buf(d, p, ce->datos, ce->tw, ce->th, m_pat,
                                            r, regla, ctm_orig, area,
                                            op_orig, 0, patron->color_base))
                return;
        }
    }
    int usa_tex_hijos = !tiene_bm && !patron->sin_color && patron_num_hijos(p) > 0 && no_solapa &&
                        lado_p >= umbral_p && lado_p <= 64.0;
    int usa_tex_sin_color = !tiene_bm && patron->sin_color && patron_num_hijos(p) == 0 &&
                            !d->solo_media && no_solapa &&
                            lado_p >= umbral_p && lado_p <= 64.0 && nceldas_est >= 4.0;
    int usa_tex_trans = !tiene_bm && !patron->sin_color && patron_num_hijos(p) == 0 &&
                        !d->solo_media && no_solapa &&
                        lado_p >= umbral_p && lado_p <= 64.0 && nceldas_est > 100.0;
    if (usa_tex_hijos || usa_tex_sin_color || usa_tex_trans) {
        int idx_p = patron_indice_de(d, patron->objeto, 0);
        if (idx_p >= 0 && !d->patrones[idx_p].tex) {
            patron_asegurar_tex(d, idx_p, patron->sin_color ? 1 : 0);
            idx_p = patron_indice_de(d, patron->objeto, 0);
        }
        if (idx_p >= 0 && idx_p < d->n_patrones && d->patrones[idx_p].tex &&
            d->patrones[idx_p].tex_es_mascara == (patron->sin_color ? 1 : 0) &&
            patron_pintar_tex(d, &d->patrones[idx_p], m_pat, r, regla, ctm_orig,
                              area, op_orig,
                              patron->sin_color ? 1 : 0, patron->color_base))
            return;
        // Re-obtener p por si d->patrones fue realojado.
        p = patron_de_objeto(d, patron->objeto, 0);
        if (!p) return;
    }
    if (!d->pintor_patron) {
        d->pintor_patron = pintor_patron_nuevo(PATRON_PROFUNDIDAD);
        if (!d->pintor_patron) return;
        d->celda.d = d;
        d->celda.profundidad = 0;
        pintor_patron_color(d->pintor_patron, celda_color, &d->celda);
    }
    d->celda.color_base = patron->color_base;
    d->celda.sin_color = patron->sin_color;
    marcar_sucio(d, area);

    // Si el camino no es un rectángulo alineado (p.ej. celdas giradas), hay que
    // recortar el patrón al contorno exacto para que una mitad no pise a otra.
    Rect dst_area = rect_pixeles(rect_interseca(rect_trasladar(area, -d->origen.x, -d->origen.y),
                                                rect_lienzo(d->destino)));
    if (!camino_es_rect_alineado(r, ctm_orig) && !rect_vacio_p(dst_area)) {
        double qa[4] = {0}, qb[4] = {0}, qc[4] = {0};
        int es_cuad = camino_cuad_convexo(r, ctm_orig, qa, qb, qc);
        int cubre_todo = es_cuad && op_orig >= 0.999 &&
                         cuad_contiene_rect(qa, qb, qc,
                                            rect_trasladar(dst_area, d->origen.x, d->origen.y));
        int x0 = (int)dst_area.x0, y0 = (int)dst_area.y0;
        int w = pixeles_de(dst_area.x1 - dst_area.x0);
        int h = pixeles_de(dst_area.y1 - dst_area.y0);
        if (!cubre_todo && w > 0 && h > 0 && (int64_t)w * h <= 4194304) {
            Lienzo *ml = NULL;
            Pintor *mp = NULL;
            uint8_t *alfa_m = NULL;
            Pintor *pincel_tmp = NULL;
            Lienzo *tmp = lienzo_tomar(d, w, h, &pincel_tmp);
            if (!es_cuad) {
                ml = lienzo_nuevo(w, h);
                mp = ml ? pintor_nuevo(ml) : NULL;
                alfa_m = a_malloc((size_t)w * (size_t)h);
            }
            if (tmp && (es_cuad || (ml && mp && alfa_m))) {
                Punto orig_ant = d->origen;
                Punto orig_tmp = {orig_ant.x + (double)x0, orig_ant.y + (double)y0};
                if (!es_cuad) {
                    Matriz m_clip = matriz_mul(ctm_orig, traslacion(-orig_tmp.x, -orig_tmp.y));
                    pintor_matriz(mp, m_clip);
                    Ruta *rr = ruta_raster_de(r);
                    if (rr) {
                        pintor_clip_ruta(mp, rr, regla ? REGLA_PAR_IMPAR : REGLA_NO_NULA);
                        ruta_libre(rr);
                    }
                    pintor_matriz(mp, matriz_identidad());
                    pintor_color_relleno(mp, (Color){1, 1, 1, 1});
                    Ruta *cuadro = ruta_nueva();
                    if (cuadro) {
                        ruta_rect(cuadro, 0, 0, (double)w, (double)h);
                        pintor_rellenar(mp, cuadro, REGLA_NO_NULA);
                        ruta_libre(cuadro);
                    }
                    const uint8_t *md = lienzo_datos_const(ml);
                    int mpaso = lienzo_paso(ml);
                    for (int yy = 0; yy < h; yy++) {
                        const uint8_t *fila = md + (size_t)yy * (size_t)mpaso;
                        uint8_t *dst = alfa_m + (size_t)yy * (size_t)w;
                        for (int xx = 0; xx < w; xx++) dst[xx] = fila[xx * 4 + 3];
                    }
                    // Liberar lienzo y pintor de la máscara antes de recursar.
                    pintor_libre(mp);
                    lienzo_libre(ml);
                    mp = NULL;
                    ml = NULL;
                }

                Lienzo *dest_ant = d->destino;
                Rect sucio_ant = d->sucio;
                Pintor *pincel_ant = d->pincel;
                Lienzo *pl_ant = d->pincel_lienzo;
                size_t base_n = d->n_estado;
                Matriz m_pat_tmp = matriz_mul(patron->matriz,
                                              matriz_mul(ctm_orig, traslacion(-orig_tmp.x, -orig_tmp.y)));
                dispositivo_guardar(&d->base);
                Rect sucio_tmp = rect_vacio();
                if (d->n_estado > base_n) {
                    d->destino = tmp;
                    d->origen = orig_tmp;
                    d->sucio = rect_vacio();
                    d->pincel = pincel_tmp;
                    d->pincel_lienzo = pincel_tmp ? tmp : NULL;
                    estado_actual(d)->clip = rect_trasladar((Rect){0, 0, (double)w, (double)h},
                                                            orig_tmp.x, orig_tmp.y);
                    patron_pintar(d->pintor_patron, p, m_pat_tmp,
                                  (Rect){0, 0, (double)w, (double)h}, celda_pintar, &d->celda);
                    while (d->n_estado > base_n) dispositivo_restaurar(&d->base);
                    sucio_tmp = d->sucio;
                }
                if (d->pincel_lienzo == tmp) pincel_tmp = d->pincel;
                else if (d->pincel) pintor_libre(d->pincel);
                d->destino = dest_ant;
                d->origen = orig_ant;
                d->sucio = sucio_ant;
                d->pincel = pincel_ant;
                d->pincel_lienzo = pl_ant;

                if (es_cuad && lienzo_formato(d->destino) == LIENZO_U8 &&
                    lienzo_formato(tmp) == LIENZO_U8) {
                    uint8_t *dst_d = lienzo_datos(d->destino);
                    int dst_p = lienzo_paso(d->destino);
                    const uint8_t *src_d = lienzo_datos_const(tmp);
                    int src_p = lienzo_paso(tmp);
                    float op = (float)op_orig;
                    unsigned op_u8 = (unsigned)(op * 255.0f + 0.5f);
                    for (int yy = 0; yy < h; yy++) {
                        double py_dev = orig_tmp.y + (double)yy + 0.5;
                        double px_dev0 = orig_tmp.x + 0.5;
                        int xx0 = 0, xx1 = w - 1;
                        if (!cuad_rango_fila(qa, qb, qc, py_dev, w, px_dev0, &xx0, &xx1)) continue;
                        double px_start = px_dev0 + (double)xx0;
                        double ed[4];
                        for (int k = 0; k < 4; k++) ed[k] = qa[k] * px_start + qb[k] * py_dev + qc[k];
                        const uint8_t *sf = src_d + (size_t)yy * (size_t)src_p + (size_t)xx0 * 4u;
                        uint8_t *df = dst_d + (size_t)(y0 + yy) * (size_t)dst_p + (size_t)(x0 + xx0) * 4u;
                        for (int xx = xx0; xx <= xx1; xx++, sf += 4, df += 4) {
                            double mmin = ed[0];
                            if (ed[1] < mmin) mmin = ed[1];
                            if (ed[2] < mmin) mmin = ed[2];
                            if (ed[3] < mmin) mmin = ed[3];
                            ed[0] += qa[0]; ed[1] += qa[1]; ed[2] += qa[2]; ed[3] += qa[3];
                            if (mmin <= -0.5) continue;
                            unsigned sa = sf[3];
                            if (sa == 0) continue;
                            unsigned ma = mmin >= 0.5 ? 255u : (unsigned)((mmin + 0.5) * 255.0 + 0.5);
                            if (ma == 255u && op_u8 == 255u && sa == 255u) {
                                df[0] = sf[0]; df[1] = sf[1]; df[2] = sf[2]; df[3] = 255;
                                continue;
                            }
                            unsigned tk = ma * op_u8 + 128u;
                            unsigned k_q = (tk + (tk >> 8)) >> 8;
                            unsigned tc = sa * k_q + 128u;
                            unsigned cov = (tc + (tc >> 8)) >> 8;
                            if (cov >= 255u) {
                                df[0] = sf[0]; df[1] = sf[1]; df[2] = sf[2]; df[3] = 255;
                            } else if (cov > 0u) {
                                unsigned ia = 255u - cov;
                                unsigned tr = sf[0] * k_q + df[0] * ia + 128u;
                                unsigned tg = sf[1] * k_q + df[1] * ia + 128u;
                                unsigned tb = sf[2] * k_q + df[2] * ia + 128u;
                                unsigned ta = 255u * cov + df[3] * ia + 128u;
                                unsigned r_v = (tr + (tr >> 8)) >> 8;
                                unsigned g_v = (tg + (tg >> 8)) >> 8;
                                unsigned b_v = (tb + (tb >> 8)) >> 8;
                                unsigned a_v = (ta + (ta >> 8)) >> 8;
                                df[0] = r_v > 255u ? 255 : (uint8_t)r_v;
                                df[1] = g_v > 255u ? 255 : (uint8_t)g_v;
                                df[2] = b_v > 255u ? 255 : (uint8_t)b_v;
                                df[3] = a_v > 255u ? 255 : (uint8_t)a_v;
                            }
                        }
                    }
                } else {
                    LienzoTrans destino, fuente;
                    if (lienzo_trans_de(d->destino, &destino) && lienzo_trans_de(tmp, &fuente)) {
                        fuente.ancho = w;
                        fuente.alto = h;
                        MascaraSuave ms = {w, h, (ptrdiff_t)w, alfa_m};
                        EntrePaso paso;
                        memset(&paso, 0, sizeof paso);
                        paso.lienzo = fuente;
                        paso.modo = TRANS_NORMAL;
                        paso.alfa = (float)op_orig;
                        paso.mascara = &ms;
                        paso.aislado = 1;
                        trans_componer(&destino, &paso, x0, y0);
                    }
                }
                free(alfa_m);
                lienzo_devolver(d, tmp, sucio_tmp, pincel_tmp);
                return;
            }
            free(alfa_m);
            pintor_libre(mp);
            lienzo_libre(ml);
            lienzo_devolver(d, tmp, rect_vacio(), pincel_tmp);
        }
    }

    patron_pintar(d->pintor_patron, p, m_pat,
                  rect_trasladar(area, -d->origen.x, -d->origen.y), celda_pintar, &d->celda);
}

// ------------------------------------------------------------------ máscaras suaves

// Pinta el formulario /G de una máscara suave sobre `lienzo` y deja en *pincel
// el pintor que acabó sirviendo a ese lienzo. Devuelve 1 si llegó a interpretar
// el formulario (aunque no pinte nada) y 0 si no pudo.
//
// `zona` es la caja del grupo en espacio de dispositivo (sin recortar por el
// destino) y `area` la zona visible, que fija el origen del lienzo. El
// formulario se interpreta en su propio espacio y se ajusta a `zona` con su
// /BBox: escala y traslación, sin rotación. Ese ajuste se pone como CTM del
// dispositivo y el intérprete interno arranca en identidad, así que sus
// coordenadas (las del formulario) salen ya en píxeles del lienzo de la máscara.
// `ctm` es la CTM del dispositivo al abrir el grupo: su signo en y decide si el
// ajuste debe voltear, porque el BBox del formulario tiene la y hacia arriba y
// los píxeles hacia abajo. Con CTM girada, Form sin rotar en el padre o página
// rotada se usa la CTM ISO (Matrix del /G × CTM local × CTM del dispositivo);
// en páginas de pie sin giro se conserva el ajuste por caja, que es el que
// esperan las pruebas de máscara y la malla.
static int mascara_pintar(DispositivoAnacleto *d, const PdfObj *smask, Rect zona,
                          Rect area, Matriz ctm, int ancho, int alto,
                          Lienzo *lienzo, Pintor **pincel, const Grupo *grupo,
                          Rect *out_sucio) {
    if (out_sucio) *out_sucio = rect_vacio();
    if (!d->doc || !smask || !lienzo || !pincel) return 0;
    if (d->profundidad_mascara >= MASCARA_PROFUNDIDAD) return 0;
    const PdfObj *form = pdf_dict_get(smask, "G");
    if (!form || pdf_tipo(form) != PDF_STREAM) return 0;
    const PdfObj *subtipo = pdf_dict_get(form, "Subtype");
    const char *nombre_sub = subtipo ? pdf_nombre(subtipo) : NULL;
    if (nombre_sub && strcmp(nombre_sub, "Form") != 0) return 0;
    Rect caja;
    if (!rect_de_array(pdf_dict_get(form, "BBox"), &caja) || rect_vacio_p(caja)) return 0;
    double ancho_caja = caja.x1 - caja.x0, alto_caja = caja.y1 - caja.y0;
    if (!(ancho_caja > 0) || !(alto_caja > 0)) return 0;

    // El grupo /SMask de reconciliar_mascara no trae hay_bbox_local: la CTM
    // vigente al abrir el grupo es la del espacio de página.
    int hay_bbox_local = grupo && (grupo->hay_bbox_local || grupo->mascara);
    Matriz ctm_local = (grupo && grupo->hay_smask_ctm)
                           ? grupo->smask_ctm
                           : ((grupo && grupo->hay_bbox_local) ? grupo->ctm_local
                                                               : matriz_identidad());
    Matriz form_m = matriz_de_array(pdf_dict_get(form, "Matrix"));
    Matriz ajuste = matriz_mul(form_m, matriz_mul(ctm_local, ctm));
    int usar_ctm_iso = 1;
    (void)hay_bbox_local;
    (void)zona;
    (void)ancho_caja;
    (void)alto_caja;

    size_t n = 0;
    uint8_t *datos = pdf_stream(form, &n);
    if (!datos) return 0;
    if (n == 0) {
        // Una /SMask vacía sigue siendo válida: con /Luminosity y sin /BC
        // tiene luminancia 0 en toda la zona y oculta todo (mascara_vacia).
        free(datos);
        return 1;
    }

    Lienzo *destino = d->destino;
    Punto origen = d->origen;
    Rect sucio = d->sucio;
    Pintor *pincel_antes = d->pincel;
    Lienzo *pincel_lienzo = d->pincel_lienzo;
    d->destino = lienzo;
    d->origen = (Punto){area.x0, area.y0};
    d->sucio = rect_vacio();
    d->pincel = *pincel;
    d->pincel_lienzo = *pincel ? lienzo : NULL;

    size_t estado_base = d->n_estado;
    size_t grupos_base = d->n_grupos;
    int pintada = 0;
    d->profundidad_mascara++;
    dispositivo_guardar(&d->base);
    if (d->n_estado > estado_base) {
        Estado *e = estado_actual(d);
        e->ctm = ajuste;
        // Limitar el recorte a la región lógica [0, ancho) x [0, alto) para que
        // un lienzo sobredimensionado del pool nunca reciba píxeles fuera de ella.
        Rect area_lim = {area.x0, area.y0, area.x0 + (double)ancho, area.y0 + (double)alto};
        e->clip = rect_interseca(rect_destino(d), area_lim);
        if (usar_ctm_iso && rect_finito(caja))
            e->clip = rect_interseca(e->clip, caja_transformada(caja, ajuste));
        double t0 = perfil_ahora();
        contenido_ejecutar_bytes(d->doc, datos, n,
                                 (PdfObj *)pdf_dict_get(form, "Resources"),
                                 &d->base, d, NULL);
        PERFIL(PERFIL_TRANSPARENCIA, perfil_ns_desde(t0));
        circ_flush(d);
        // Un contenido desequilibrado no debe dejar grupos ni estados colgando.
        while (d->n_grupos > grupos_base) grupo_fin(&d->base);
        while (d->n_estado > estado_base) dispositivo_restaurar(&d->base);
        if (out_sucio) *out_sucio = d->sucio;
        pintada = 1;
    }
    d->profundidad_mascara--;

    if (d->pincel_lienzo == lienzo) *pincel = d->pincel;
    d->destino = destino;
    d->origen = origen;
    d->sucio = sucio;
    d->pincel = pincel_antes;
    d->pincel_lienzo = pincel_lienzo;
    free(datos);
    return pintada;
}

// Prepara la máscara de un grupo: toma un lienzo de la reserva, pinta el /G y
// lo convierte en un canal gris. La vista queda en `g`. Si no se puede pintar,
// el grupo se compondrá sin máscara. `ctm` es la CTM del dispositivo al abrir el
// grupo (ver mascara_pintar).
// Rellena la región [0, ancho) x [0, alto) de `l` con /BC (ISO 32000-1 §11.6.5.3)
// para máscaras suaves de luminancia.
static void mascara_llenar_bc(DispositivoAnacleto *d, const PdfObj *smask,
                              int ancho, int alto, Lienzo *l) {
    if (!d || !d->doc || !smask || !l || lienzo_formato(l) != LIENZO_U8) return;
    const PdfObj *bc = pdf_dict_get(smask, "BC");
    if (!bc || pdf_tipo(bc) != PDF_ARRAY || pdf_array_len(bc) < 1) return;
    const PdfObj *form = pdf_dict_get(smask, "G");
    const PdfObj *grp = form ? pdf_dict_get(form, "Group") : NULL;
    const PdfObj *cs_obj = grp ? pdf_dict_get(grp, "CS") : NULL;
    uint8_t rgb[3] = {0, 0, 0};
    int convertido = 0;
    if (cs_obj) {
        ColorEspacio *cs = color_espacio(d->doc, cs_obj);
        if (cs) {
            int nc = color_componentes(cs);
            if (nc > 0 && nc <= SOMBRA_MAX_COMP) {
                double vals[SOMBRA_MAX_COMP] = {0};
                float fvals[SOMBRA_MAX_COMP] = {0};
                lee_nums(bc, vals, nc);
                for (int i = 0; i < nc; i++) fvals[i] = (float)vals[i];
                color_convertir_uno(cs, fvals, rgb);
                convertido = 1;
            }
            color_espacio_libre(cs);
        }
    }
    if (!convertido) {
        int n = pdf_array_len(bc);
        double v[4] = {0};
        lee_nums(bc, v, n > 4 ? 4 : n);
        float f[3] = {0, 0, 0};
        if (n >= 4) {
            color_cmyk_a_rgb((float)v[0], (float)v[1], (float)v[2], (float)v[3], f);
        } else if (n >= 3) {
            f[0] = (float)v[0];
            f[1] = (float)v[1];
            f[2] = (float)v[2];
        } else {
            f[0] = f[1] = f[2] = (float)v[0];
        }
        for (int i = 0; i < 3; i++) {
            float c = f[i] < 0.0f ? 0.0f : (f[i] > 1.0f ? 1.0f : f[i]);
            rgb[i] = (uint8_t)(c * 255.0f + 0.5f);
        }
    }
    if (rgb[0] == 0 && rgb[1] == 0 && rgb[2] == 0) return;
    uint8_t rgba[4] = {rgb[0], rgb[1], rgb[2], 255u};
    uint8_t *datos = lienzo_datos(l);
    int paso = lienzo_paso(l);
    for (int y = 0; y < alto; y++) {
        uint8_t *row = datos + (size_t)y * (size_t)paso;
        for (int x = 0; x < ancho; x++) memcpy(row + (size_t)x * 4u, rgba, 4);
    }
}

// Aplica la función de transferencia /TR de la /SMask in-place (ISO 32000-1 §11.6.5.2).
static void mascara_aplicar_tr(DispositivoAnacleto *d, const PdfObj *smask,
                               MascaraSuave *ms) {
    if (!d || !d->doc || !smask || !ms || !ms->datos) return;
    const PdfObj *tr = pdf_dict_get(smask, "TR");
    if (!tr) return;
    tr = pdf_resolver(d->doc, tr);
    if (!tr) return;
    if (pdf_tipo(tr) == PDF_NOMBRE) {
        const char *nom = pdf_nombre(tr);
        if (!nom || strcmp(nom, "Identity") == 0) return;
        return;
    }
    SombraPdf sp;
    memset(&sp, 0, sizeof sp);
    FuncionPdf *fn = funcion_pdf(d->doc, tr, &sp, 0);
    if (fn) {
        uint8_t lut[256];
        for (int i = 0; i < 256; i++) {
            double in = (double)i / 255.0;
            double out[FUNCION_MAX_DIM] = {0};
            funcion_eval(fn, &in, 1, out);
            double v = limita(out[0], 0.0, 1.0);
            if (!isfinite(v)) v = 0.0;
            lut[i] = (uint8_t)(v * 255.0 + 0.5);
        }
        uint8_t *base = (uint8_t *)ms->datos;
        for (int y = 0; y < ms->alto; y++) {
            uint8_t *row = base + (ptrdiff_t)y * ms->zancada;
            for (int x = 0; x < ms->ancho; x++) row[x] = lut[row[x]];
        }
    }
    sombra_pdf_libre(&sp);
}

static void mascara_preparar(DispositivoAnacleto *d, const Grupo *grupo, Rect zona,
                             Rect area, Matriz ctm, int ancho, int alto, GrupoTrans *g) {
    Pintor *pincel = NULL;
    Lienzo *l = lienzo_tomar(d, ancho, alto, &pincel);
    if (!l) return;
    Rect sucio_m = (Rect){0, 0, (double)ancho, (double)alto};
    if (grupo->mascara_luminancia)
        mascara_llenar_bc(d, grupo->mascara, ancho, alto, l);
    Rect sucio_p = rect_vacio();
    if (!mascara_pintar(d, grupo->mascara, zona, area, ctm, ancho, alto, l, &pincel,
                        grupo, &sucio_p)) {
        lienzo_devolver(d, l, rect_union(sucio_m, sucio_p), pincel);
        return;
    }
    sucio_m = rect_union(sucio_m, sucio_p);
    LienzoTrans vista;
    if (!lienzo_trans_de(l, &vista)) {
        lienzo_devolver(d, l, sucio_m, pincel);
        return;
    }
    g->mascara = trans_mascara_de_lienzo(&vista, ancho, alto, grupo->mascara_luminancia);
    g->lienzo_mascara = l;
    g->sucio_mascara = sucio_m;
    g->pincel_mascara = pincel;
    g->tiene_mascara = g->mascara.datos != NULL;
    if (!g->tiene_mascara) {
        lienzo_devolver(d, l, sucio_m, pincel);
        g->lienzo_mascara = NULL;
        g->pincel_mascara = NULL;
        return;
    }
    mascara_aplicar_tr(d, grupo->mascara, &g->mascara);
}

static void grupo_combinar_clip_mask(GrupoTrans *g, ClipMascara *cm,
                                     int px, int py, int area_w, int area_h) {
    if (!cm || !cm->alfa) {
        clip_mascara_unref(cm);
        return;
    }
    int ox = px - cm->x0, oy = py - cm->y0;
    if (ox < 0 || oy < 0 || ox + area_w > cm->w || oy + area_h > cm->h) {
        clip_mascara_unref(cm);
        return;
    }
    if (g->tiene_mascara && g->mascara.datos) {
        int mw = g->mascara.ancho < area_w ? g->mascara.ancho : area_w;
        int mh = g->mascara.alto < area_h ? g->mascara.alto : area_h;
        uint8_t *mbase = (uint8_t *)g->mascara.datos;
        for (int y = 0; y < mh; y++) {
            uint8_t *mr = mbase + (ptrdiff_t)y * g->mascara.zancada;
            const uint8_t *cr = cm->alfa + (size_t)(oy + y) * (size_t)cm->w + (size_t)ox;
            for (int x = 0; x < mw; x++) {
                unsigned v = (unsigned)mr[x] * (unsigned)cr[x] + 128u;
                mr[x] = (uint8_t)((v + (v >> 8)) >> 8);
            }
        }
        clip_mascara_unref(cm);
        return;
    }
    g->mascara.ancho = area_w;
    g->mascara.alto = area_h;
    g->mascara.zancada = (ptrdiff_t)cm->w;
    g->mascara.datos = cm->alfa + (size_t)oy * (size_t)cm->w + (size_t)ox;
    g->tiene_mascara = 1;
    g->clip_mask = cm;
}

// ------------------------------------------------------------------ grupos

static void grupo_inicio(void *base, const Grupo *grupo) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!grupo) return;
    int knockout = grupo->knockout || d->sig_knockout;
    d->sig_knockout = 0;
    circ_flush(d);
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;

    // Dentro de una textura reutilizada no se dibuja nada: solo se guarda el
    // estado (para que lo que el contenido cambie no salga del grupo) y se
    // lleva la cuenta de los grupos anidados que hay que cerrar.
    if (d->saltar > 0) {
        size_t estado_n = d->n_estado;
        dispositivo_guardar(&d->base);
        if (d->n_estado <= estado_n) return;
        GrupoTrans g;
        memset(&g, 0, sizeof g);
        g.estado_n = estado_n;
        g.saltado = 1;
        g.escala_tex_anterior = d->escala_tex;
        if (grupo_empujar(d, &g)) d->saltar++;
        else dispositivo_restaurar(&d->base);
        return;
    }

    // Guardia de ciclos para Form XObjects recursivos (p. ej. operator_list_cycle).
    int ciclo_pushed = 0;
    if (grupo->objeto) {
        if (!ciclo_entrar(d, grupo->objeto)) {
            size_t estado_n = d->n_estado;
            dispositivo_guardar(&d->base);
            if (d->n_estado <= estado_n) return;
            GrupoTrans g;
            memset(&g, 0, sizeof g);
            g.estado_n = estado_n;
            g.saltado = 1;
            g.escala_tex_anterior = d->escala_tex;
            if (grupo_empujar(d, &g)) d->saltar++;
            else dispositivo_restaurar(&d->base);
            return;
        }
        ciclo_pushed = 1;
    }

    size_t estado_n = d->n_estado;
    dispositivo_guardar(&d->base);
    if (d->n_estado <= estado_n) {
        if (ciclo_pushed) ciclo_salir(d, grupo->objeto);
        return;  // sin memoria para guardar el estado
    }
    Estado *e = estado_actual(d);
    e->toco_lienzo = 1;
    Rect zona = rect_vacio();
    if (!rect_vacio_p(grupo->caja) && rect_finito(grupo->caja)) {
        zona = caja_transformada(grupo->caja, e->ctm);
        e->clip = rect_interseca(e->clip, zona);
    }
    if (grupo->clip_externo && rect_finito(grupo->clip_externo->caja))
        e->clip = rect_interseca(e->clip, caja_transformada(grupo->clip_externo->caja, e->ctm));

    ModoFusion modo = trans_modo_por_nombre(grupo->fusion);
    int padre_ko = ko_activo(d);
    const GrupoTrans *pk_ant = padre_ko ? grupo_destino_c(d) : NULL;
    Lienzo *pk_b0 = (pk_ant && !pk_ant->aislado) ? pk_ant->fondo_ko : NULL;
    const GrupoTrans *pg_ini = grupo_destino_c(d);
    int padre_rastrea = (pg_ini && pg_ini->alfa_g != NULL);
    // Sin modo de fusión, máscara, opacidad de grupo ni knockout padre el grupo
    // no aísla: se pinta sobre el destino y sus pintadas ya ensucian al padre.
    int aislar = grupo->aislado || knockout || padre_ko || modo != TRANS_NORMAL ||
                 grupo->mascara != NULL || grupo->alfa < 0.999 ||
                 grupo->clip_externo != NULL;
    Rect area = rect_vacio();
    if (aislar && d->destino && !rect_vacio_p(e->clip))
        area = rect_pixeles(rect_interseca(e->clip, rect_destino(d)));

    // ¿Se puede reutilizar una textura ya dibujada? La clave no lleva la
    // posición: una textura mayor sirve para un uso menor, reescalada. Solo se
    // cachean grupos realmente aislados (/I), que son los de un Form XObject
    // con /Group de transparencia: los grupos implícitos (sombreado con /BM,
    // máscaras) no tienen identidad estable con la que distinguirse.
    uint64_t firma = 0;
    unsigned usos = 0;
    Textura *textura = NULL;
    int es_cmyk = 0;
    if (grupo->aislado && grupo->objeto) {
        const PdfObj *grp_d = resolver_en(d, pdf_dict_get(grupo->objeto, "Group"));
        if (grp_d && pdf_tipo(grp_d) == PDF_DIC) {
            const PdfObj *cs_o = resolver_en(d, pdf_dict_get(grp_d, "CS"));
            if (cs_o && pdf_tipo(cs_o) == PDF_NOMBRE) {
                const char *cn = pdf_nombre(cs_o);
                if (cn && strcmp(cn, "DeviceCMYK") == 0) es_cmyk = 1;
            } else if (cs_o && pdf_tipo(cs_o) == PDF_ARRAY && pdf_array_len(cs_o) == 1) {
                const PdfObj *el = pdf_array_get(cs_o, 0);
                const char *cn = (el && pdf_tipo(el) == PDF_NOMBRE) ? pdf_nombre(el) : NULL;
                if (cn && strcmp(cn, "DeviceCMYK") == 0) es_cmyk = 1;
            }
        }
    }
    int cacheable = !es_cmyk && grupo->aislado && grupo->objeto != NULL && !grupo->recortado &&
                    !padre_ko && !rastreo_activo(d) &&
                    !rect_vacio_p(zona) && rect_finito(zona) && !rect_vacio_p(area) &&
                    (area.x1 - area.x0) > 0 && (area.y1 - area.y0) > 0;
    // Un Form aislado con /BBox local se renderiza sin giro (en su propia caja)
    // y se compone afínmente al cerrar: así múltiples copias rotadas del mismo
    // Form (como en un fractal) comparten una sola textura por escala.
    if (cacheable && grupo->objeto) {
        for (size_t i = 0; i < d->n_grupos; i++) {
            if (d->grupos[i].objeto == grupo->objeto) {
                cacheable = 0;
                break;
            }
        }
    }
    int sin_rotar = 0;
    Rect bbox_local = {0, 0, 0, 0};
    Matriz m_local_dev = matriz_identidad();
    Matriz inv_local = matriz_identidad();
    int bw = 0, bh = 0;
    if (cacheable && grupo->objeto && grupo->hay_bbox_local && rect_finito(grupo->bbox_local)) {
        double lw = grupo->bbox_local.x1 - grupo->bbox_local.x0;
        double lh = grupo->bbox_local.y1 - grupo->bbox_local.y0;
        if (lw > 0 && lh > 0) {
            Matriz mt = matriz_mul(grupo->ctm_local, e->ctm);
            double sx = hypot(mt.a, mt.b);
            double sy = hypot(mt.c, mt.d);
            int cbw_orig = pixeles_de(lw * sx);
            int cbh_orig = pixeles_de(lh * sy);
            if (cbw_orig < 1) cbw_orig = 1;
            if (cbh_orig < 1) cbh_orig = 1;
            // Solo cuando la caja entera cabe razonablemente (no un zoom gigante
            // donde solo se ve una esquina).
            int area_w = pixeles_de(area.x1 - area.x0);
            int area_h = pixeles_de(area.y1 - area.y0);
            if (cbw_orig <= 1024 && cbh_orig <= 1024 &&
                (fabs(mt.b) > 1e-6 || fabs(mt.c) > 1e-6 || (cbw_orig <= 64 && cbh_orig <= 64)) &&
                (int64_t)cbw_orig * cbh_orig <= 16 * (int64_t)(area_w + 64) * (area_h + 64) &&
                matriz_inversa_d(grupo->ctm_local, &inv_local)) {
                int cbw, cbh;
                if (abs(cbw_orig - cbh_orig) <= 1 && fabs(lw - lh) <= 1e-3 * fmax(lw, lh)) {
                    int req = (cbw_orig > cbh_orig ? cbw_orig : cbh_orig) * 2;
                    int p2 = 128;
                    while (p2 < req && p2 < 1024) p2 <<= 1;
                    cbw = p2;
                    cbh = p2;
                } else {
                    int max_orig = cbw_orig > cbh_orig ? cbw_orig : cbh_orig;
                    double scale = 2.0;
                    if (max_orig * scale > 1024.0) scale = 1024.0 / (double)max_orig;
                    else if (max_orig * scale < 128.0) scale = 128.0 / (double)max_orig;
                    cbw = (int)lround((double)cbw_orig * scale);
                    cbh = (int)lround((double)cbh_orig * scale);
                    if (cbw < 1) cbw = 1;
                    else if (cbw > 1024) cbw = 1024;
                    if (cbh < 1) cbh = 1;
                    else if (cbh > 1024) cbh = 1024;
                }
                if ((int64_t)cbw * cbh <= 1024 * 1024) {
                    sin_rotar = 1;
                    bbox_local = grupo->bbox_local;
                    m_local_dev = mt;
                    bw = cbw;
                    bh = cbh;
                }
            }
        }
    }
    if (cacheable) {
        firma = firma_textura(d, e, grupo, knockout, zona, area, sin_rotar);
        usos = textura_anotar_uso(d, firma);
        if (usos >= TEXTURA_USOS_MIN)
            textura = textura_buscar(d, grupo->objeto, firma, (int)d->n_grupos,
                                     sin_rotar ? bw : pixeles_de(area.x1 - area.x0),
                                     sin_rotar ? bh : pixeles_de(area.y1 - area.y0));
    }
    d->hay_recorte_forma = 0;  // la forma del recorte vale para un solo grupo

    GrupoTrans g;
    memset(&g, 0, sizeof g);
    g.anterior = d->destino;
    g.origen_anterior = d->origen;
    g.pincel_anterior = d->pincel;
    g.pincel_lienzo_anterior = d->pincel_lienzo;
    g.modo = modo;
    g.aislado = grupo->aislado;
    g.knockout = knockout;
    g.sucio = rect_vacio();
    g.sucio_anterior = d->sucio;
    g.alfa = (float)grupo->alfa;
    g.estado_n = estado_n;
    g.cacheable = cacheable;
    g.sin_rotar = sin_rotar;
    g.bw = bw;
    g.bh = bh;
    g.bbox_local = bbox_local;
    g.m_local_dev = m_local_dev;
    g.objeto = grupo->objeto;
    g.firma = firma;
    g.profundidad = (int)d->n_grupos;
    g.usos = usos;
    g.ciclo_pushed = ciclo_pushed;
    g.escala_tex_anterior = d->escala_tex;
    g.es_cmyk = es_cmyk;

    ClipMascara *ext_cm = NULL;
    int c_px = 0, c_py = 0, c_w = 0, c_h = 0;
    if (grupo->clip_externo && !rect_vacio_p(area) && d->destino &&
        lienzo_formato(d->destino) == LIENZO_U8 &&
        !clip_todo_rect_alineado(grupo->clip_externo, e->ctm)) {
        c_px = (int)floor(area.x0 - d->origen.x);
        c_py = (int)floor(area.y0 - d->origen.y);
        c_w = pixeles_de(area.x1 - area.x0);
        c_h = pixeles_de(area.y1 - area.y0);
        if (c_w > 0 && c_h > 0) {
            Rect c_dst = {(double)c_px, (double)c_py,
                          (double)(c_px + c_w), (double)(c_py + c_h)};
            int c_vacio = 0;
            ext_cm = clip_mascara_obtener(d, e, grupo->clip_externo, c_dst, &c_vacio);
            if (c_vacio) {
                clip_mascara_unref(ext_cm);
                g.saltado = 1;
                g.textura_orden = 0;
                if (grupo_empujar(d, &g)) d->saltar = 1;
                else {
                    if (g.ciclo_pushed) ciclo_salir(d, g.objeto);
                    dispositivo_restaurar(&d->base);
                }
                return;
            }
        }
    }

    if (textura) {
        // Se omite el contenido y se compone la textura al cerrar, en el mismo
        // punto del flujo en que se habría pintado el grupo. Fijar con `refs`
        // y referenciar por `orden` para evitar UAF si mascara_preparar realoja
        // o desaloja d->texturas (mascara_texturas).
        Matriz ctm_tex = estado_actual(d)->ctm;
        g.textura_orden = textura->orden;
        textura->refs++;
        g.area = area;
        g.saltado = 1;
        if (grupo->mascara && !rect_vacio_p(area)) {
            int mask_w = pixeles_de(area.x1 - area.x0);
            int mask_h = pixeles_de(area.y1 - area.y0);
            if (mask_w > 0 && mask_h > 0)
                mascara_preparar(d, grupo, zona, area, ctm_tex, mask_w, mask_h, &g);
        }
        if (ext_cm) {
            grupo_combinar_clip_mask(&g, ext_cm, c_px, c_py, c_w, c_h);
            ext_cm = NULL;
        }
        if (grupo_empujar(d, &g)) {
            d->saltar = 1;
#ifdef ANACLETO_PRUEBAS
            d->texturas_reutilizadas++;
#endif
        } else {
            Textura *tx_rel = textura_por_orden(d, g.textura_orden);
            if (tx_rel && tx_rel->refs > 0) tx_rel->refs--;
            if (g.ciclo_pushed) ciclo_salir(d, g.objeto);
            clip_mascara_unref(g.clip_mask);
            if (g.lienzo_mascara)
                lienzo_devolver(d, g.lienzo_mascara, g.sucio_mascara, g.pincel_mascara);
            dispositivo_restaurar(&d->base);
        }
        return;
    }

    if (!rect_vacio_p(area)) {
        Matriz ctm_orig = e->ctm;
        int area_w = pixeles_de(area.x1 - area.x0);
        int area_h = pixeles_de(area.y1 - area.y0);
        int ancho = sin_rotar ? bw : area_w;
        int alto = sin_rotar ? bh : area_h;
        if (ancho > 0 && alto > 0) {
            Pintor *aparcado = NULL;
            Lienzo *l = lienzo_tomar(d, ancho, alto, &aparcado);
            if (l) {
                g.lienzo = l;
                g.area = area;
                if (es_cmyk && !sin_rotar && ancho > 0 && alto > 0 &&
                    (size_t)ancho <= SIZE_MAX / 5u &&
                    (size_t)alto <= SIZE_MAX / ((size_t)ancho * 5u)) {
                    g.cmyka = a_calloc((size_t)ancho * (size_t)alto * 5u, 1);
                    if (g.cmyka) {
                        g.cmyk_w = ancho;
                        g.cmyk_h = alto;
                    } else {
                        g.es_cmyk = 0;
                    }
                } else if (es_cmyk) {
                    g.es_cmyk = 0;
                }
                d->destino = l;
                d->origen = sin_rotar ? (Punto){0, 0} : (Punto){area.x0, area.y0};
                if (sin_rotar) {
                    // m_render lleva bbox_local a [0, bw] x [0, bh]. Componemos
                    // inv_local * m_render para que las órdenes del Form (que
                    // llegan ya en espacio de página = local * ctm_local) caigan
                    // sin giro en l.
                    double sx_r = (double)bw / (bbox_local.x1 - bbox_local.x0);
                    double sy_r = (double)bh / (bbox_local.y1 - bbox_local.y0);
                    Matriz m_render = {sx_r, 0, 0, sy_r,
                                       -bbox_local.x0 * sx_r, -bbox_local.y0 * sy_r};
                    e->ctm = matriz_mul(inv_local, m_render);
                    e->clip = (Rect){0, 0, (double)bw, (double)bh};
                    double lw_t = bbox_local.x1 - bbox_local.x0;
                    double lh_t = bbox_local.y1 - bbox_local.y0;
                    double sx_t = hypot(m_local_dev.a, m_local_dev.b);
                    double sy_t = hypot(m_local_dev.c, m_local_dev.d);
                    if (lw_t > 0.0 && lh_t > 0.0 && sx_t > 0.0 && sy_t > 0.0) {
                        double f_tex = sqrt(((double)bw / (lw_t * sx_t)) *
                                            ((double)bh / (lh_t * sy_t)));
                        if (isfinite(f_tex) && f_tex > 1.0) d->escala_tex *= f_tex;
                    }
                }
                d->sucio = rect_vacio();
                d->pincel = aparcado;
                d->pincel_lienzo = aparcado ? l : NULL;
                // Knockout no aislado (/I false /K true): guardar instantánea B_0
                // del fondo (heredada del padre knockout si procede) y copiarla
                // al lienzo del grupo (ISO 32000-1 §11.4.6).
                if (knockout && !grupo->aislado && !sin_rotar && g.anterior &&
                    lienzo_formato(g.anterior) == LIENZO_U8 &&
                    lienzo_formato(l) == LIENZO_U8) {
                    Lienzo *src_ko = (padre_ko && pk_b0 && lienzo_formato(pk_b0) == LIENZO_U8)
                                         ? pk_b0
                                         : g.anterior;
                    Pintor *p_ko = NULL;
                    Lienzo *b0 = lienzo_tomar(d, ancho, alto, &p_ko);
                    pintor_libre(p_ko);
                    if (b0) {
                        int aw = lienzo_ancho(src_ko), ah = lienzo_alto(src_ko);
                        int ap = lienzo_paso(src_ko);
                        int lp = lienzo_paso(l), bp = lienzo_paso(b0);
                        int ox = (int)floor(area.x0 - g.origen_anterior.x);
                        int oy = (int)floor(area.y0 - g.origen_anterior.y);
                        const uint8_t *ad = lienzo_datos_const(src_ko);
                        uint8_t *ld = lienzo_datos(l), *bd = lienzo_datos(b0);
                        for (int y = 0; y < alto; y++) {
                            int sy = oy + y;
                            uint8_t *lr = ld + (size_t)y * (size_t)lp;
                            uint8_t *br = bd + (size_t)y * (size_t)bp;
                            if (sy < 0 || sy >= ah) {
                                memset(lr, 0, (size_t)ancho * 4u);
                                memset(br, 0, (size_t)ancho * 4u);
                                continue;
                            }
                            int sx0 = ox < 0 ? 0 : ox;
                            int dx0 = sx0 - ox;
                            int cnt = (ox + ancho > aw ? aw : ox + ancho) - sx0;
                            if (dx0 > 0) {
                                memset(lr, 0, (size_t)dx0 * 4u);
                                memset(br, 0, (size_t)dx0 * 4u);
                            }
                            if (cnt > 0) {
                                const uint8_t *sr = ad + (size_t)sy * (size_t)ap + (size_t)sx0 * 4u;
                                memcpy(lr + (size_t)dx0 * 4u, sr, (size_t)cnt * 4u);
                                memcpy(br + (size_t)dx0 * 4u, sr, (size_t)cnt * 4u);
                            }
                            int fin = dx0 + (cnt > 0 ? cnt : 0);
                            if (fin < ancho) {
                                memset(lr + (size_t)fin * 4u, 0, (size_t)(ancho - fin) * 4u);
                                memset(br + (size_t)fin * 4u, 0, (size_t)(ancho - fin) * 4u);
                            }
                        }
                        g.fondo_ko = b0;
                        g.ko_w = ancho;
                        g.ko_h = alto;
                        // Si un padre no aislado rastrea alfa_g (borde_en_grupo),
                        // rastrear también alfa_g/forma_g dentro del grupo knockout.
                        if (padre_rastrea || padre_ko) {
                            g.alfa_g = a_calloc((size_t)ancho * (size_t)alto, 1);
                            if (padre_ko)
                                g.forma_g = a_calloc((size_t)ancho * (size_t)alto, 1);
                            g.b0_w = ancho;
                            g.b0_h = alto;
                        }
                        d->sucio = (Rect){0, 0, (double)ancho, (double)alto};
                    }
                } else if (!grupo->aislado && !knockout && !sin_rotar && aislar &&
                           g.anterior && lienzo_formato(g.anterior) == LIENZO_U8 &&
                           lienzo_formato(l) == LIENZO_U8) {
                    // Grupo no aislado (/I false, ISO 32000-1 §11.4.4): copiar el
                    // fondo inicial (B_0 del padre knockout si padre_ko, o el
                    // lienzo anterior) y rastrear alfa_g (+ forma_g si padre_ko).
                    Lienzo *src_b0 = padre_ko ? pk_b0 : g.anterior;
                    Pintor *p_b0 = NULL;
                    Lienzo *b0 = lienzo_tomar(d, ancho, alto, &p_b0);
                    pintor_libre(p_b0);
                    uint8_t *ag = a_calloc((size_t)ancho * (size_t)alto, 1);
                    uint8_t *fg = padre_ko ? a_calloc((size_t)ancho * (size_t)alto, 1) : NULL;
                    if (b0 && ag && (!padre_ko || fg)) {
                        int lp = lienzo_paso(l), bp = lienzo_paso(b0);
                        uint8_t *ld = lienzo_datos(l), *bd = lienzo_datos(b0);
                        if (src_b0 && lienzo_formato(src_b0) == LIENZO_U8) {
                            int aw = lienzo_ancho(src_b0), ah = lienzo_alto(src_b0);
                            int ap = lienzo_paso(src_b0);
                            int ox = (int)floor(area.x0 - g.origen_anterior.x);
                            int oy = (int)floor(area.y0 - g.origen_anterior.y);
                            const uint8_t *ad = lienzo_datos_const(src_b0);
                            for (int y = 0; y < alto; y++) {
                                int sy = oy + y;
                                uint8_t *lr = ld + (size_t)y * (size_t)lp;
                                uint8_t *br = bd + (size_t)y * (size_t)bp;
                                if (sy < 0 || sy >= ah) {
                                    memset(lr, 0, (size_t)ancho * 4u);
                                    memset(br, 0, (size_t)ancho * 4u);
                                    continue;
                                }
                                int sx0 = ox < 0 ? 0 : ox;
                                int dx0 = sx0 - ox;
                                int cnt = (ox + ancho > aw ? aw : ox + ancho) - sx0;
                                if (dx0 > 0) {
                                    memset(lr, 0, (size_t)dx0 * 4u);
                                    memset(br, 0, (size_t)dx0 * 4u);
                                }
                                if (cnt > 0) {
                                    const uint8_t *sr = ad + (size_t)sy * (size_t)ap + (size_t)sx0 * 4u;
                                    memcpy(lr + (size_t)dx0 * 4u, sr, (size_t)cnt * 4u);
                                    memcpy(br + (size_t)dx0 * 4u, sr, (size_t)cnt * 4u);
                                }
                                int fin = dx0 + (cnt > 0 ? cnt : 0);
                                if (fin < ancho) {
                                    memset(lr + (size_t)fin * 4u, 0, (size_t)(ancho - fin) * 4u);
                                    memset(br + (size_t)fin * 4u, 0, (size_t)(ancho - fin) * 4u);
                                }
                            }
                        } else {
                            for (int y = 0; y < alto; y++) {
                                memset(ld + (size_t)y * (size_t)lp, 0, (size_t)ancho * 4u);
                                memset(bd + (size_t)y * (size_t)bp, 0, (size_t)ancho * 4u);
                            }
                        }
                        g.fondo_b0 = b0;
                        g.alfa_g = ag;
                        g.forma_g = fg;
                        g.b0_w = ancho;
                        g.b0_h = alto;
                    } else {
                        free(ag);
                        free(fg);
                        if (b0) lienzo_devolver(d, b0, (Rect){0, 0, (double)ancho, (double)alto}, NULL);
                    }
                }
                // La máscara suave va en su propio lienzo, siempre del tamaño y
                // origen de `area` en espacio de destino (incluso si sin_rotar).
                if (grupo->mascara && area_w > 0 && area_h > 0)
                    mascara_preparar(d, grupo, zona, area, ctm_orig, area_w, area_h, &g);
                // Si el grupo no se renderizó en su espacio local y su /BBox
                // está rotada o inclinada, recortar por el cuadrilátero girado
                // exacto y no solo por su AABB (grupo_girado).
                if (!sin_rotar && grupo->hay_bbox_local &&
                    rect_finito(grupo->bbox_local) && !rect_vacio_p(grupo->bbox_local) &&
                    area_w > 0 && area_h > 0 &&
                    (int64_t)area_w * (int64_t)area_h <= CLIP_TILE_MAX_PX) {
                    Matriz mt_b = matriz_mul(grupo->ctm_local, ctm_orig);
                    if (fabs(mt_b.b) > 1e-6 || fabs(mt_b.c) > 1e-6) {
                        Punto q[4] = {
                            matriz_aplica(mt_b, (Punto){grupo->bbox_local.x0, grupo->bbox_local.y0}),
                            matriz_aplica(mt_b, (Punto){grupo->bbox_local.x1, grupo->bbox_local.y0}),
                            matriz_aplica(mt_b, (Punto){grupo->bbox_local.x1, grupo->bbox_local.y1}),
                            matriz_aplica(mt_b, (Punto){grupo->bbox_local.x0, grupo->bbox_local.y1}),
                        };
                        int ok_q = 1;
                        for (int qi = 0; qi < 4; qi++) {
                            if (!isfinite(q[qi].x) || !isfinite(q[qi].y)) ok_q = 0;
                        }
                        if (ok_q) {
                            Lienzo *ql = lienzo_nuevo(area_w, area_h);
                            Pintor *qp = ql ? pintor_nuevo(ql) : NULL;
                            Ruta *qr = ruta_nueva();
                            uint8_t *qa = a_malloc((size_t)area_w * (size_t)area_h);
                            ClipMascara *qcm = a_calloc(1, sizeof *qcm);
                            if (ql && qp && qr && qa && qcm) {
                                ruta_mover(qr, q[0].x - area.x0, q[0].y - area.y0);
                                ruta_linea(qr, q[1].x - area.x0, q[1].y - area.y0);
                                ruta_linea(qr, q[2].x - area.x0, q[2].y - area.y0);
                                ruta_linea(qr, q[3].x - area.x0, q[3].y - area.y0);
                                ruta_cerrar(qr);
                                pintor_matriz(qp, matriz_identidad());
                                pintor_color_relleno(qp, (Color){1, 1, 1, 1});
                                pintor_rellenar(qp, qr, REGLA_NO_NULA);
                                const uint8_t *qd = lienzo_datos_const(ql);
                                int qpaso = lienzo_paso(ql);
                                for (int yy = 0; yy < area_h; yy++) {
                                    const uint8_t *qrow = qd + (size_t)yy * (size_t)qpaso;
                                    uint8_t *drow = qa + (size_t)yy * (size_t)area_w;
                                    for (int xx = 0; xx < area_w; xx++) drow[xx] = qrow[xx * 4 + 3];
                                }
                                int qpx = (int)floor(area.x0 - g.origen_anterior.x);
                                int qpy = (int)floor(area.y0 - g.origen_anterior.y);
                                qcm->x0 = qpx;
                                qcm->y0 = qpy;
                                qcm->w = area_w;
                                qcm->h = area_h;
                                qcm->alfa = qa;
                                qcm->refs = 1;
                                qa = NULL;
                                grupo_combinar_clip_mask(&g, qcm, qpx, qpy, area_w, area_h);
                                qcm = NULL;
                            }
                            free(qa);
                            free(qcm);
                            ruta_libre(qr);
                            pintor_libre(qp);
                            lienzo_libre(ql);
                        }
                    }
                }
                if (ext_cm) {
                    grupo_combinar_clip_mask(&g, ext_cm, c_px, c_py, area_w, area_h);
                    ext_cm = NULL;
                }
            }
        }
    }
    clip_mascara_unref(ext_cm);
    ext_cm = NULL;

    if (!grupo_empujar(d, &g)) {
        if (g.ciclo_pushed) ciclo_salir(d, g.objeto);
        if (g.lienzo) {
            Pintor *pincel_grupo = d->pincel;
            d->destino = g.anterior;
            d->origen = g.origen_anterior;
            d->sucio = g.sucio_anterior;
            d->pincel = g.pincel_anterior;
            d->pincel_lienzo = g.pincel_lienzo_anterior;
            Rect sucio_dev = g.fondo_b0 ? (Rect){0, 0, (double)g.b0_w, (double)g.b0_h}
                                        : (g.fondo_ko ? (Rect){0, 0, (double)g.ko_w, (double)g.ko_h}
                                                      : g.sucio);
            lienzo_devolver(d, g.lienzo, sucio_dev, pincel_grupo);
        }
        if (g.fondo_ko)
            lienzo_devolver(d, g.fondo_ko, (Rect){0, 0, (double)g.ko_w, (double)g.ko_h}, NULL);
        free(g.alfa_g);
        free(g.forma_g);
        free(g.cmyka);
        if (g.fondo_b0)
            lienzo_devolver(d, g.fondo_b0, (Rect){0, 0, (double)g.b0_w, (double)g.b0_h}, NULL);
        clip_mascara_unref(g.clip_mask);
        if (g.lienzo_mascara)
            lienzo_devolver(d, g.lienzo_mascara, g.sucio_mascara, g.pincel_mascara);
        dispositivo_restaurar(&d->base);
    }
}

static void grupo_fin(void *base) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->n_grupos == 0) return;
    circ_flush(d);
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;
    GrupoTrans g = d->grupos[--d->n_grupos];
    d->escala_tex = g.escala_tex_anterior;
    if (g.ciclo_pushed) ciclo_salir(d, g.objeto);
    if (g.saltado) {
        Textura *tx = g.textura_orden ? textura_por_orden(d, g.textura_orden) : NULL;
        if (tx) {
            d->destino = g.anterior;
            d->origen = g.origen_anterior;
            d->pincel = g.pincel_anterior;
            d->pincel_lienzo = g.pincel_lienzo_anterior;
            if (tx->sin_rotar) {
                double bw_loc = tx->bbox_local.x1 - tx->bbox_local.x0;
                double bh_loc = tx->bbox_local.y1 - tx->bbox_local.y0;
                double dev_w = bw_loc * hypot(g.m_local_dev.a, g.m_local_dev.b);
                double dev_h = bh_loc * hypot(g.m_local_dev.c, g.m_local_dev.d);
                const uint8_t *md = tx->datos;
                int mw = tx->ancho, mh = tx->alto;
                textura_elegir_mip(tx, dev_w, dev_h, &md, &mw, &mh);
                textura_componer_afin(d, md, mw, mh, (ptrdiff_t)mw * 4,
                                      tx->bbox_local, g.m_local_dev, g.area,
                                      g.modo, g.alfa,
                                      g.tiene_mascara ? &g.mascara : NULL);
            } else {
                textura_componer(d, tx, g.area, g.modo, g.alfa,
                                 g.tiene_mascara ? &g.mascara : NULL);
            }
            if (tx->refs > 0) tx->refs--;
            Rect en_padre = rect_vacio();
            if (d->destino)
                en_padre = rect_interseca(
                    rect_trasladar(g.area, -g.origen_anterior.x, -g.origen_anterior.y),
                    rect_lienzo(d->destino));
            d->sucio = rect_union(g.sucio_anterior, en_padre);
        }
        clip_mascara_unref(g.clip_mask);
        if (g.lienzo_mascara)
            lienzo_devolver(d, g.lienzo_mascara, g.sucio_mascara, g.pincel_mascara);
        while (d->n_estado > g.estado_n) dispositivo_restaurar(&d->base);
        if (d->saltar > 0) d->saltar--;
        return;
    }
    if (g.lienzo) {
        Rect sucio_grupo = d->sucio;
        if (g.es_cmyk && g.cmyka && lienzo_formato(g.lienzo) == LIENZO_U8) {
            uint8_t *ld = lienzo_datos(g.lienzo);
            int lpaso = lienzo_paso(g.lienzo);
            int hay_px = 0;
            for (int y = 0; y < g.cmyk_h; y++) {
                const uint8_t *cr = g.cmyka + (size_t)y * (size_t)g.cmyk_w * 5u;
                uint8_t *dr = ld + (size_t)y * (size_t)lpaso;
                for (int x = 0; x < g.cmyk_w; x++) {
                    unsigned a8 = cr[(size_t)x * 5u + 4u];
                    uint8_t *dp = dr + (size_t)x * 4u;
                    if (a8 == 0u) {
                        dp[0] = dp[1] = dp[2] = dp[3] = 0;
                        continue;
                    }
                    hay_px = 1;
                    float inv255 = 1.0f / 255.0f;
                    float c = (float)cr[(size_t)x * 5u + 0u] * inv255;
                    float m = (float)cr[(size_t)x * 5u + 1u] * inv255;
                    float yk = (float)cr[(size_t)x * 5u + 2u] * inv255;
                    float k = (float)cr[(size_t)x * 5u + 3u] * inv255;
                    float a = (float)a8 * inv255;
                    float ik = (1.0f - k) * a;
                    dp[0] = (uint8_t)((1.0f - c) * ik * 255.0f + 0.5f);
                    dp[1] = (uint8_t)((1.0f - m) * ik * 255.0f + 0.5f);
                    dp[2] = (uint8_t)((1.0f - yk) * ik * 255.0f + 0.5f);
                    dp[3] = (uint8_t)a8;
                }
            }
            if (hay_px) sucio_grupo = (Rect){0, 0, (double)g.cmyk_w, (double)g.cmyk_h};
            free(g.cmyka);
            g.cmyka = NULL;
        }
        d->destino = g.anterior;
        d->origen = g.origen_anterior;
        Pintor *pincel_grupo = d->pincel;
        d->pincel = g.pincel_anterior;
        d->pincel_lienzo = g.pincel_lienzo_anterior;
        Rect en_padre = rect_vacio();
        Rect sucio_en_padre = rect_vacio();
        int tex_guardada = 0;
        if (d->destino) {
            en_padre = rect_interseca(
                rect_trasladar(g.area, -g.origen_anterior.x, -g.origen_anterior.y),
                rect_lienzo(d->destino));
            LienzoTrans destino, fuente;
            if (!rect_vacio_p(en_padre) && lienzo_trans_de(d->destino, &destino) &&
                lienzo_trans_de(g.lienzo, &fuente)) {
                int px = (int)floor(g.area.x0 - g.origen_anterior.x);
                int py = (int)floor(g.area.y0 - g.origen_anterior.y);
                int padre_ko = ko_activo(d);
                if (g.fondo_ko) {
                    int cw = g.ko_w, ch = g.ko_h;
                    int x0 = px < 0 ? -px : 0;
                    int y0 = py < 0 ? -py : 0;
                    int x1 = px + cw > destino.ancho ? destino.ancho - px : cw;
                    int y1 = py + ch > destino.alto ? destino.alto - py : ch;
                    if (g.modo == TRANS_NORMAL && g.alfa >= 0.999f && !g.tiene_mascara) {
                        for (int y = y0; y < y1; y++) {
                            if (x1 > x0)
                                memcpy(destino.datos + (ptrdiff_t)(py + y) * destino.zancada +
                                           (ptrdiff_t)(px + x0) * 4,
                                       fuente.datos + (ptrdiff_t)y * fuente.zancada +
                                           (ptrdiff_t)x0 * 4,
                                       (size_t)(x1 - x0) * 4u);
                        }
                    } else if (g.modo == TRANS_NORMAL) {
                        LienzoTrans b0_t;
                        int tiene_b0 = lienzo_trans_de(g.fondo_ko, &b0_t);
                        float ga = g.alfa < 0.f ? 0.f : (g.alfa > 1.f ? 1.f : g.alfa);
                        for (int y = y0; y < y1; y++) {
                            uint8_t *dr = destino.datos + (ptrdiff_t)(py + y) * destino.zancada;
                            const uint8_t *sr = fuente.datos + (ptrdiff_t)y * fuente.zancada;
                            const uint8_t *br = tiene_b0 ? b0_t.datos + (ptrdiff_t)y * b0_t.zancada : NULL;
                            const uint8_t *mr = (g.tiene_mascara && g.mascara.datos && y < g.mascara.alto)
                                                    ? g.mascara.datos + (ptrdiff_t)y * g.mascara.zancada
                                                    : NULL;
                            for (int x = x0; x < x1; x++) {
                                float k = ga * (mr && x < g.mascara.ancho ? (float)mr[x] * (1.f / 255.f) : 1.f);
                                float ik = 1.f - k;
                                uint8_t *dp = dr + (ptrdiff_t)(px + x) * 4;
                                const uint8_t *sp = sr + (ptrdiff_t)x * 4;
                                const uint8_t *bp = br ? br + (ptrdiff_t)x * 4 : dp;
                                for (int c = 0; c < 4; c++) {
                                    float v = ik * (float)bp[c] + k * (float)sp[c] + 0.5f;
                                    dp[c] = v < 0.f ? 0 : (v > 255.f ? 255 : (uint8_t)v);
                                }
                            }
                        }
                    } else {
                        // ponytail: knockout no aislado con /BM != Normal usa
                        // composición directa sin retirada de fondo (§11.4.4).
                        EntrePaso paso;
                        memset(&paso, 0, sizeof paso);
                        paso.lienzo = fuente;
                        paso.lienzo.ancho = cw;
                        paso.lienzo.alto = ch;
                        paso.modo = g.modo;
                        paso.alfa = g.alfa;
                        paso.mascara = g.tiene_mascara ? &g.mascara : NULL;
                        paso.knockout = 1;
                        trans_componer(&destino, &paso, px, py);
                    }
                    // Propagar alfa_g/forma_g del grupo knockout al padre no
                    // aislado (ISO 32000-1 §11.4.6 / borde_en_grupo).
                    GrupoTrans *pg_ko = grupo_destino(d);
                    if (pg_ko && pg_ko->alfa_g) {
                        int pw = pg_ko->b0_w > 0 ? pg_ko->b0_w : pg_ko->ko_w;
                        int ph = pg_ko->b0_h > 0 ? pg_ko->b0_h : pg_ko->ko_h;
                        float ga = g.alfa < 0.f ? 0.f : (g.alfa > 1.f ? 1.f : g.alfa);
                        unsigned op255 = (unsigned)(ga * 255.0f + 0.5f);
                        for (int y = y0; y < y1; y++) {
                            int dy = py + y;
                            if (dy < 0 || dy >= ph) continue;
                            const uint8_t *ar_src =
                                g.alfa_g ? g.alfa_g + (size_t)y * (size_t)g.ko_w : NULL;
                            const uint8_t *fr_src =
                                g.forma_g ? g.forma_g + (size_t)y * (size_t)g.ko_w : NULL;
                            const uint8_t *mr =
                                (g.tiene_mascara && g.mascara.datos && y < g.mascara.alto)
                                    ? g.mascara.datos + (ptrdiff_t)y * g.mascara.zancada
                                    : NULL;
                            uint8_t *ar_dst = pg_ko->alfa_g + (size_t)dy * (size_t)pw;
                            uint8_t *fr_dst =
                                pg_ko->forma_g ? pg_ko->forma_g + (size_t)dy * (size_t)pw : NULL;
                            for (int x = x0; x < x1; x++) {
                                int dx = px + x;
                                if (dx < 0 || dx >= pw) continue;
                                unsigned mv = (mr && x < g.mascara.ancho) ? (unsigned)mr[x] : 255u;
                                if (mv == 0u) continue;
                                unsigned ag_s = ar_src ? (unsigned)ar_src[x] : 0u;
                                if (fr_dst) {
                                    unsigned fg_s = fr_src ? (unsigned)fr_src[x] : ag_s;
                                    if (mv < 255u) fg_s = rastreo_div255(fg_s * mv);
                                    if (fg_s > 0u) {
                                        unsigned u = fr_dst[dx];
                                        fr_dst[dx] = (uint8_t)(u + fg_s - rastreo_div255(u * fg_s));
                                    }
                                }
                                if (ag_s > 0u && op255 > 0u) {
                                    unsigned ae = op255 < 255u ? rastreo_div255(ag_s * op255) : ag_s;
                                    if (mv < 255u) ae = rastreo_div255(ae * mv);
                                    if (ae > 0u) {
                                        if (pg_ko->knockout) {
                                            unsigned f_ko = fr_src ? (unsigned)fr_src[x] : ag_s;
                                            if (mv < 255u) f_ko = rastreo_div255(f_ko * mv);
                                            float fk = (float)f_ko * (1.0f / 255.0f);
                                            float old_a = (float)ar_dst[dx] * (1.0f / 255.0f);
                                            float new_a = (1.0f - fk) * old_a + fk * ((float)ae * (1.0f / 255.0f));
                                            ar_dst[dx] = (uint8_t)(new_a * 255.0f + 0.5f);
                                        } else {
                                            unsigned u = ar_dst[dx];
                                            ar_dst[dx] = (uint8_t)(u + ae - rastreo_div255(u * ae));
                                        }
                                    }
                                }
                            }
                        }
                    }
                    sucio_en_padre = en_padre;
                } else if (g.sin_rotar) {
                    if (!rect_vacio_p(sucio_grupo)) {
                        const uint8_t *comp_datos = fuente.datos;
                        int comp_w = g.bw, comp_h = g.bh;
                        ptrdiff_t comp_paso = fuente.zancada;
                        if (g.cacheable && g.usos >= TEXTURA_USOS_MIN) {
                            int prev_n = d->n_texturas;
                            textura_guardar(d, &g);
                            tex_guardada = 1;
                            if (d->n_texturas > 0) {
                                const Textura *gt = &d->texturas[d->n_texturas - 1];
                                if (d->n_texturas > prev_n ||
                                    (gt->objeto == g.objeto && gt->firma == g.firma &&
                                     gt->ancho == g.bw && gt->alto == g.bh)) {
                                    double bw_loc = g.bbox_local.x1 - g.bbox_local.x0;
                                    double bh_loc = g.bbox_local.y1 - g.bbox_local.y0;
                                    double dev_w = bw_loc * hypot(g.m_local_dev.a, g.m_local_dev.b);
                                    double dev_h = bh_loc * hypot(g.m_local_dev.c, g.m_local_dev.d);
                                    textura_elegir_mip(gt, dev_w, dev_h, &comp_datos, &comp_w, &comp_h);
                                    comp_paso = (ptrdiff_t)comp_w * 4;
                                }
                            }
                        }
                        textura_componer_afin(d, comp_datos, comp_w, comp_h,
                                              comp_paso, g.bbox_local, g.m_local_dev, g.area,
                                              g.modo, g.alfa,
                                              g.tiene_mascara ? &g.mascara : NULL);
                        sucio_en_padre = en_padre;
                    }
                } else if (!rect_vacio_p(sucio_grupo)) {
                    // Recortar la composición al rectángulo realmente pintado
                    // (`sucio_grupo`) para no recorrer megapíxeles vacíos.
                    int gw = pixeles_de(g.area.x1 - g.area.x0);
                    int gh = pixeles_de(g.area.y1 - g.area.y0);
                    if (gw > fuente.ancho) gw = fuente.ancho;
                    if (gh > fuente.alto) gh = fuente.alto;
                    int sx0 = (int)floor(sucio_grupo.x0);
                    int sy0 = (int)floor(sucio_grupo.y0);
                    int sx1 = (int)ceil(sucio_grupo.x1);
                    int sy1 = (int)ceil(sucio_grupo.y1);
                    if (sx0 < 0) sx0 = 0;
                    if (sy0 < 0) sy0 = 0;
                    if (sx1 > gw) sx1 = gw;
                    if (sy1 > gh) sy1 = gh;
                    int comp_ok = (sx0 < sx1 && sy0 < sy1);
                    const MascaraSuave *ms_ptr = NULL;
                    MascaraSuave sub_m = {0, 0, 0, NULL};
                    if (comp_ok && g.tiene_mascara && g.mascara.datos) {
                        if (sx0 >= g.mascara.ancho || sy0 >= g.mascara.alto) {
                            comp_ok = 0;
                        } else {
                            if (sx1 > g.mascara.ancho) sx1 = g.mascara.ancho;
                            if (sy1 > g.mascara.alto) sy1 = g.mascara.alto;
                            if (sx0 >= sx1 || sy0 >= sy1) {
                                comp_ok = 0;
                            } else {
                                sub_m.ancho = sx1 - sx0;
                                sub_m.alto = sy1 - sy0;
                                sub_m.zancada = g.mascara.zancada;
                                sub_m.datos = g.mascara.datos +
                                              (ptrdiff_t)sy0 * g.mascara.zancada +
                                              (ptrdiff_t)sx0;
                                ms_ptr = &sub_m;
                            }
                        }
                    }
                    if (comp_ok) {
                        if (g.fondo_b0 && g.alfa_g) {
                            LienzoTrans b0_t;
                            if (lienzo_trans_de(g.fondo_b0, &b0_t)) {
                                int ry1 = sy1 < g.b0_h ? sy1 : g.b0_h;
                                int rx1 = sx1 < g.b0_w ? sx1 : g.b0_w;
                                for (int y = sy0; y < ry1; y++) {
                                    uint8_t *sr = fuente.datos + (ptrdiff_t)y * fuente.zancada;
                                    const uint8_t *br = b0_t.datos + (ptrdiff_t)y * b0_t.zancada;
                                    const uint8_t *ar = g.alfa_g + (size_t)y * (size_t)g.b0_w;
                                    for (int x = sx0; x < rx1; x++) {
                                        unsigned ag = ar[x];
                                        uint8_t *sp = sr + (ptrdiff_t)x * 4;
                                        if (ag == 0u) {
                                            sp[0] = sp[1] = sp[2] = sp[3] = 0;
                                        } else {
                                            const uint8_t *bp = br + (ptrdiff_t)x * 4;
                                            unsigned inv = 255u - ag;
                                            for (int c = 0; c < 3; c++) {
                                                int v = (int)sp[c] -
                                                        (int)((inv * (unsigned)bp[c] + 127u) / 255u);
                                                sp[c] = (uint8_t)(v < 0 ? 0 : (v > (int)ag ? (int)ag : v));
                                            }
                                            sp[3] = (uint8_t)ag;
                                        }
                                    }
                                }
                            }
                        }
                        LienzoTrans sub_f = fuente;
                        sub_f.ancho = sx1 - sx0;
                        sub_f.alto = sy1 - sy0;
                        sub_f.datos = fuente.datos +
                                      (ptrdiff_t)sy0 * fuente.zancada +
                                      (ptrdiff_t)sx0 * 4;
                        if (padre_ko) {
                            GrupoTrans *pk = grupo_destino(d);
                            Lienzo *pb0 = (pk && !pk->aislado) ? pk->fondo_ko : NULL;
                            LienzoTrans pb0_t;
                            const LienzoTrans *pb0_ptr =
                                (pb0 && lienzo_trans_de(pb0, &pb0_t)) ? &pb0_t : NULL;
                            MascaraSuave sub_forma = {0, 0, 0, NULL};
                            const MascaraSuave *sf_ptr = NULL;
                            if (g.forma_g && sx0 < g.b0_w && sy0 < g.b0_h) {
                                sub_forma.ancho = (sx1 < g.b0_w ? sx1 : g.b0_w) - sx0;
                                sub_forma.alto = (sy1 < g.b0_h ? sy1 : g.b0_h) - sy0;
                                sub_forma.zancada = (ptrdiff_t)g.b0_w;
                                sub_forma.datos = g.forma_g + (ptrdiff_t)sy0 * (ptrdiff_t)g.b0_w +
                                                  (ptrdiff_t)sx0;
                                sf_ptr = &sub_forma;
                            }
                            trans_knockout_mezcla(&destino, pb0_ptr, &sub_f, sf_ptr,
                                                  px + sx0, py + sy0, g.modo, g.alfa,
                                                  ms_ptr);
                        } else {
                            GrupoTrans *pg = grupo_destino(d);
                            if (pg && pg->es_cmyk && pg->cmyka) {
                                trans_componer_cmyk(pg->cmyka, pg->cmyk_w, pg->cmyk_h,
                                                    &sub_f, px + sx0, py + sy0,
                                                    g.modo, g.alfa, ms_ptr);
                            } else {
                                EntrePaso paso;
                                memset(&paso, 0, sizeof paso);
                                paso.lienzo = sub_f;
                                paso.modo = g.modo;
                                paso.alfa = g.alfa;
                                paso.mascara = ms_ptr;
                                paso.aislado = 1;
                                paso.knockout = g.knockout;
                                trans_componer(&destino, &paso, px + sx0, py + sy0);
                                if (pg && pg->alfa_g) {
                                    const uint8_t *fg_sub =
                                        (g.forma_g && sx0 < g.b0_w && sy0 < g.b0_h)
                                            ? g.forma_g + (size_t)sy0 * (size_t)g.b0_w + (size_t)sx0
                                            : NULL;
                                    rastreo_acumular(pg, &sub_f, fg_sub, g.b0_w,
                                                     px + sx0, py + sy0, g.alfa, ms_ptr);
                                }
                            }
                        }
                        Rect dirty_parent = {(double)(px + sx0), (double)(py + sy0),
                                             (double)(px + sx1), (double)(py + sy1)};
                        sucio_en_padre = rect_interseca(dirty_parent, rect_lienzo(d->destino));
                    }
                }
            }
        }
        // Solo la zona realmente compuesta ensucia el lienzo del padre.
        d->sucio = rect_union(g.sucio_anterior, sucio_en_padre);
        // Lo que se repite mucho se guarda como textura antes de reciclar el
        // lienzo: la próxima vez se compone en vez de reinterpretarse.
        if (!tex_guardada && g.cacheable && g.usos >= TEXTURA_USOS_MIN && !rect_vacio_p(sucio_grupo))
            textura_guardar(d, &g);
        Rect sucio_dev = g.fondo_b0 ? (Rect){0, 0, (double)g.b0_w, (double)g.b0_h} : sucio_grupo;
        lienzo_devolver(d, g.lienzo, sucio_dev, pincel_grupo);
    }
    if (g.fondo_ko)
        lienzo_devolver(d, g.fondo_ko, (Rect){0, 0, (double)g.ko_w, (double)g.ko_h}, NULL);
    free(g.alfa_g);
    free(g.forma_g);
    free(g.cmyka);
    if (g.fondo_b0)
        lienzo_devolver(d, g.fondo_b0, (Rect){0, 0, (double)g.b0_w, (double)g.b0_h}, NULL);
    clip_mascara_unref(g.clip_mask);
    if (g.lienzo_mascara)
        lienzo_devolver(d, g.lienzo_mascara, g.sucio_mascara, g.pincel_mascara);
    while (d->n_estado > g.estado_n) dispositivo_restaurar(&d->base);
}

// ------------------------------------------------------------------ vtable y creación

static int dispositivo_saltando(void *base) {
    const DispositivoAnacleto *d = (const DispositivoAnacleto *)base;
    return d && d->saltar > 0;
}

static double dispositivo_escala(void *base) {
    const DispositivoAnacleto *d = (const DispositivoAnacleto *)base;
    if (!d || d->n_estado <= 0) return 1.0;
    const Matriz *m = &d->estado[d->n_estado - 1].ctm;
    double s = fmax(hypot(m->a, m->b), hypot(m->c, m->d));
    return (isfinite(s) && s > 0.0) ? s : 1.0;
}

typedef struct {
    const RutaContenido *r;
    Color color;
    double opacidad;
    double grosor_u;
    int extremo;
    int union_;
    double inglete;
    const double *guion_u;
    int n_guion;
    double fase_u;
    Matriz ctm;
} OpTrazarCtmCtx;

static void trazar_ctm(void *base, const RutaContenido *r, Color color,
                       double opacidad, double grosor_u, int extremo, int union_,
                       double inglete, const double *guion_u, int n_guion,
                       double fase_u, Matriz ctm, const Clip *clip);

static void op_trazar_ctm_cb(DispositivoAnacleto *d, void *ctx) {
    const OpTrazarCtmCtx *o = (const OpTrazarCtmCtx *)ctx;
    trazar_ctm(d, o->r, o->color, o->opacidad, o->grosor_u, o->extremo,
               o->union_, o->inglete, o->guion_u, o->n_guion, o->fase_u, o->ctm,
               NULL);
}

static void trazar_ctm(void *base, const RutaContenido *r, Color color,
                       double opacidad, double grosor_u, int extremo, int union_,
                       double inglete, const double *guion_u, int n_guion,
                       double fase_u, Matriz ctm, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->saltar) return;
    Estado *e = estado_actual(d);
    if (!d->destino || !r) return;
    if (d->celda.sin_color_activo) color = d->celda.color_base;
    Matriz inv;
    if (!matriz_inversa_d(ctm, &inv)) {
        double sc = fmax(hypot(ctm.a, ctm.b), hypot(ctm.c, ctm.d));
        trazar(base, r, color, opacidad, grosor_u * sc, extremo, union_, inglete,
               guion_u, n_guion, fase_u, clip);
        return;
    }
    circ_flush(d);
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;
    int en_ko = ko_activo(d);
    int en_ras = rastreo_activo(d);
    int aislar_el = en_ko || en_ras;
    int clip_rect = clip_todo_rect_alineado(clip, e->ctm);
    double esc_max = fmax(hypot(ctm.a, ctm.b), hypot(ctm.c, ctm.d)) * matriz_escala(e->ctm);
    double lim_ing = (union_ == UNION_MITER && isfinite(inglete) && inglete > 1.0)
                         ? fmin(inglete, 1000.0)
                         : 1.0;
    if (extremo == EXTREMO_CUADRADO) lim_ing = fmax(lim_ing, 1.5);
    double g_margin = grosor_u;
    if (g_margin <= 0.0 && d->escala_tex > 1.0 && esc_max > 1e-12)
        g_margin = d->escala_tex / esc_max;
    double margen = g_margin * esc_max * 0.5 * lim_ing + 2.0;
    Rect caja = caja_transformada(r->caja, e->ctm);
    if (rect_vacio_p(caja)) return;
    caja = (Rect){caja.x0 - margen, caja.y0 - margen, caja.x1 + margen, caja.y1 + margen};
    Rect area = rect_interseca(caja, recorte_operacion(d, e, clip));
    if (rect_vacio_p(area)) return;
    if (!clip_rect || aislar_el) {
        float op = (float)(opacidad < 0.0 ? 0.0 : (opacidad > 1.0 ? 1.0 : opacidad));
        OpTrazarCtmCtx o = {r, color, aislar_el ? 1.0 : opacidad, grosor_u, extremo,
                            union_, inglete, guion_u, n_guion, fase_u, ctm};
        operar_con_mascara_o_ko(d, e, clip, area, !clip_rect, en_ko,
                                aislar_el ? op : 1.0f, op_trazar_ctm_cb, &o);
        return;
    }
    Ruta *ruta = ruta_nueva();
    if (!ruta) {
        anotar_error(d, A_ERR_MEMORIA, "trazar_ctm");
        return;
    }
    for (size_t i = 0; i < r->n; i++) {
        const Segmento *s = &r->seg[i];
        Punto p0 = matriz_aplica(inv, s->p0);
        switch (s->tipo) {
            case SEG_MOVER:
                ruta_mover(ruta, p0.x, p0.y);
                break;
            case SEG_LINEA:
                ruta_linea(ruta, p0.x, p0.y);
                break;
            case SEG_CURVA: {
                Punto p1 = matriz_aplica(inv, s->p1);
                Punto p2 = matriz_aplica(inv, s->p2);
                ruta_curva(ruta, p0.x, p0.y, p1.x, p1.y, p2.x, p2.y);
                break;
            }
            case SEG_CERRAR:
                ruta_cerrar(ruta);
                break;
        }
    }
    Color c = color_con_alfa(color, opacidad);
    Matriz m_dev = matriz_mul(ctm, matriz_lienzo(d, e));
    Rect dst_area = rect_trasladar(area, -d->origen.x, -d->origen.y);
    Pintor *p = pincel_preparar(d, m_dev, c, grosor_u, guion_u, n_guion, fase_u, dst_area);
    if (p) {
        pintor_extremo(p, (TipoExtremo)extremo);
        pintor_union(p, (TipoUnion)union_);
        pintor_limite_miter(p, inglete);
        marcar_sucio(d, area);
        pintor_trazar(p, ruta);
    }
    ruta_libre(ruta);
}

static void dispositivo_grupo_knockout_cb(void *base, int k) {
    dispositivo_siguiente_grupo_knockout((DispositivoAnacleto *)base, k);
}

static void dispositivo_trazar_patron_impl(DispositivoAnacleto *d, const RutaContenido *r,
                                           const PatronRelleno *patron,
                                           double opacidad, double grosor_u,
                                           int extremo, int union_, double inglete,
                                           const double *guion_u, int n_guion,
                                           double fase_u, Matriz ctm,
                                           const Clip *clip) {
    int ptype = (int)pdf_num(pdf_dict_get(patron->objeto, "PatternType"), 1.0);
    if (ptype != 1 && ptype != 2) return;
    const PdfObj *sh = (ptype == 2) ? pdf_dict_get(patron->objeto, "Shading") : NULL;
    if (ptype == 2 && !sh) return;
    circ_flush(d);
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;
    Estado *e = estado_actual(d);
    double n1 = hypot(ctm.a, ctm.b), n2 = hypot(ctm.c, ctm.d);
    double lim_ing = (union_ == UNION_MITER && isfinite(inglete) && inglete > 1.0)
                         ? fmin(inglete, 1000.0)
                         : 1.0;
    if (extremo == EXTREMO_CUADRADO) lim_ing = fmax(lim_ing, 1.5);
    double margen = grosor_u * fmax(n1, n2) * 0.5 * lim_ing + 2.0;
    if (grosor_u <= 0.0 && d->escala_tex > 1.0)
        margen = d->escala_tex * 0.5 * lim_ing + 2.0;
    Rect caja = caja_transformada(r->caja, e->ctm);
    if (rect_vacio_p(caja)) return;
    caja = (Rect){caja.x0 - margen, caja.y0 - margen, caja.x1 + margen, caja.y1 + margen};
    Rect area = rect_interseca(caja, recorte_operacion(d, e, clip));
    if (rect_vacio_p(area)) return;

    Rect dst_area = rect_pixeles(rect_interseca(
        rect_trasladar(area, -d->origen.x, -d->origen.y), rect_lienzo(d->destino)));
    if (rect_vacio_p(dst_area)) return;
    int tx = (int)dst_area.x0, ty = (int)dst_area.y0;
    int tw = pixeles_de(dst_area.x1 - dst_area.x0);
    int th = pixeles_de(dst_area.y1 - dst_area.y0);
    if (tw <= 0 || th <= 0 || (int64_t)tw * th > 16777216) return;

    Lienzo *mask = lienzo_nuevo(tw, th);
    Lienzo *sh_l = lienzo_nuevo(tw, th);
    if (!mask || !sh_l) {
        lienzo_libre(mask);
        lienzo_libre(sh_l);
        return;
    }

    Lienzo *dest_ant = d->destino;
    Punto orig_ant = d->origen;
    Rect sucio_ant = d->sucio;
    Pintor *pincel_ant = d->pincel;
    Lienzo *pl_ant = d->pincel_lienzo;
    Rect clip_ant = e->clip;
    Matriz ctm_ant = e->ctm;
    double op_rel_ant = e->opacidad_relleno;
    Punto orig_tmp = {orig_ant.x + (double)tx, orig_ant.y + (double)ty};
    Rect clip_tmp = rect_trasladar((Rect){0, 0, (double)tw, (double)th},
                                   orig_tmp.x, orig_tmp.y);

    // 1. Render stroke alpha mask onto `mask`.
    d->destino = mask;
    d->origen = orig_tmp;
    d->sucio = rect_vacio();
    d->pincel = NULL;
    d->pincel_lienzo = NULL;
    e->clip = clip_tmp;
    int deforme = (n1 > 0.0 && n2 > 0.0) &&
                  (fabs(ctm.a * ctm.c + ctm.b * ctm.d) > 1e-4 * n1 * n2 ||
                   fabs(n1 - n2) > 1e-4 * fmax(n1, n2));
    if (deforme) {
        trazar_ctm(d, r, (Color){1, 1, 1, 1}, 1.0, grosor_u, extremo, union_,
                   inglete, guion_u, n_guion, fase_u, ctm, clip);
    } else {
        double sc = sqrt(fabs(ctm.a * ctm.d - ctm.b * ctm.c));
        if (!isfinite(sc) || !(sc > 0.0)) sc = 1.0;
        double g_esc[64];
        const double *gp = n_guion > 0 ? guion_u : NULL;
        double fase = fase_u;
        if (gp && sc != 1.0) {
            int ng = n_guion < 64 ? n_guion : 64;
            for (int gi = 0; gi < ng; gi++) g_esc[gi] = guion_u[gi] * sc;
            gp = g_esc;
            fase *= sc;
        }
        trazar(d, r, (Color){1, 1, 1, 1}, 1.0, grosor_u * sc, extremo, union_,
               inglete, gp, n_guion, fase, clip);
    }
    circ_flush(d);
    if (d->pincel) pintor_libre(d->pincel);

    // 2. Render pattern (Type 1 tiling or Type 2 shading) onto `sh_l` using the
    //    pattern-space CTM (d->estado[0].ctm, ISO 32000-1 §8.7.3.1).
    Estado *e_s2 = estado_actual(d);
    d->destino = sh_l;
    d->origen = orig_tmp;
    d->sucio = rect_vacio();
    d->pincel = NULL;
    d->pincel_lienzo = NULL;
    e_s2->clip = clip_tmp;
    e_s2->ctm = d->estado[0].ctm;
    e_s2->opacidad_relleno = 1.0;
    if (ptype == 2) {
        Sombreado so = {sh, patron->matriz};
        sombreado_interno(d, &so, NULL, 1, 0);
    } else {
        Matriz inv_page;
        if (matriz_inversa_d(d->estado[0].ctm, &inv_page)) {
            Punto p0 = matriz_aplica(inv_page, (Punto){clip_tmp.x0, clip_tmp.y0});
            Punto p1 = matriz_aplica(inv_page, (Punto){clip_tmp.x1, clip_tmp.y0});
            Punto p2 = matriz_aplica(inv_page, (Punto){clip_tmp.x1, clip_tmp.y1});
            Punto p3 = matriz_aplica(inv_page, (Punto){clip_tmp.x0, clip_tmp.y1});
            if (isfinite(p0.x) && isfinite(p0.y) && isfinite(p1.x) && isfinite(p1.y) &&
                isfinite(p2.x) && isfinite(p2.y) && isfinite(p3.x) && isfinite(p3.y)) {
                Rect rbox = rect_vacio();
                rbox = rect_union(rbox, (Rect){p0.x, p0.y, p0.x, p0.y});
                rbox = rect_union(rbox, (Rect){p1.x, p1.y, p1.x, p1.y});
                rbox = rect_union(rbox, (Rect){p2.x, p2.y, p2.x, p2.y});
                rbox = rect_union(rbox, (Rect){p3.x, p3.y, p3.x, p3.y});
                Segmento rs[5] = {
                    {SEG_MOVER, p0, p0, p0},
                    {SEG_LINEA, p1, p1, p1},
                    {SEG_LINEA, p2, p2, p2},
                    {SEG_LINEA, p3, p3, p3},
                    {SEG_CERRAR, p0, p0, p0},
                };
                RutaContenido rr = {rs, 5, 5, rbox};
                dispositivo_rellenar_patron_impl(d, &rr, REGLA_NO_CERO, patron, NULL);
            }
        }
    }
    circ_flush(d);
    if (d->pincel) pintor_libre(d->pincel);

    d->destino = dest_ant;
    d->origen = orig_ant;
    d->sucio = sucio_ant;
    d->pincel = pincel_ant;
    d->pincel_lienzo = pl_ant;
    // Re-obtener estado_actual(d): los pasos internos pudieron realojar d->estado.
    Estado *e_rest = estado_actual(d);
    e_rest->clip = clip_ant;
    e_rest->ctm = ctm_ant;
    e_rest->opacidad_relleno = op_rel_ant;

    // 3. Composite pattern masked by stroke alpha onto destination.
    float op = (float)(opacidad < 0.0 ? 0.0 : (opacidad > 1.0 ? 1.0 : opacidad));
    if (op > 0.0f && lienzo_formato(dest_ant) == LIENZO_U8 &&
        lienzo_formato(mask) == LIENZO_U8 && lienzo_formato(sh_l) == LIENZO_U8) {
        GrupoTrans *gd = grupo_destino(d);
        uint8_t *ag = gd ? gd->alfa_g : NULL;
        uint8_t *fg = gd ? gd->forma_g : NULL;
        int gw = gd ? gd->b0_w : 0;
        int gh = gd ? gd->b0_h : 0;
        unsigned op255 = (unsigned)(op * 255.0f + 0.5f);
        uint8_t *dst = lienzo_datos(dest_ant);
        int dp = lienzo_paso(dest_ant);
        const uint8_t *mb = lienzo_datos_const(mask);
        int mp = lienzo_paso(mask);
        const uint8_t *sb = lienzo_datos_const(sh_l);
        int sp = lienzo_paso(sh_l);
        for (int y = 0; y < th; y++) {
            uint8_t *dr = dst + (size_t)(ty + y) * (size_t)dp + (size_t)tx * 4u;
            const uint8_t *mr = mb + (size_t)y * (size_t)mp;
            const uint8_t *sr = sb + (size_t)y * (size_t)sp;
            int dy = ty + y;
            int en_y = (ag && dy >= 0 && dy < gh);
            uint8_t *ar = en_y ? ag + (size_t)dy * (size_t)gw : NULL;
            uint8_t *fgr = (en_y && fg) ? fg + (size_t)dy * (size_t)gw : NULL;
            for (int x = 0; x < tw; x++) {
                uint8_t ma = mr[x * 4 + 3];
                if (!ma) continue;
                uint8_t sa = sr[x * 4 + 3];
                if (!sa) continue;
                float f = ((float)ma * (1.0f / 255.0f)) * op;
                float src_a = ((float)sa * (1.0f / 255.0f)) * f;
                float ic = 1.0f - src_a;
                uint8_t *q = dr + (size_t)x * 4u;
                float ro = (float)sr[x * 4 + 0] * f + ic * (float)q[0] + 0.5f;
                float go = (float)sr[x * 4 + 1] * f + ic * (float)q[1] + 0.5f;
                float bo = (float)sr[x * 4 + 2] * f + ic * (float)q[2] + 0.5f;
                float ao = src_a * 255.0f + ic * (float)q[3] + 0.5f;
                q[0] = (uint8_t)(ro > 255.0f ? 255.0f : ro);
                q[1] = (uint8_t)(go > 255.0f ? 255.0f : go);
                q[2] = (uint8_t)(bo > 255.0f ? 255.0f : bo);
                q[3] = (uint8_t)(ao > 255.0f ? 255.0f : ao);
                if (en_y && tx + x >= 0 && tx + x < gw) {
                    int dx = tx + x;
                    unsigned sfa = rastreo_div255((unsigned)sa * (unsigned)ma);
                    if (fgr && sfa > 0u) {
                        unsigned u = fgr[dx];
                        fgr[dx] = (uint8_t)(u + sfa - rastreo_div255(u * sfa));
                    }
                    unsigned ae = rastreo_div255(sfa * op255);
                    if (ae > 0u) {
                        unsigned u = ar[dx];
                        ar[dx] = (uint8_t)(u + ae - rastreo_div255(u * ae));
                    }
                }
            }
        }
        marcar_sucio(d, area);
    }
    lienzo_libre(mask);
    lienzo_libre(sh_l);
}

static void dispositivo_trazar_patron(void *base, const RutaContenido *r,
                                      const PatronRelleno *patron,
                                      double opacidad, double grosor_u,
                                      int extremo, int union_, double inglete,
                                      const double *guion_u, int n_guion,
                                      double fase_u, Matriz ctm,
                                      const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d || d->saltar || !d->destino || !r || !patron || !patron->objeto) return;
    const PdfObj *obj = patron->objeto;
    if (!ciclo_entrar(d, obj)) return;
    dispositivo_trazar_patron_impl(d, r, patron, opacidad, grosor_u, extremo, union_,
                                   inglete, guion_u, n_guion, fase_u, ctm, clip);
    ciclo_salir(d, obj);
}

static const Dispositivo VTABLE = {
    .rellenar = rellenar,
    .trazar = trazar,
    .recortar = recortar,
    .texto = texto,
    .imagen = imagen,
    .sombreado = sombreado,
    .grupo_inicio = grupo_inicio,
    .grupo_fin = grupo_fin,
    .rellenar_patron = dispositivo_rellenar_patron,
    .saltando = dispositivo_saltando,
    .escala_dispositivo = dispositivo_escala,
    .grupo_knockout = dispositivo_grupo_knockout_cb,
    .trazar_ctm = trazar_ctm,
    .trazar_patron = dispositivo_trazar_patron,
};

Dispositivo *dispositivo_nuevo(Lienzo *lienzo, Pool *pool) {
    DispositivoAnacleto *d = a_calloc(1, sizeof *d);
    if (!d) return NULL;
    d->base = VTABLE;
    d->lienzo = lienzo;
    d->destino = lienzo;
    d->origen = (Punto){0, 0};
    d->pool = pool;
    d->escala_tex = 1.0;
    d->sucio = rect_vacio();
    if (!estado_empujar(d)) {
        dispositivo_libre(&d->base);
        return NULL;
    }
    return &d->base;
}

void dispositivo_reiniciar(Dispositivo *base, Lienzo *lienzo) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    // Cierra grupos que hayan quedado abiertos (p. ej. si la página falló a
    // mitad): devuelve sus lienzos y deshace su estado antes de soltar el
    // lienzo anterior.
    while (d->n_grupos > 0) grupo_fin(d);
    // Vuelca lo que quedara a medias del acumulador circular sobre el lienzo
    // anterior (aún vivo) y reinicia su estado.
    circ_flush(d);
    d->circ_activo = 0;
    d->circ_es_poly = 0;
    d->circ_destino = NULL;
    d->ult_circ_valido = 0;
    d->ult_poly_valido = 0;
    d->hay_recorte_forma = 0;
    d->sig_knockout = 0;
    d->trazo_rep_activo = 0;
    d->trazo_rep_destino = NULL;
    d->im_sub_activo = 0;
    d->im_sub_destino = NULL;
    d->im_sub_cov_y0 = 0.0;
    d->im_sub_cov_y1 = -1.0;
    d->im_sub_last_obj = NULL;
    d->im_sub_last_w = 0;
    d->glifo_sub_activo = 0;
    d->glifo_sub_destino = NULL;
    d->glifo_sub_x0 = 0;
    d->glifo_sub_y0 = 0;
    d->glifo_sub_x1 = -1;
    d->glifo_sub_y1 = -1;
    d->en_cmyk_op = 0;
    d->ciclo_prof = 0;
    clip_mascara_unref(d->clip_mask);
    d->clip_mask = NULL;
    // Conserva texturas de Form XObjects con objeto PDF entre páginas del
    // mismo documento (p. ej. cenefa compartida de pergamino); descarta las
    // anónimas que no pueden casar en otra página.
    for (int i = d->n_texturas - 1; i >= 0; i--) {
        if (!d->texturas[i].objeto) textura_soltar(d, i);
    }
    pat_cell_cache_limpiar(d);
    d->ultimo_error = A_OK;
    // Los pintores de banda y el pincel están ligados a un lienzo concreto: si
    // cambia, se sueltan para no quedarse con punteros al viejo.
    for (int i = 0; i < BANDAS_MAX; i++) {
        if (!d->pintores_banda[i]) continue;
        if (d->pintores_banda_lienzo[i] != lienzo) {
            pintor_libre(d->pintores_banda[i]);
            d->pintores_banda[i] = NULL;
            d->pintores_banda_lienzo[i] = NULL;
        } else {
            pintor_clip_reiniciar(d->pintores_banda[i]);
        }
    }
    if (d->pincel) {
        if (d->pincel_lienzo != lienzo) {
            pintor_libre(d->pincel);
            d->pincel = NULL;
            d->pincel_lienzo = NULL;
        } else {
            pintor_clip_reiniciar(d->pincel);
        }
    }
    d->lienzo = lienzo;
    d->destino = lienzo;
    d->origen = (Punto){0, 0};
    d->saltar = 0;
    d->escala_tex = 1.0;
    d->sucio = rect_vacio();
    // Pila de estado nueva: estado_empujar la inicializa con CTM identidad,
    // recorte de la página entera (vacío si el lienzo es NULL) y colores por
    // defecto.
    d->n_estado = 0;
    estado_empujar(d);
    // La arena de guiones solo la referencian los estados: vaciada la pila, se
    // suelta para que no crezca página tras página.
    GuionBloque *guion = d->guiones;
    while (guion) {
        GuionBloque *siguiente = guion->siguiente;
        free(guion->valores);
        free(guion);
        guion = siguiente;
    }
    d->guiones = NULL;
}

void dispositivo_libre(Dispositivo *base) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    circ_flush(d);
    free(d->circ_l);
    free(d->circ_r);
    free(d->poly_n);
    free(d->poly_x0);
    free(d->poly_x1);
    free(d->poly_cn);
    free(d->poly_cx);
    free(d->poly_cd);
    free(d->circ_acc);
    clip_mascara_unref(d->guion_clip_mask);
    d->guion_clip_mask = NULL;
    free(d->guion_acc);
    free(d->im_sub_acc);
    free(d->im_sub_last_rgba);
    free(d->glifo_sub_acc);
    free((void *)d->ciclo_objs);
    clip_mascara_unref(d->punto_clip_mask);
    d->punto_clip_mask = NULL;
    free(d->punto_mask);
    clip_mascara_unref(d->clip_mask);
    d->clip_mask = NULL;
    for (int i = 0; i < BANDAS_MAX; i++) pintor_libre(d->pintores_banda[i]);
    free(d->sombra_cache_datos);
    for (int i = 0; i < d->n_libres; i++) {
        pintor_libre(d->libres[i].pincel);
        lienzo_libre(d->libres[i].lienzo);
    }
    free(d->libres);
    free(d->estado);
    for (size_t i = 0; i < d->n_grupos; i++) free(d->grupos[i].cmyka);
    free(d->grupos);
    GuionBloque *guion = d->guiones;
    while (guion) {
        GuionBloque *siguiente = guion->siguiente;
        free(guion->valores);
        free(guion);
        guion = siguiente;
    }
    for (size_t i = 0; i < d->n_fuentes; i++) fuente_guardada_libre(&d->fuentes[i]);
    free(d->fuentes);
    for (int i = 0; i < 3; i++) fuente_libre(d->cjk_fuente[i]);
    for (size_t i = 0; i < d->n_sombras; i++) {
        sombra_destruir(d->sombras[i].sombra);
        if (d->sombras[i].sombra_directa) sombra_destruir(d->sombras[i].sombra_directa);
        sombra_pdf_libre(&d->sombras[i].datos);
    }
    free(d->sombras);
    for (int i = 0; i < d->n_texturas; i++) {
        free(d->texturas[i].datos);
        textura_mip_liberar(&d->texturas[i]);
    }
    free(d->texturas);
    pat_cell_cache_limpiar(d);
    img_cache_limpiar(d);
    if (d->pintor_patron) pintor_patron_libre(d->pintor_patron);
    for (int i = 0; i < d->n_patrones; i++) {
        patron_libre(d->patrones[i].patron);
        free(d->patrones[i].contenido);
        free(d->patrones[i].tex);
    }
    free(d->patrones);
    for (int i = 0; i < d->n_pat_dag; i++) {
        pat_dag_cmds_liberar(d->pat_dag[i].cmds, d->pat_dag[i].n_cmds);
        free(d->pat_dag[i].grid_ux);
        free(d->pat_dag[i].grid_uy);
        free(d->pat_dag[i].grid_top);
        free(d->pat_dag[i].cell_rgba);
    }
    free(d->pat_dag);
    if (d->pincel) pintor_libre(d->pincel);
    if (d->glifo_pintor) pintor_libre(d->glifo_pintor);
    if (d->glifo_scratch) lienzo_libre(d->glifo_scratch);
    if (d->media_pincel) pintor_libre(d->media_pincel);
    if (d->media_lienzo) lienzo_libre(d->media_lienzo);
    free(d->afin_buf);
    free(d);
}

#ifdef ANACLETO_PRUEBAS
unsigned long dispositivo_texturas_reutilizadas(const Dispositivo *base) {
    const DispositivoAnacleto *d = (const DispositivoAnacleto *)base;
    return d ? d->texturas_reutilizadas : 0;
}
#endif

// ------------------------------------------------------------------ estado

void dispositivo_documento(Dispositivo *base, PdfDoc *doc) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    if (d->doc != doc) {
        for (int i = 0; i < d->n_texturas; i++) {
            free(d->texturas[i].datos);
            textura_mip_liberar(&d->texturas[i]);
        }
        d->n_texturas = 0;
        d->textura_bytes = 0;
        d->textura_orden = 0;
        memset(d->pendientes, 0, sizeof d->pendientes);
        pat_cell_cache_limpiar(d);
        img_cache_limpiar(d);
        d->im_sub_last_obj = NULL;
        d->im_sub_last_w = 0;
        d->doc = doc;
    }
}

void dispositivo_matriz(Dispositivo *base, Matriz m) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    Estado *e = estado_actual(d);
    // Como cm: la nueva matriz se aplica a la coordenada de usuario antes que
    // la CTM ya vigente.
    e->ctm = matriz_mul(m, e->ctm);
}

void dispositivo_recortar_rect(Dispositivo *base, Rect r) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d || rect_vacio_p(r) || !rect_finito(r)) return;
    Estado *e = estado_actual(d);
    Rect c = caja_transformada(r, e->ctm);
    e->clip = rect_interseca(e->clip, c);
}

void dispositivo_color_relleno(Dispositivo *base, Color c) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d) estado_actual(d)->relleno = c;
}

void dispositivo_color_trazo(Dispositivo *base, Color c) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d) estado_actual(d)->trazo = c;
}

void dispositivo_grosor(Dispositivo *base, double grosor) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d) estado_actual(d)->grosor = grosor;
}

void dispositivo_guion(Dispositivo *base, const double *guion, int n, double fase) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d || d->saltar) return;  // su arena no crece por contenido ya dibujado
    Estado *e = estado_actual(d);
    e->guion = guion_guardar(d, guion, n);
    e->nguion = e->guion ? n : 0;
    e->fase = fase;
}

void dispositivo_opacidad(Dispositivo *base, double relleno, double trazo) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    Estado *e = estado_actual(d);
    e->opacidad_relleno = relleno;
    e->opacidad_trazo = trazo;
}

void dispositivo_fuente(Dispositivo *base, Fuente *f, double tamano) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    Estado *e = estado_actual(d);
    e->fuente = f;
    e->tamano = tamano;
}

void dispositivo_modo_render(Dispositivo *base, int modo) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d) estado_actual(d)->modo_render = modo;
}

void dispositivo_siguiente_grupo_knockout(DispositivoAnacleto *d, int k) {
    if (d) d->sig_knockout = k ? 1 : 0;
}
