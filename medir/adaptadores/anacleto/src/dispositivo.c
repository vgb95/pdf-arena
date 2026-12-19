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
#define FUNCION_MAX_DIM 8
#define PATRON_PROFUNDIDAD 64
#define MASCARA_PROFUNDIDAD 8  // /SMask anidadas como mucho

// Caché de texturas de grupos repetidos (ver la sección de texturas).
// Cubre varios niveles de Form XObjects anidados con distintas escalas.
#define TEXTURAS_MAX 128
#define TEXTURA_BYTES_MAX (128u * 1024 * 1024)  // presupuesto total
#define TEXTURA_USOS_MIN 1   // guarda al primer renderizado para reutilizar desde el 2º
#define TEXTURA_LADO_MIN 1   // cachea incluso formas subpíxel (clave en fractales profundos)
#define TEXTURA_CLASE 64     // el tamaño pedido se cuantiza a múltiplos de 64
#define TEXTURA_PENDIENTES 16  // contadores de usos por clave (correspondencia directa)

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
} Estado;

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
    size_t bytes;
    uint64_t orden;        // para el desalojo FIFO
} Textura;

// Un contador de usos por clave: cuántas veces se ha pedido ya un grupo con esa
// firma. Tabla pequeña y de correspondencia directa (la firma módulo el tamaño):
// una colisión solo pierde una cuenta, nunca dibuja mal.
typedef struct {
    uint64_t firma;
    unsigned usos;
} Pendiente;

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
    Pintor *pincel_mascara;   // pintor aparcado de ese lienzo
    int tiene_mascara;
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
    Textura *textura;            // textura reutilizada (el contenido no se pinta)
    int saltado;                 // el contenido del grupo se omite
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

// Una fuente cargada y el flujo del que salió, que debe seguir vivo.
typedef struct {
    const PdfObj *objeto;
    Fuente *fuente;
    uint8_t *datos;
} FuenteGuardada;

// Función PDF (tipos 0, 2, 3 y 4) ya preparada para evaluarse.
typedef struct FuncionPdf FuncionPdf;
struct FuncionPdf {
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
    // Tipo 3 (concatenada).
    FuncionPdf *hijos[FUNCION_MAX_DIM];
    int n_hijos;
    double limites[FUNCION_MAX_DIM];
    double codifica_hijos[2 * FUNCION_MAX_DIM];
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

// Todo lo que vive durante un sombreado: funciones, flujos y espacio de color.
typedef struct {
    FuncionPdf *funciones;
    Flujo *flujos;
    FuncionPdf *funcion;  // la del /Function del sombreado
    ColorEspacio *espacio;
} SombraPdf;

// Contexto del evaluador de funciones que espera sombra.h.
typedef struct {
    FuncionPdf *funcion;
    int ncomp;
} EvalSombra;

// Un sombreado preparado: la Sombra y todo lo que su definición referencia
// (funciones, flujos y espacio de color) viven hasta destruir el dispositivo.
typedef struct {
    const PdfObj *objeto;
    Sombra *sombra;
    SombraPdf datos;
    FuncionPdf *funcion;
    int ncomp;
    int es_malla5;
    Matriz matriz;
} SombraGuardada;

struct DispositivoAnacleto;

// Contexto de una celda de patrón: el dispositivo y la profundidad actual.
typedef struct {
    struct DispositivoAnacleto *d;
    int profundidad;
    Color color_base;  // color del espacio base para un patrón incoloro
    int sin_color;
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
    Color media;
    int tiene_media;
    int calculando_media;
} PatronConstruido;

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
    // Acumulador incremental de recortes circulares consecutivos seguidos de
    // rellenos opacos (coste O(W*H) total en vez de O(N*W*H)).
    int ult_circ_valido;
    double ult_circ_cx, ult_circ_cy, ult_circ_r;
    int circ_activo;
    int circ_w, circ_h;
    int circ_y0, circ_y1;
    uint32_t circ_color;
    size_t circ_n_clips;
    Lienzo *circ_destino;
    float *circ_l, *circ_r;
    // Pintores reutilizables por banda (evita miles de pintor_nuevo/libre en líneas).
    Pintor *pintores_banda[BANDAS_MAX];
    Lienzo *pintores_banda_lienzo[BANDAS_MAX];
    // Caché de un solo elemento para mallas tipo 5 reutilizadas (p. ej. como /SMask).
    const PdfObj *sombra_cache_obj;
    Matriz sombra_cache_m;
    int sombra_cache_w, sombra_cache_h;
    uint8_t *sombra_cache_datos;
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

void dispositivo_restaurar(Dispositivo *base) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d || d->n_estado <= 1) return;
    circ_flush(d);
    d->ult_circ_valido = 0;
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
static void marcar_sucio(DispositivoAnacleto *d, Rect area) {
    if (!d->destino) return;
    Rect r = rect_interseca(area, rect_trasladar(rect_lienzo(d->destino), d->origen.x, d->origen.y));
    if (rect_vacio_p(r)) return;
    d->sucio = rect_union(d->sucio, rect_trasladar(r, -d->origen.x, -d->origen.y));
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
                              const Grupo *grupo, Rect zona, Rect area, int sin_rotar) {
    uint64_t h = UINT64_C(1469598103934665603);
    if (!grupo->objeto) h = clave_mezcla(h, (uint64_t)d->profundidad_mascara);
    h = clave_mezcla(h, (uint64_t)(uintptr_t)grupo->objeto);
    h = clave_mezcla(h, (uint64_t)(uintptr_t)grupo->mascara);
    h = clave_mezcla(h, (uint64_t)(sin_rotar != 0));
    // El modo de fusión y el alfa del grupo se aplican al componer, no al
    // dibujar su lienzo aislado, así que dos usos con distinto /BM o /ca
    // comparten la misma textura.
    if (!grupo->objeto) {
        h = clave_mezcla(h, (uint64_t)trans_modo_por_nombre(grupo->fusion));
        h = clave_mezcla(h, clave_escala(grupo->alfa, 255.0));
    }
    h = clave_mezcla(h, (uint64_t)(grupo->mascara != NULL));
    h = clave_mezcla(h, (uint64_t)(grupo->mascara_luminancia != 0));
    h = clave_mezcla(h, (uint64_t)(grupo->aislado != 0));
    h = clave_mezcla(h, (uint64_t)(grupo->knockout != 0));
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
    h = clave_mezcla(h, bits_double(e->relleno.r));
    h = clave_mezcla(h, bits_double(e->relleno.g));
    h = clave_mezcla(h, bits_double(e->relleno.b));
    h = clave_mezcla(h, bits_double(e->relleno.a));
    h = clave_mezcla(h, bits_double(e->trazo.r));
    h = clave_mezcla(h, bits_double(e->trazo.g));
    h = clave_mezcla(h, bits_double(e->trazo.b));
    h = clave_mezcla(h, bits_double(e->trazo.a));
    h = clave_mezcla(h, bits_double(e->grosor));
    h = clave_mezcla(h, (uint64_t)e->nguion);
    for (int i = 0; i < e->nguion; i++) h = clave_mezcla(h, bits_double(e->guion[i]));
    h = clave_mezcla(h, bits_double(e->fase));
    h = clave_mezcla(h, bits_double(e->opacidad_relleno));
    h = clave_mezcla(h, bits_double(e->opacidad_trazo));
    h = clave_mezcla(h, (uint64_t)(uintptr_t)e->fuente);
    h = clave_mezcla(h, bits_double(e->tamano));
    h = clave_mezcla(h, (uint64_t)e->modo_render);
    return h;
}

// Índice de la textura más vieja (la primera que se guardó).
static int textura_mas_vieja(const DispositivoAnacleto *d) {
    int vieja = 0;
    for (int i = 1; i < d->n_texturas; i++)
        if (d->texturas[i].orden < d->texturas[vieja].orden) vieja = i;
    return vieja;
}

// Suelta la textura i. El hueco lo llena la última: el orden FIFO lo lleva
// `orden`, no la posición en la lista.
static void textura_soltar(DispositivoAnacleto *d, int i) {
    Textura *t = &d->texturas[i];
    free(t->datos);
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
    while (d->n_texturas > 0 && d->textura_bytes + bytes > TEXTURA_BYTES_MAX)
        textura_soltar(d, textura_mas_vieja(d));
    if (d->n_texturas == d->cap_texturas) {
        if (d->cap_texturas >= TEXTURAS_MAX) {
            textura_soltar(d, textura_mas_vieja(d));
        } else {
            int nc = d->cap_texturas ? d->cap_texturas * 2 : 1;
            if (nc > TEXTURAS_MAX) nc = TEXTURAS_MAX;
            Textura *p = a_realloc(d->texturas, (size_t)nc * sizeof *p);
            if (!p) {
                free(datos);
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
    t->bytes = bytes;
    t->orden = ++d->textura_orden;
    d->textura_bytes += bytes;
}

// Compone la textura sobre el destino actual, reescalada al área pedida, con
// el modo y el alfa del grupo. Se hace al cerrar el grupo, así que respeta el
// orden del flujo.
static void textura_componer(DispositivoAnacleto *d, const Textura *t, Rect area,
                             ModoFusion modo, float alfa) {
    if (!d->destino || !t || rect_vacio_p(area)) return;
    LienzoTrans destino;
    if (!lienzo_trans_de(d->destino, &destino)) return;
    int w = pixeles_de(area.x1 - area.x0);
    int h = pixeles_de(area.y1 - area.y0);
    if (w <= 0 || h <= 0) return;
    int x = (int)floor(area.x0 - d->origen.x);
    int y = (int)floor(area.y0 - d->origen.y);
    if (w == t->ancho && h == t->alto) {
        LienzoTrans fuente = {t->ancho, t->alto, (ptrdiff_t)t->ancho * 4, t->datos};
        trans_mezcla(&destino, &fuente, x, y, modo, alfa, NULL);
        return;
    }
    // Reescalado bilineal sobre el color premultiplicado: el alfa también se
    // interpola y el color sigue siendo como mucho el alfa.
    uint8_t *tmp = a_malloc((size_t)w * (size_t)h * 4);
    if (!tmp) return;
    for (int fy = 0; fy < h; fy++) {
        double sy = ((double)fy + 0.5) * t->alto / h - 0.5;
        int y0 = (int)floor(sy);
        double fyf = sy - y0;
        int y1 = y0 + 1;
        if (y0 < 0) {
            y0 = 0;
            fyf = 0;
        }
        if (y0 >= t->alto) y0 = t->alto - 1;
        if (y1 >= t->alto) y1 = t->alto - 1;
        for (int fx = 0; fx < w; fx++) {
            double sx = ((double)fx + 0.5) * t->ancho / w - 0.5;
            int x0 = (int)floor(sx);
            double fxf = sx - x0;
            int x1 = x0 + 1;
            if (x0 < 0) {
                x0 = 0;
                fxf = 0;
            }
            if (x0 >= t->ancho) x0 = t->ancho - 1;
            if (x1 >= t->ancho) x1 = t->ancho - 1;
            const uint8_t *p00 = t->datos + ((size_t)y0 * t->ancho + x0) * 4;
            const uint8_t *p10 = t->datos + ((size_t)y0 * t->ancho + x1) * 4;
            const uint8_t *p01 = t->datos + ((size_t)y1 * t->ancho + x0) * 4;
            const uint8_t *p11 = t->datos + ((size_t)y1 * t->ancho + x1) * 4;
            uint8_t *out = tmp + ((size_t)fy * w + fx) * 4;
            for (int c = 0; c < 4; c++) {
                double arriba = p00[c] + (p10[c] - p00[c]) * fxf;
                double abajo = p01[c] + (p11[c] - p01[c]) * fxf;
                double v = arriba + (abajo - arriba) * fyf;
                out[c] = (uint8_t)(v + 0.5);
            }
        }
    }
    LienzoTrans fuente = {w, h, (ptrdiff_t)w * 4, tmp};
    trans_mezcla(&destino, &fuente, x, y, modo, alfa, NULL);
    free(tmp);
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
    uint8_t tmp_pila[4096 * 4];
    uint8_t *tmp;
    int tmp_en_pila = (size_t)w * (size_t)h <= 4096;
    if (tmp_en_pila) {
        tmp = tmp_pila;
        memset(tmp_pila, 0, (size_t)w * (size_t)h * 4);
    } else {
        size_t npix = (size_t)w * (size_t)h;
        if (h > 0 && npix / (size_t)h != (size_t)w) return;
        if (npix > SIZE_MAX / 4u) return;
        size_t need = npix * 4u;
        if (need > d->afin_cap) {
            uint8_t *nbuf = a_realloc(d->afin_buf, need);
            if (!nbuf) return;
            d->afin_buf = nbuf;
            d->afin_cap = need;
        }
        tmp = d->afin_buf;
        if (!tmp) return;
        memset(tmp, 0, need);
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
                unsigned fxf, fyf;
                if (x0 < 0) {
                    x0 = 0;
                    fxf = 0;
                } else {
                    int64_t frac = tx_fp - ((int64_t)x0 << 16) + 128;
                    fxf = frac < 0 ? 0u : (unsigned)((uint64_t)frac >> 8);
                    if (fxf > 256u) fxf = 256u;
                }
                if (y0 < 0) {
                    y0 = 0;
                    fyf = 0;
                } else {
                    int64_t frac = ty_fp - ((int64_t)y0 << 16) + 128;
                    fyf = frac < 0 ? 0u : (unsigned)((uint64_t)frac >> 8);
                    if (fyf > 256u) fyf = 256u;
                }
                if (x0 >= tw) x0 = tw - 1;
                if (y0 >= th) y0 = th - 1;
                int x1 = x0 + 1, y1 = y0 + 1;
                if (x1 < 0) x1 = 0;
                if (x1 >= tw) x1 = tw - 1;
                if (y1 < 0) y1 = 0;
                if (y1 >= th) y1 = th - 1;
                const uint8_t *p00 = datos + (size_t)y0 * (size_t)tpaso + (size_t)x0 * 4;
                const uint8_t *p10 = datos + (size_t)y0 * (size_t)tpaso + (size_t)x1 * 4;
                const uint8_t *p01 = datos + (size_t)y1 * (size_t)tpaso + (size_t)x0 * 4;
                const uint8_t *p11 = datos + (size_t)y1 * (size_t)tpaso + (size_t)x1 * 4;
                unsigned w00 = (256u - fxf) * (256u - fyf);
                unsigned w10 = fxf * (256u - fyf);
                unsigned w01 = (256u - fxf) * fyf;
                unsigned w11 = fxf * fyf;
                for (int c = 0; c < 4; c++) {
                    out[c] = (uint8_t)((p00[c] * w00 + p10[c] * w10 + p01[c] * w01 +
                                        p11[c] * w11 + 32768u) >> 16);
                }
            }
        } else {
            for (int fx = 0; fx < w; fx++, tx += dtx, ty += dty, out += 4) {
                if (tx < -0.5 || tx >= (double)tw - 0.5 || ty < -0.5 || ty >= (double)th - 0.5)
                    continue;
                int x0 = (int)floor(tx), y0 = (int)floor(ty);
                float fxf = (float)(tx - x0), fyf = (float)(ty - y0);
                int x1 = x0 + 1, y1 = y0 + 1;
                if (x0 < 0) { x0 = 0; fxf = 0.0f; }
                if (x0 >= tw) x0 = tw - 1;
                if (x1 < 0) x1 = 0;
                if (x1 >= tw) x1 = tw - 1;
                if (y0 < 0) { y0 = 0; fyf = 0.0f; }
                if (y0 >= th) y0 = th - 1;
                if (y1 < 0) y1 = 0;
                if (y1 >= th) y1 = th - 1;
                const uint8_t *p00 = datos + (size_t)y0 * (size_t)tpaso + (size_t)x0 * 4;
                const uint8_t *p10 = datos + (size_t)y0 * (size_t)tpaso + (size_t)x1 * 4;
                const uint8_t *p01 = datos + (size_t)y1 * (size_t)tpaso + (size_t)x0 * 4;
                const uint8_t *p11 = datos + (size_t)y1 * (size_t)tpaso + (size_t)x1 * 4;
                for (int c = 0; c < 4; c++) {
                    float arriba = (float)p00[c] + (float)(p10[c] - p00[c]) * fxf;
                    float abajo = (float)p01[c] + (float)(p11[c] - p01[c]) * fxf;
                    float v = arriba + (abajo - arriba) * fyf;
                    out[c] = (uint8_t)(v + 0.5f);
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

// Bandas en que se parte una forma: solo si cubre muchas filas y hay pool.
static int bandas_para(const DispositivoAnacleto *d, Rect area) {
    if (!d->pool) return 1;
    double alto = area.y1 - area.y0;
    if (alto < FILAS_POR_BANDA) return 1;
    int nucleos = pool_nucleos(d->pool);
    if (nucleos < 2) return 1;
    int n = (int)(alto / FILAS_POR_BANDA);
    if (n > nucleos) n = nucleos;
    if (n > BANDAS_MAX) n = BANDAS_MAX;
    return n < 1 ? 1 : n;
}

// ------------------------------------------------------------------ pintado

// Prepara el pintor del destino con un recorte en coordenadas del lienzo.
static Pintor *pincel_preparar(DispositivoAnacleto *d, Matriz m, Color color, double grosor,
                               const double *guion, int nguion, double fase, Rect recorte) {
    Pintor *p = pincel_de(d);
    if (!p) return NULL;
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

static inline void mezclar_px_opaco(uint8_t *px, uint32_t rgba, float cov) {
    if (cov <= 0.0f) return;
    if (cov >= 0.999f) {
        memcpy(px, &rgba, 4);
        return;
    }
    float sr = (float)(rgba & 255u);
    float sg = (float)((rgba >> 8) & 255u);
    float sb = (float)((rgba >> 16) & 255u);
    float ic = 1.0f - cov;
    float r = cov * sr + ic * px[0] + 0.5f;
    float g = cov * sg + ic * px[1] + 0.5f;
    float b = cov * sb + ic * px[2] + 0.5f;
    float a = cov * 255.0f + ic * px[3] + 0.5f;
    px[0] = (uint8_t)(r > 255.0f ? 255.0f : r);
    px[1] = (uint8_t)(g > 255.0f ? 255.0f : g);
    px[2] = (uint8_t)(b > 255.0f ? 255.0f : b);
    px[3] = (uint8_t)(a > 255.0f ? 255.0f : a);
}

static void circ_pintar_tramo(uint8_t *fila, int w, float x0, float x1, uint32_t rgba) {
    if (x0 < 0.0f) x0 = 0.0f;
    if (x1 > (float)w) x1 = (float)w;
    if (!(x1 > x0)) return;
    int i0 = (int)x0;
    int i1 = (int)x1;
    if (i0 == i1) {
        if (i0 < w) mezclar_px_opaco(fila + i0 * 4, rgba, x1 - x0);
        return;
    }
    int ini = i0;
    if (x0 > (float)i0) {
        mezclar_px_opaco(fila + i0 * 4, rgba, (float)(i0 + 1) - x0);
        ini = i0 + 1;
    }
    int fin = i1 < w ? i1 : w;
    for (int x = ini; x < fin; x++) memcpy(fila + x * 4, &rgba, 4);
    if (i1 < w && x1 > (float)i1)
        mezclar_px_opaco(fila + i1 * 4, rgba, x1 - (float)i1);
}

static void circ_flush(DispositivoAnacleto *d) {
    if (!d || !d->circ_activo) return;
    Lienzo *l = d->circ_destino;
    if (l && lienzo_formato(l) == LIENZO_U8) {
        uint8_t *base = lienzo_datos(l);
        int paso = lienzo_paso(l);
        int w = d->circ_w;
        uint32_t rgba = d->circ_color;
        for (int y = d->circ_y0; y <= d->circ_y1; y++) {
            float wl = d->circ_l[y], wr = d->circ_r[y];
            if (wr > wl) circ_pintar_tramo(base + (size_t)y * (size_t)paso, w, wl, wr, rgba);
        }
    }
    d->circ_activo = 0;
    d->circ_destino = NULL;
    d->circ_n_clips = 0;
}

// ------------------------------------------------------------------ relleno subpíxel

// Aplica ml a un punto: sin giro ni sesgo (transformación diagonal) basta un
// producto por eje y la traslación.
static inline Punto punto_lienzo(Matriz ml, Punto p) {
    if (ml.b == 0.0 && ml.c == 0.0)
        return (Punto){p.x * ml.a + ml.e, p.y * ml.d + ml.f};
    return matriz_aplica(ml, p);
}

static int rellenar_pequeno(DispositivoAnacleto *d, Estado *e, const RutaContenido *r,
                            int regla, Color c, Rect area) {
    if (!d->destino || lienzo_formato(d->destino) != LIENZO_U8) return 0;
    if (!r || r->n < 3 || r->n > 32) return 0;
    double aw = area.x1 - area.x0, ah = area.y1 - area.y0;
    if (!(aw <= 1.5 && ah <= 1.5)) return 0;
    Matriz ml = matriz_lienzo(d, e);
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

static void rellenar(void *base, const RutaContenido *r, int regla, Color color,
                     double opacidad, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->saltar) return;  // contenido de una textura ya dibujada
    Estado *e = estado_actual(d);
    if (!d->destino || !r) return;
    Rect area = rect_interseca(caja_transformada(r->caja, e->ctm),
                               recorte_operacion(d, e, clip));
    if (rect_vacio_p(area)) return;
    Color c = color_con_alfa(color, opacidad);
    // Ruta rápida incremental para recortes circulares seguidos de rellenos
    // opacos que cubren el recorte activo.
    if (c.a >= 0.999f && clip && clip->n > 0 && d->ult_circ_valido &&
        lienzo_formato(d->destino) == LIENZO_U8 && d->origen.x == 0 && d->origen.y == 0) {
        int lw = lienzo_ancho(d->destino), lh = lienzo_alto(d->destino);
        Rect rbox = caja_transformada(r->caja, e->ctm);
        int cubre = ruta_es_rectangulo(r) &&
                    rbox.x0 <= area.x0 + 0.01 && rbox.y0 <= area.y0 + 0.01 &&
                    rbox.x1 >= area.x1 - 0.01 && rbox.y1 >= area.y1 - 0.01;
        if (cubre && lw > 0 && lh > 0 && lw <= 4096 && lh <= 4096) {
            float cx = (float)d->ult_circ_cx, cy = (float)d->ult_circ_cy;
            float rad = (float)d->ult_circ_r, r2 = rad * rad;
            uint32_t rgba = color_a_rgba8(c);
            if (d->circ_activo && d->circ_destino == d->destino &&
                clip->n == d->circ_n_clips + 1 && d->circ_w == lw && d->circ_h == lh) {
                uint8_t *dst_b = lienzo_datos(d->destino);
                int dpaso = lienzo_paso(d->destino);
                uint32_t prev_c = d->circ_color;
                int ny0 = d->circ_y1 + 1, ny1 = -1;
                int y_lo = (int)(cy - rad) - 1;
                int y_hi = (int)(cy + rad) + 1;
                if (y_lo < d->circ_y0) y_lo = d->circ_y0;
                if (y_hi > d->circ_y1) y_hi = d->circ_y1;
                for (int y = d->circ_y0; y < y_lo; y++) {
                    float wl = d->circ_l[y], wr = d->circ_r[y];
                    if (wr > wl) {
                        circ_pintar_tramo(dst_b + (size_t)y * (size_t)dpaso, lw, wl, wr, prev_c);
                        d->circ_l[y] = d->circ_r[y] = 0.0f;
                    }
                }
                for (int y = y_lo; y <= y_hi; y++) {
                    float wl = d->circ_l[y], wr = d->circ_r[y];
                    if (wr <= wl) continue;
                    float dy = (float)y + 0.5f - cy;
                    float dy2 = dy * dy;
                    if (dy2 >= r2) {
                        circ_pintar_tramo(dst_b + (size_t)y * (size_t)dpaso, lw, wl, wr, prev_c);
                        d->circ_l[y] = d->circ_r[y] = 0.0f;
                        continue;
                    }
                    float dl = wl - cx, dr = wr - cx;
                    if (dl * dl + dy2 <= r2 && dr * dr + dy2 <= r2) {
                        if (y < ny0) ny0 = y;
                        ny1 = y;
                        continue;
                    }
                    float dx = sqrtf(r2 - dy2);
                    float nl = cx - dx, nr = cx + dx;
                    if (nl > wl) {
                        float fin = nl < wr ? nl : wr;
                        circ_pintar_tramo(dst_b + (size_t)y * (size_t)dpaso, lw, wl, fin, prev_c);
                        wl = fin;
                    }
                    if (nr < wr) {
                        float ini = nr > wl ? nr : wl;
                        circ_pintar_tramo(dst_b + (size_t)y * (size_t)dpaso, lw, ini, wr, prev_c);
                        wr = ini;
                    }
                    d->circ_l[y] = wl;
                    d->circ_r[y] = wr;
                    if (wr > wl) {
                        if (y < ny0) ny0 = y;
                        ny1 = y;
                    }
                }
                for (int y = y_hi + 1; y <= d->circ_y1; y++) {
                    float wl = d->circ_l[y], wr = d->circ_r[y];
                    if (wr > wl) {
                        circ_pintar_tramo(dst_b + (size_t)y * (size_t)dpaso, lw, wl, wr, prev_c);
                        d->circ_l[y] = d->circ_r[y] = 0.0f;
                    }
                }
                d->circ_y0 = ny0;
                d->circ_y1 = ny1;
                d->circ_color = rgba;
                d->circ_n_clips = clip->n;
                d->ult_circ_valido = 0;
                return;
            }
            if (!d->circ_activo && clip->n == 1) {
                if (d->circ_h < lh) {
                    float *nl_p = a_realloc(d->circ_l, (size_t)lh * sizeof(float));
                    if (nl_p) d->circ_l = nl_p;
                    float *nr_p = a_realloc(d->circ_r, (size_t)lh * sizeof(float));
                    if (nr_p) d->circ_r = nr_p;
                    if (nl_p && nr_p) d->circ_h = lh;
                    else d->circ_h = 0;
                }
                if (d->circ_l && d->circ_r) {
                    int ny0 = lh, ny1 = -1;
                    float ax0 = (float)fmax(0.0, area.x0);
                    float ax1 = (float)fmin((double)lw, area.x1);
                    for (int y = 0; y < lh; y++) {
                        float dy = (float)y + 0.5f - cy;
                        float dy2 = dy * dy;
                        if (dy2 >= r2) {
                            d->circ_l[y] = d->circ_r[y] = 0.0f;
                            continue;
                        }
                        float dx = sqrtf(r2 - dy2);
                        float wl = cx - dx, wr = cx + dx;
                        if (wl < ax0) wl = ax0;
                        if (wr > ax1) wr = ax1;
                        if (wr > wl) {
                            d->circ_l[y] = wl;
                            d->circ_r[y] = wr;
                            if (y < ny0) ny0 = y;
                            ny1 = y;
                        } else {
                            d->circ_l[y] = d->circ_r[y] = 0.0f;
                        }
                    }
                    d->circ_activo = 1;
                    d->circ_w = lw;
                    d->circ_h = lh;
                    d->circ_y0 = ny0;
                    d->circ_y1 = ny1;
                    d->circ_color = rgba;
                    d->circ_n_clips = clip->n;
                    d->circ_destino = d->destino;
                    d->ult_circ_valido = 0;
                    marcar_sucio(d, area);
                    return;
                }
            }
        }
    }
    circ_flush(d);
    d->ult_circ_valido = 0;
    if (rellenar_pequeno(d, e, r, regla, c, area)) return;
    Ruta *ruta = ruta_raster_de(r);
    if (!ruta) return;
    marcar_sucio(d, area);
    int n = (r->n <= 16 || es_camino_agujas(r)) ? 1 : bandas_para(d, area);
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

static int recorte_es_rect_simple(const RutaContenido *r);

// Atajo para trazos finísimos de caminos rectilíneos alineados con los ejes:
// acumula su cobertura a mano en vez de construir la Ruta del rasterizador.
// Devuelve 1 si lo pintó (o si no había nada que pintar) y 0 para caer a la
// ruta general. Cualquier curva u oblicua vuelve atrás sin tocar el destino.
static int trazar_delgado_recto(DispositivoAnacleto *d, Estado *e,
                               const RutaContenido *r, Color c, double grosor,
                               Rect area, const Clip *clip) {
    if (!d->destino || lienzo_formato(d->destino) != LIENZO_U8) return 0;
    if (r->n < 64) return 0;
    if (clip && clip->recortes) {
        for (size_t i = 0; i < clip->n; i++) {
            if (clip->recortes[i].ruta &&
                !recorte_es_rect_simple(clip->recortes[i].ruta))
                return 0;
        }
    }
    double w_px = grosor * matriz_escala(e->ctm);
    if (!(w_px > 0.0) || w_px > 0.5) return 0;
    Matriz ml = matriz_lienzo(d, e);
    // Primer pase: solo segmentos rectos y horizontales o verticales.
    Punto prev = r->seg[0].p0;
    for (size_t i = 0; i < r->n; i++) {
        const Segmento *s = &r->seg[i];
        if (s->tipo == SEG_CURVA) return 0;
        if (s->tipo == SEG_MOVER) {
            prev = s->p0;
            continue;
        }
        Punto a = punto_lienzo(ml, prev);
        Punto b = punto_lienzo(ml, s->p0);
        if (fabs(a.y - b.y) > 1e-4 && fabs(a.x - b.x) > 1e-4) return 0;
        prev = s->p0;
    }
    Rect dst_area = rect_pixeles(rect_interseca(
        rect_trasladar(area, -d->origen.x, -d->origen.y), rect_lienzo(d->destino)));
    if (rect_vacio_p(dst_area)) return 0;
    int x0 = (int)dst_area.x0, y0 = (int)dst_area.y0;
    int w = pixeles_de(dst_area.x1 - dst_area.x0);
    int h = pixeles_de(dst_area.y1 - dst_area.y0);
    if (w <= 0 || h <= 0 || (int64_t)w * h > 16777216) return 0;
    float *cov = (float *)a_calloc((size_t)w * (size_t)h, sizeof *cov);
    if (!cov) return 0;
    // Segundo pase: cada segmento es una banda de grosor w_px centrada en él.
    double mitad = w_px * 0.5;
    prev = r->seg[0].p0;
    for (size_t i = 0; i < r->n; i++) {
        const Segmento *s = &r->seg[i];
        if (s->tipo == SEG_MOVER) {
            prev = s->p0;
            continue;
        }
        Punto a = punto_lienzo(ml, prev);
        Punto b = punto_lienzo(ml, s->p0);
        if (fabs(a.y - b.y) <= 1e-4) {
            acumula_banda(cov, w, h, x0, y0, fmin(a.x, b.x), a.y - mitad,
                          fmax(a.x, b.x), a.y + mitad);
        } else {
            acumula_banda(cov, w, h, x0, y0, a.x - mitad, fmin(a.y, b.y),
                          a.x + mitad, fmax(a.y, b.y));
        }
        prev = s->p0;
    }
    float cr = c.r < 0.0f ? 0.0f : (c.r > 1.0f ? 1.0f : c.r);
    float cg = c.g < 0.0f ? 0.0f : (c.g > 1.0f ? 1.0f : c.g);
    float cb = c.b < 0.0f ? 0.0f : (c.b > 1.0f ? 1.0f : c.b);
    float ca = c.a < 0.0f ? 0.0f : (c.a > 1.0f ? 1.0f : c.a);
    uint8_t *dest = lienzo_datos(d->destino);
    int paso = lienzo_paso(d->destino);
    if (ca > 0.0f) {
        for (int py = 0; py < h; py++) {
            const float *fila = cov + (size_t)py * (size_t)w;
            uint8_t *df = dest + (size_t)(y0 + py) * (size_t)paso + (size_t)x0 * 4u;
            for (int px = 0; px < w; px++) {
                float cv = fila[px];
                if (!(cv > 0.0f)) continue;
                float a = (cv > 1.0f ? 1.0f : cv) * ca;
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
    marcar_sucio(d, area);
    return 1;
}

static void trazar(void *base, const RutaContenido *r, Color color, double opacidad,
                   double grosor, int extremo, int union_, double inglete,
                   const double *guion, int n_guion, double fase, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->saltar) return;  // contenido de una textura ya dibujada
    circ_flush(d);
    d->ult_circ_valido = 0;
    Estado *e = estado_actual(d);
    if (!d->destino || !r) return;
    double margen = grosor * matriz_escala(e->ctm) * 0.5 + 1;
    Rect caja = caja_transformada(r->caja, e->ctm);
    if (rect_vacio_p(caja)) return;
    caja = (Rect){caja.x0 - margen, caja.y0 - margen, caja.x1 + margen, caja.y1 + margen};
    Rect area = rect_interseca(caja, recorte_operacion(d, e, clip));
    if (rect_vacio_p(area)) return;
    Color c = color_con_alfa(color, opacidad);
    double t0 = perfil_ahora();
    if (n_guion == 0 && trazar_delgado_recto(d, e, r, c, grosor, area, clip)) {
        PERFIL(PERFIL_RASTERIZAR, perfil_ns_desde(t0));
        return;
    }
    Ruta *ruta = ruta_raster_de(r);
    if (!ruta) return;
    marcar_sucio(d, area);
    // Caminos pequeños (p. ej. una línea discontinua de 2 segmentos en guiones o
    // un borde de 4 vértices en babel) no amortizan el despacho por bandas.
    int n = r->n <= 16 ? 1 : bandas_para(d, area);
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
        t.grosor = grosor;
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
    (void)regla;
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d || d->saltar) return;
    d->hay_recorte_forma = 0;
    d->ult_circ_valido = 0;
    if (r) {
        Estado *e = estado_actual(d);
        double cx, cy, rad;
        if (ruta_es_circulo(r, matriz_lienzo(d, e), &cx, &cy, &rad)) {
            d->ult_circ_valido = 1;
            d->ult_circ_cx = cx;
            d->ult_circ_cy = cy;
            d->ult_circ_r = rad;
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

static void fuente_guardada_libre(FuenteGuardada *g) {
    if (g->fuente) fuente_libre(g->fuente);
    free(g->datos);
    g->objeto = NULL;
    g->fuente = NULL;
    g->datos = NULL;
}

// Fuente del objeto PDF, cargada una sola vez y guardada hasta destruir el
// dispositivo. Prefiere la fuente incrustada (FontFile2/3) y, si no, sustituye
// la estándar 14 por su nombre base.
static Fuente *fuente_de_objeto(DispositivoAnacleto *d, const PdfObj *obj) {
    if (!obj) return NULL;
    for (size_t i = 0; i < d->n_fuentes; i++)
        if (d->fuentes[i].objeto == obj) return d->fuentes[i].fuente;

    Fuente *f = NULL;
    uint8_t *datos = NULL;
    const PdfObj *desc = pdf_dict_get(obj, "FontDescriptor");
    const PdfObj *ff = desc ? pdf_dict_get(desc, "FontFile2") : NULL;
    if (!ff && desc) ff = pdf_dict_get(desc, "FontFile3");
    if (ff) {
        size_t n = 0;
        datos = pdf_stream(ff, &n);
        if (datos) f = fuente_ttf(datos, n);
        if (!f && datos) {
            free(datos);
            datos = NULL;
        }
    }
    if (!f) {
        const PdfObj *base = pdf_dict_get(obj, "BaseFont");
        const char *nombre = base ? pdf_nombre(base) : NULL;
        f = fuente_estandar14(nombre ? nombre : "Helvetica");
    }
    if (!f) return NULL;

    if (d->n_fuentes == d->cap_fuentes) {
        size_t nc = d->cap_fuentes ? d->cap_fuentes * 2 : 4;
        FuenteGuardada *p = a_realloc(d->fuentes, nc * sizeof *p);
        if (!p) {
            fuente_libre(f);
            free(datos);
            return NULL;
        }
        d->fuentes = p;
        d->cap_fuentes = nc;
    }
    d->fuentes[d->n_fuentes].objeto = obj;
    d->fuentes[d->n_fuentes].fuente = f;
    d->fuentes[d->n_fuentes].datos = datos;
    d->n_fuentes++;
    return f;
}

// Copia un contorno de glifo al camino del rasterizador, transformado por m.
static Ruta *ruta_de_glifo(const RutaGlifo *g, Matriz m) {
    Ruta *r = ruta_nueva();
    if (!r || !g) return r;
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
    return r;
}

// Glifo de tamaño normal: relleno y/o trazo con el estado actual. `recorte`
// está en espacio de dispositivo de página.
static void glifo_pintar(DispositivoAnacleto *d, const RutaGlifo *g, Matriz gm,
                         Rect recorte, Color c_relleno, Color c_trazo, int rellena,
                         int traza, const Estado *e) {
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
        pintor_color_relleno(p, c_relleno);
        pintor_color_trazo(p, c_relleno);
        pintor_rellenar(p, r, REGLA_NO_NULA);
    }
    if (traza) {
        // El camino ya está en píxeles: el grosor de usuario se escala como lo
        // haría el rasterizador con la matriz del texto.
        double escala = sqrt(fabs(gm.a * gm.d - gm.b * gm.c));
        if (!(escala > 0)) escala = 1;
        pintor_color_relleno(p, c_trazo);
        pintor_color_trazo(p, c_trazo);
        pintor_grosor(p, e->grosor * escala);
        pintor_guion(p, e->guion, e->nguion, e->fase);
        pintor_trazar(p, r);
    }
    ruta_libre(r);
    marcar_sucio(d, recorte);
}

// Glifo menor que un píxel: se pinta su caja con alfa igual a la cobertura de
// tinta. El suavizado del rasterizador escala por lo que ocupa la caja dentro
// del píxel, así que el resultado es el área de tinta.
static void glifo_tinta(DispositivoAnacleto *d, Fuente *f, int unicode, Rect caja_em,
                        Rect dev, Rect recorte, Color c) {
    double caja_area = (caja_em.x1 - caja_em.x0) * (caja_em.y1 - caja_em.y0);
    if (!(caja_area > 0)) return;
    if ((dev.x1 - dev.x0) * (dev.y1 - dev.y0) < 0.002) return;
    double cobertura = fuente_area_tinta(f, unicode, 1.0) / caja_area;
    if (cobertura > 1) cobertura = 1;
    if (!(cobertura > 0)) return;
    if (rect_vacio_p(recorte)) return;
    Pintor *p = pincel_de(d);
    if (!p) return;
    Rect local = rect_trasladar(dev, -d->origen.x, -d->origen.y);
    pintor_matriz(p, matriz_identidad());
    pintor_clip_reiniciar(p);
    pintor_clip_rect(p, rect_trasladar(recorte, -d->origen.x, -d->origen.y));
    Color cc = color_con_alfa(c, cobertura);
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

static void texto(void *base, const Texto *t, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->saltar) return;  // contenido de una textura ya dibujada
    circ_flush(d);
    d->ult_circ_valido = 0;
    Estado *e = estado_actual(d);
    if (!d->destino || !t || !t->cadena || t->n == 0) return;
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
    if (s1 < 0.04 && s2 < 0.04) return;
    Rect recorte_op = recorte_operacion(d, e, clip);
    if (rect_vacio_p(recorte_op)) return;

    Fuente *f = t->fuente_obj ? fuente_de_objeto(d, t->fuente_obj) : NULL;
    if (!f) f = e->fuente;
    if (!f) return;

    const char *codificacion = codificacion_de(t->fuente_obj);
    const PdfObj *subtipo = t->fuente_obj ? pdf_dict_get(t->fuente_obj, "Subtype") : NULL;
    const char *nombre_sub = subtipo ? pdf_nombre(subtipo) : NULL;
    int compuesta = nombre_sub && strcmp(nombre_sub, "Type0") == 0;

    Color c_relleno = color_con_alfa(t->color, e->opacidad_relleno);
    Color c_trazo = color_con_alfa(t->color, e->opacidad_trazo);

    double avance = 0;
    for (size_t i = 0; i < t->n;) {
        int codigo, paso;
        if (compuesta && i + 1 < t->n) {
            codigo = ((int)t->cadena[i] << 8) | (int)t->cadena[i + 1];
            paso = 2;
        } else {
            codigo = t->cadena[i];
            paso = 1;
        }
        int unicode = codigo_unicode(codificacion, codigo);
        double av = fuente_avance(f, unicode);
        if (unicode == ' ' || unicode == '\t' || unicode == '\n' || unicode == '\r') {
            avance += av;
            i += (size_t)paso;
            continue;
        }
        RutaGlifo g;
        Rect caja;
        int res = fuente_glifo(f, unicode, &g, &caja);
        if (res > 0) {
            // El avance es una traslación en espacio de texto: se aplica al
            // glifo antes que la matriz de texto.
            Matriz gm = matriz_mul(traslacion(avance, 0), base_texto);
            Rect dev = caja_transformada(caja, gm);
            if (!rect_vacio_p(dev)) {
                Rect recorte = rect_interseca(dev, recorte_op);
                if (!rect_vacio_p(recorte)) {
                    if (rellena || traza) {
                        if ((dev.x1 - dev.x0) < 1 && (dev.y1 - dev.y0) < 1)
                            glifo_tinta(d, f, unicode, caja, dev, recorte,
                                        rellena ? c_relleno : c_trazo);
                        else
                            glifo_pintar(d, &g, gm, recorte, c_relleno, c_trazo, rellena, traza, e);
                    }
                }
            }
        }
        glifo_libre(&g);
        avance += av;
        i += (size_t)paso;
    }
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

static void funcion_eval(const FuncionPdf *f, const double *in, double *out) {
    if (!f) return;
    for (int k = 0; k < f->n_salida; k++) out[k] = 0;
    double x[FUNCION_MAX_DIM];
    for (int i = 0; i < f->n_entrada && i < FUNCION_MAX_DIM; i++)
        x[i] = limita(in[i], f->dominio[2 * i], f->dominio[2 * i + 1]);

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
            int esquinas = 1 << f->n_dim;
            for (int esq = 0; esq < esquinas; esq++) {
                size_t indice = 0;
                double peso = 1;
                for (int i = 0; i < f->n_dim; i++) {
                    int bit = (esq >> i) & 1;
                    indice = indice * (size_t)f->tam[i] + (size_t)(bit ? i1[i] : i0[i]);
                    peso *= bit ? fraccion[i] : 1 - fraccion[i];
                }
                if (peso == 0) continue;
                for (int k = 0; k < f->n_salida; k++) {
                    double v = muestra_bits(f, indice * (size_t)f->n_salida + (size_t)k);
                    out[k] += peso * (f->decodifica[2 * k] +
                                      v * (f->decodifica[2 * k + 1] - f->decodifica[2 * k]));
                }
            }
            break;
        }
        case 2: {
            double d0 = f->dominio[0], d1 = f->dominio[1];
            double t = d1 != d0 ? (x[0] - d0) / (d1 - d0) : 0;
            t = pow(limita(t, 0, 1), f->exponente);
            for (int k = 0; k < f->n_salida; k++)
                out[k] = f->c0[k] + t * (f->c1[k] - f->c0[k]);
            break;
        }
        case 3: {
            if (f->n_hijos < 1) break;
            int k = 0;
            while (k < f->n_hijos - 1 && x[0] >= f->limites[k]) k++;
            double inf = k == 0 ? f->dominio[0] : f->limites[k - 1];
            double sup = k == f->n_hijos - 1 ? f->dominio[1] : f->limites[k];
            double t = sup != inf ? (x[0] - inf) / (sup - inf) : 0;
            t = limita(t, 0, 1);
            double e0 = f->codifica_hijos[2 * k], e1 = f->codifica_hijos[2 * k + 1];
            double entrada[FUNCION_MAX_DIM] = {e0 + t * (e1 - e0)};
            funcion_eval(f->hijos[k], entrada, out);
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

static FuncionPdf *funcion_pdf(PdfDoc *doc, const PdfObj *obj, SombraPdf *sp,
                               int profundidad);

// Prepara una función PDF. Devuelve NULL solo si no hay nada que preparar.
static FuncionPdf *funcion_pdf(PdfDoc *doc, const PdfObj *obj, SombraPdf *sp,
                               int profundidad) {
    if (!obj || profundidad > FUNCION_PROFUNDIDAD) return NULL;
    const PdfObj *o = pdf_resolver(doc, obj);
    if (!o) return NULL;
    if (pdf_tipo(o) == PDF_ARRAY) {
        if (pdf_array_len(o) < 1) return NULL;
        return funcion_pdf(doc, pdf_array_get(o, 0), sp, profundidad + 1);
    }
    FuncionPdf *f = a_calloc(1, sizeof *f);
    if (!f) return NULL;
    // /FunctionType viene del PDF: se acota en doble antes del cast a int.
    double tipo_f = num_clave(o, "FunctionType", -1);
    f->tipo = (tipo_f >= 0 && tipo_f <= 4) ? (int)tipo_f : -1;
    f->siguiente = sp->funciones;
    sp->funciones = f;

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
            const PdfObj *fs = pdf_dict_get(o, "Functions");
            int n = pdf_array_len(fs);
            if (n > FUNCION_MAX_DIM) n = FUNCION_MAX_DIM;
            for (int i = 0; i < n; i++)
                f->hijos[i] = funcion_pdf(doc, pdf_array_get(fs, i), sp, profundidad + 1);
            f->n_hijos = n;
            for (int i = 0; i < FUNCION_MAX_DIM; i++) {
                f->codifica_hijos[2 * i] = 0;
                f->codifica_hijos[2 * i + 1] = 1;
            }
            lee_nums(pdf_dict_get(o, "Bounds"), f->limites, FUNCION_MAX_DIM - 1);
            lee_nums(pdf_dict_get(o, "Encode"), f->codifica_hijos, 2 * FUNCION_MAX_DIM);
            f->n_salida = f->hijos[0] ? f->hijos[0]->n_salida : 1;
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
    return f;
}

static void sombra_pdf_libre(SombraPdf *sp) {
    FuncionPdf *f = sp->funciones;
    while (f) {
        FuncionPdf *siguiente = f->siguiente;
        if (f->jit) jit_libre(f->jit);
        free(f);
        f = siguiente;
    }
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
    funcion_eval(ev->funcion, in, tmp);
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
        lee_nums(pdf_dict_get(obj, "Coords"), def->coords, tipo == 2 ? 4 : 6);
        const PdfObj *ext = pdf_dict_get(obj, "Extend");
        for (int i = 0; i < 2; i++)
            def->extender[i] = pdf_bool(pdf_array_get(ext, i), 0);
        sp->funcion = funcion_pdf(doc, pdf_dict_get(obj, "Function"), sp, 0);
        if (!sp->funcion) return 0;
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
        v = num_clave(obj, "VerticesPerPatch", 0);
        def->vertices_parche = (v >= 0 && v <= INT_MAX) ? (int)v : 0;
        def->alinear_filas = tipo == 5 ? 1 : 0;
        int ndec = lee_nums(pdf_dict_get(obj, "Decode"), def->decode,
                            4 + 2 * SOMBRA_MAX_COMP);
        for (int i = ndec; i < 4 + 2 * def->ncomp; i++)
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
    if (d->n_sombras == d->cap_sombras) {
        size_t nc = d->cap_sombras ? d->cap_sombras * 2 : 4;
        SombraGuardada *p = a_realloc(d->sombras, nc * sizeof *p);
        if (!p) {
            sombra_destruir(s);
            sombra_pdf_libre(&sp);
            return NULL;
        }
        d->sombras = p;
        d->cap_sombras = nc;
    }
    SombraGuardada *g = &d->sombras[d->n_sombras++];
    g->objeto = obj;
    g->sombra = s;
    g->datos = sp;
    g->funcion = sp.funcion;
    g->ncomp = def.ncomp;
    g->es_malla5 = def.tipo == SOMBRA_MALLA_RETICULA;
    g->matriz = matriz;
    return g;
}

static int recorte_es_rect_simple(const RutaContenido *r) {
    if (!r) return 1;
    if (r->n != 4 && r->n != 5) return 0;
    for (size_t i = 0; i < r->n; i++) {
        if (r->seg[i].tipo == SEG_CURVA) return 0;
    }
    // Verifica que todas las aristas sean horizontales o verticales.
    for (size_t i = 0; i < r->n; i++) {
        if (r->seg[i].tipo == SEG_MOVER || r->seg[i].tipo == SEG_CERRAR) continue;
        Punto a = r->seg[i - 1].p0, b = r->seg[i].p0;
        if (fabs(a.x - b.x) > 1e-6 && fabs(a.y - b.y) > 1e-6) return 0;
    }
    return 1;
}

static void sombreado(void *base, const Sombreado *s, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->saltar) return;  // contenido de una textura ya dibujada
    circ_flush(d);
    d->ult_circ_valido = 0;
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
    EvalSombra ev = {g->funcion, g->ncomp};
    marcar_sucio(d, area);
    double t0 = perfil_ahora();

    // Si hay algún recorte no rectangular (ej. una roseta con curvas), se
    // rasteriza la máscara del recorte sobre la caja visible, se pinta el
    // sombreado en un lienzo temporal y se compone con esa máscara.
    int tiene_clip_curvo = 0;
    if (clip && clip->recortes) {
        for (size_t i = 0; i < clip->n; i++) {
            if (clip->recortes[i].ruta && !recorte_es_rect_simple(clip->recortes[i].ruta)) {
                tiene_clip_curvo = 1;
                break;
            }
        }
    }
    Rect dst_area = rect_pixeles(rect_interseca(rect_trasladar(area, -d->origen.x, -d->origen.y),
                                                rect_lienzo(d->destino)));
    if (tiene_clip_curvo && !rect_vacio_p(dst_area)) {
        int x0 = (int)dst_area.x0, y0 = (int)dst_area.y0;
        int w = pixeles_de(dst_area.x1 - dst_area.x0);
        int h = pixeles_de(dst_area.y1 - dst_area.y0);
        if (w > 0 && h > 0 && (int64_t)w * h <= 16777216) {
            Lienzo *tmp = lienzo_nuevo(w, h);
            Lienzo *ml = lienzo_nuevo(w, h);
            Pintor *mp = ml ? pintor_nuevo(ml) : NULL;
            uint8_t *alfa_m = a_malloc((size_t)w * (size_t)h);
            if (tmp && ml && mp && alfa_m) {
                Matriz m_clip = matriz_mul(matriz_lienzo(d, e), traslacion(-(double)x0, -(double)y0));
                pintor_matriz(mp, m_clip);
                for (size_t i = 0; i < clip->n; i++) {
                    if (!clip->recortes[i].ruta || recorte_es_rect_simple(clip->recortes[i].ruta))
                        continue;
                    Ruta *rr = ruta_raster_de(clip->recortes[i].ruta);
                    if (rr) {
                        pintor_clip_ruta(mp, rr, clip->recortes[i].regla ? REGLA_PAR_IMPAR : REGLA_NO_NULA);
                        ruta_libre(rr);
                    }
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
                LienzoSombra ls = {w, h, 4, lienzo_datos(tmp)};
                Matriz m_tmp = matriz_mul(m_base, traslacion(-(double)x0, -(double)y0));
                sombra_pintar_paralelo(&ls, g->sombra, m_tmp, (Rect){0, 0, (double)w, (double)h},
                                       g->funcion ? evalua_sombra : NULL, &ev,
                                       d->pool ? pool_nucleos(d->pool) : 1);
                LienzoTrans destino, fuente;
                if (lienzo_trans_de(d->destino, &destino) && lienzo_trans_de(tmp, &fuente)) {
                    MascaraSuave ms = {w, h, (ptrdiff_t)w, alfa_m};
                    EntrePaso paso;
                    memset(&paso, 0, sizeof paso);
                    paso.lienzo = fuente;
                    paso.modo = TRANS_NORMAL;
                    paso.alfa = 1.0f;
                    paso.mascara = &ms;
                    paso.aislado = 1;
                    trans_componer(&destino, &paso, x0, y0);
                }
                free(alfa_m);
                pintor_libre(mp);
                lienzo_libre(ml);
                lienzo_libre(tmp);
                PERFIL(PERFIL_SOMBREAR, perfil_ns_desde(t0));
                return;
            }
            free(alfa_m);
            pintor_libre(mp);
            lienzo_libre(ml);
            lienzo_libre(tmp);
        }
    }

    LienzoSombra ls = {lienzo_ancho(d->destino), lienzo_alto(d->destino), 4,
                       lienzo_datos(d->destino)};
    Rect srect = rect_trasladar(area, -d->origen.x, -d->origen.y);
    int cubre_todo = srect.x0 <= 0.5 && srect.y0 <= 0.5 &&
                     srect.x1 >= (double)ls.ancho - 0.5 &&
                     srect.y1 >= (double)ls.alto - 0.5;
    size_t nbytes = (size_t)ls.ancho * (size_t)ls.alto * 4u;
    if (g->es_malla5 && cubre_todo && nbytes > 0 && nbytes <= (16u << 20)) {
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
    sombra_pintar_paralelo(&ls, g->sombra, m_base, srect,
                           g->funcion ? evalua_sombra : NULL, &ev,
                           d->pool ? pool_nucleos(d->pool) : 1);
    PERFIL(PERFIL_SOMBREAR, perfil_ns_desde(t0));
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
    if (!strcmp(f, "Fl")) return IM_FILTRO_FLATE;
    if (!strcmp(f, "AHx")) return IM_FILTRO_ASCIIHEX;
    if (!strcmp(f, "A85")) return IM_FILTRO_ASCII85;
    if (!strcmp(f, "RL")) return IM_FILTRO_RUNLENGTH;
    if (!strcmp(f, "LZW")) return IM_FILTRO_LZW;
    if (!strcmp(f, "DCT")) return IM_FILTRO_DCT;
    if (!strcmp(f, "JPX")) return IM_FILTRO_JPX;
    return IM_FILTRO_OTRO;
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
    fi.componentes = im->componentes > 0 ? im->componentes : 1;
    fi.espacio = fi.componentes == 3 ? IM_ESPACIO_RGB
                 : (fi.componentes == 4 ? IM_ESPACIO_CMYK : IM_ESPACIO_GRAY);
    fi.mascara = im->con_mascara;
    fi.relleno = e->relleno;
    fi.datos = im->datos;
    fi.n_datos = im->n_datos;
    if (im->filtro) {
        fi.filtros[0] = filtro_inline(im->filtro);
        fi.n_filtros = 1;
    }
    fi.predictor = 1;
    int w = pixeles_de(hypot(m_dev.a, m_dev.b));
    int h = pixeles_de(hypot(m_dev.c, m_dev.d));
    int maxw = pixeles_de(area.x1 - area.x0), maxh = pixeles_de(area.y1 - area.y0);
    if (w > maxw) w = maxw;
    if (h > maxh) h = maxh;
    if (w < 1) w = 1;
    if (h < 1) h = 1;
    ImagenReducida red;
    AEstado estado = imagen_decodificar(&fi, w, h, &red);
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

// Camino rápido sin copia para imágenes RGB8 enormes comprimidas con un único
// FlateDecode sin predictor, sin máscaras ni /Decode no trivial: infla en
// paralelo usando búferes en anillo y reduce por cajas directamente sobre el
// mmap del PDF, evitando reservar los gigabytes descomprimidos en memoria.
static int intentar_flate_rgb8_directo(DispositivoAnacleto *d, const PdfObj *obj,
                                       Matriz m, Rect area) {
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
    if (dp) {
        if (pdf_tipo(dp) == PDF_ARRAY) dp = pdf_array_get(dp, 0);
        if (dp && pdf_tipo(dp) == PDF_DIC && (int)pdf_num(pdf_dict_get(dp, "Predictor"), 1) > 1)
            return 0;
    }
    double sw_d = pdf_num(pdf_dict_get(obj, "Width"), 0);
    double sh_d = pdf_num(pdf_dict_get(obj, "Height"), 0);
    if (!(sw_d >= 1 && sh_d >= 1) || sw_d > 1e8 || sh_d > 1e8) return 0;
    int64_t sw = (int64_t)sw_d, sh = (int64_t)sh_d;

    Punto esq[4] = {{0, 0}, {1, 0}, {0, 1}, {1, 1}};
    double x0 = 0, x1 = 0, y0 = 0, y1 = 0;
    for (int i = 0; i < 4; i++) {
        Punto q = matriz_aplica(m, esq[i]);
        if (i == 0 || q.x < x0) x0 = q.x;
        if (i == 0 || q.x > x1) x1 = q.x;
        if (i == 0 || q.y < y0) y0 = q.y;
        if (i == 0 || q.y > y1) y1 = q.y;
    }
    int ancho = 1, alto = 1;
    double w = x1 - x0, h = y1 - y0;
    const int max_red = 4096;
    if (w >= max_red) ancho = max_red;
    else if (w > 0) ancho = (int)ceil(w) + 1;
    if (h >= max_red) alto = max_red;
    else if (h > 0) alto = (int)ceil(h) + 1;

    if (sw < 1024 || sh < 1024 || sw <= ancho || sh <= alto) return 0;
    if ((uint64_t)sw * (uint64_t)sh * 3u < (16u * 1024u * 1024u)) return 0;

    size_t raw_n = 0;
    const uint8_t *raw = pdf_stream_crudo(obj, &raw_n);
    if (!raw || raw_n < (4u * 1024u * 1024u)) return 0;

    uint8_t *rgb = a_malloc((size_t)ancho * (size_t)alto * 3u);
    if (!rgb) return 0;
    int rc_inf = inflar_paralelo_rgb8_reducir(raw, raw_n, 0, hilos, sw, sh, ancho, alto, rgb);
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
    imagen_reducida_liberar(&red);
    anotar_error(d, estado, "imagen");
    return 1;
}

static void imagen(void *base, const ImagenPintada *im, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->saltar) return;  // contenido de una textura ya dibujada
    circ_flush(d);
    d->ult_circ_valido = 0;
    Estado *e = estado_actual(d);
    if (!d->destino || !im) return;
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
        if (!intentar_flate_rgb8_directo(d, im->objeto, m_l, ra)) {
            AEstado estado = imagen_dibujar(d->doc, im->objeto, d->destino, m_l, ra);
            anotar_error(d, estado, "imagen");
        }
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
static void patron_asegurar_tex(DispositivoAnacleto *d, int idx) {
    if (idx < 0 || idx >= d->n_patrones || d->patrones[idx].tex) return;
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

    uint8_t *tex = a_malloc((size_t)L * (size_t)L * 4u);
    if (tex) {
        const uint8_t *px = lienzo_datos_const(tmp);
        int paso = lienzo_paso(tmp);
        if (px && paso >= L * 4) {
            for (int y = 0; y < L; y++)
                memcpy(tex + (size_t)y * (size_t)L * 4u,
                       px + (size_t)y * (size_t)paso, (size_t)L * 4u);
            if (idx >= 0 && idx < d->n_patrones && !d->patrones[idx].tex) {
                d->patrones[idx].tex = tex;
                d->patrones[idx].tex_w = L;
                d->patrones[idx].tex_h = L;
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
    if (c->sin_color) e->relleno = c->color_base;  // el patrón incoloro usa el color base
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

static int camino_es_rect_alineado(const RutaContenido *r, Matriz m) {
    if (!r || (r->n != 4 && r->n != 5)) return 0;
    if (r->seg[0].tipo != SEG_MOVER || r->seg[1].tipo != SEG_LINEA ||
        r->seg[2].tipo != SEG_LINEA || r->seg[3].tipo != SEG_LINEA ||
        (r->n == 5 && r->seg[4].tipo != SEG_CERRAR))
        return 0;
    Punto p[4];
    for (int i = 0; i < 4; i++) p[i] = matriz_aplica(m, r->seg[i].p0);
    for (int i = 0; i < 4; i++) {
        Punto a = p[i], b = p[(i + 1) & 3];
        double esc = fmax(1.0, fmax(fabs(a.x) + fabs(b.x), fabs(a.y) + fabs(b.y)));
        if (fabs(a.x - b.x) > 1e-6 * esc && fabs(a.y - b.y) > 1e-6 * esc) return 0;
    }
    return 1;
}

static int camino_cuad_convexo(const RutaContenido *r, Matriz m, double a[4],
                               double b[4], double c[4]) {
    if (!r || (r->n != 4 && r->n != 5)) return 0;
    if (r->seg[0].tipo != SEG_MOVER || r->seg[1].tipo != SEG_LINEA ||
        r->seg[2].tipo != SEG_LINEA || r->seg[3].tipo != SEG_LINEA ||
        (r->n == 5 && r->seg[4].tipo != SEG_CERRAR))
        return 0;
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

static int patron_pintar_tex(DispositivoAnacleto *d, const PatronConstruido *pc,
                             Matriz m_pat, const RutaContenido *r, int regla,
                             Matriz ctm, Rect area, double opacidad) {
    if (!pc || !pc->tex || pc->tex_w <= 0 || pc->tex_h <= 0 || !d->destino) return 0;
    if (lienzo_formato(d->destino) != LIENZO_U8) return 0;
    const Patron *p = pc->patron;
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
    const uint8_t *tex = pc->tex;
    int tw = pc->tex_w, th = pc->tex_h;
    double inv_sx = 1.0 / sx, inv_sy = 1.0 / sy;
    double esc_x = (double)tw / bw, esc_y = (double)th / bh;
    int op_u8 = (int)((float)opacidad * 255.0f + 0.5f);
    if (op_u8 < 0) op_u8 = 0;
    if (op_u8 > 255) op_u8 = 255;
    double dux_step = inv.a, duy_step = inv.b;
    int paso_chico = fabs(dux_step) < sx && fabs(duy_step) < sy;
    unsigned op_u8u = (unsigned)op_u8;
    int wrap64 = !es_cuad && !alfa_m && tw == 64 && th == 64 &&
                 fabs(bw - sx) <= 1e-9 * sx && fabs(bh - sy) <= 1e-9 * sy &&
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
            if (ix0 < 0) ix0 += tw; else if (ix0 >= tw) ix0 -= tw;
            if (ix1 < 0) ix1 += tw; else if (ix1 >= tw) ix1 -= tw;
            if (iy0 < 0) iy0 += th; else if (iy0 >= th) iy0 -= th;
            if (iy1 < 0) iy1 += th; else if (iy1 >= th) iy1 -= th;
            const uint8_t *p00 = tex + ((size_t)iy0 * (size_t)tw + (size_t)ix0) * 4u;
            const uint8_t *p10 = tex + ((size_t)iy0 * (size_t)tw + (size_t)ix1) * 4u;
            const uint8_t *p01 = tex + ((size_t)iy1 * (size_t)tw + (size_t)ix0) * 4u;
            const uint8_t *p11 = tex + ((size_t)iy1 * (size_t)tw + (size_t)ix1) * 4u;
            int w00 = (256 - fxf) * (256 - fyf);
            int w10 = fxf * (256 - fyf);
            int w01 = (256 - fxf) * fyf;
            int w11 = fxf * fyf;
            uint8_t sp[4];
            for (int c = 0; c < 4; c++)
                sp[c] = (uint8_t)((p00[c] * w00 + p10[c] * w10 + p01[c] * w01 + p11[c] * w11 + 32768) >> 16);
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

static void dispositivo_rellenar_patron(void *ctx, const RutaContenido *r, int regla,
                                       const PatronRelleno *patron, const Clip *clip) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)ctx;
    if (d->saltar) return;  // contenido de una textura ya dibujada
    circ_flush(d);
    d->ult_circ_valido = 0;
    Estado *e = estado_actual(d);
    if (!d->destino || !r || !patron) return;
    Rect area = rect_interseca(caja_transformada(r->caja, e->ctm),
                               recorte_operacion(d, e, clip));
    if (rect_vacio_p(area)) return;
    if (d->solo_media) {
        Color media = patron_color_medio_exacto(d, patron->objeto, 0);
        rellenar(ctx, r, regla, media, 1.0, clip);
        return;
    }
    Patron *p = patron_de_objeto(d, patron->objeto, 0);
    if (!p) return;
    Matriz m_pat = matriz_mul(patron->matriz, matriz_lienzo(d, e));
    // Atajo subpíxel con recorte exacto: si la celda con subpatrones mide menos
    // que 3.5 px, rellenar el camino con el color medio exacto es más rápido y
    // respeta el borde exacto del polígono.
    double lx = fabs(patron_xstep_de(p)) * hypot(m_pat.a, m_pat.b);
    double ly = fabs(patron_ystep_de(p)) * hypot(m_pat.c, m_pat.d);
    double lado_p = fmax(lx, ly);
    double umbral_p = (patron_num_hijos(p) > 0 && patron_contenido_de(p, NULL) != NULL) ? 3.5 : 0.6;
    if (lado_p > 0.0 && lado_p < umbral_p) {
        rellenar(ctx, r, regla, patron_fondo_de(p), e->opacidad_relleno, clip);
        return;
    }
    if (!patron->sin_color && patron_num_hijos(p) > 0 && lado_p >= umbral_p && lado_p <= 64.0) {
        int idx_p = patron_indice_de(d, patron->objeto, 0);
        if (idx_p >= 0 && !d->patrones[idx_p].tex)
            patron_asegurar_tex(d, idx_p);
        if (idx_p >= 0 && idx_p < d->n_patrones && d->patrones[idx_p].tex &&
            patron_pintar_tex(d, &d->patrones[idx_p], m_pat, r, regla, e->ctm,
                              area, e->opacidad_relleno))
            return;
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
    if (!camino_es_rect_alineado(r, e->ctm) && !rect_vacio_p(dst_area)) {
        double qa[4] = {0}, qb[4] = {0}, qc[4] = {0};
        int es_cuad = camino_cuad_convexo(r, e->ctm, qa, qb, qc);
        int cubre_todo = es_cuad && e->opacidad_relleno >= 0.999 &&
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
                    Matriz m_clip = matriz_mul(e->ctm, traslacion(-orig_tmp.x, -orig_tmp.y));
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
                                              matriz_mul(e->ctm, traslacion(-orig_tmp.x, -orig_tmp.y)));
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
                    float op = (float)e->opacidad_relleno;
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
                        paso.alfa = (float)e->opacidad_relleno;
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

static void grupo_fin(void *base);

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
                          Rect area, Matriz ctm, Lienzo *lienzo, Pintor **pincel,
                          const Grupo *grupo) {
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
    Matriz ctm_local = (grupo && grupo->hay_bbox_local) ? grupo->ctm_local
                                                        : matriz_identidad();
    int usar_ctm_iso = hay_bbox_local &&
                       ((d->n_grupos > 0 && d->grupos[d->n_grupos - 1].sin_rotar) ||
                        fabs(ctm.b) > 1e-6 || fabs(ctm.c) > 1e-6);
    Matriz ajuste;
    if (usar_ctm_iso) {
        Matriz form_m = matriz_de_array(pdf_dict_get(form, "Matrix"));
        ajuste = matriz_mul(form_m, matriz_mul(ctm_local, ctm));
    } else {
        double ancho_zona = zona.x1 - zona.x0, alto_zona = zona.y1 - zona.y0;
        if (!(ancho_zona > 0) || !(alto_zona > 0)) {
            zona = area;
            ancho_zona = zona.x1 - zona.x0;
            alto_zona = zona.y1 - zona.y0;
        }
        if (!(ancho_zona > 0) || !(alto_zona > 0))
            return 0;
        double sx = ancho_zona / ancho_caja, sy = alto_zona / alto_caja;
        if (!isfinite(sx) || !isfinite(sy) || sx <= 0 || sy <= 0) return 0;
        // La y del BBox del formulario crece hacia arriba y la de los píxeles hacia
        // abajo. Con la página normal la CTM del dispositivo tiene d < 0 (volteo),
        // así que el borde inferior del formulario es el de arriba de la zona: se
        // conserva ese signo para no pintar la máscara espejada en vertical.
        double ty = zona.y0 - caja.y0 * sy;
        if (ctm.d < 0) {
            sy = -sy;
            ty = zona.y1 - caja.y0 * sy;
        }
        ajuste = (Matriz){sx, 0, 0, sy, zona.x0 - caja.x0 * sx, ty};
    }

    size_t n = 0;
    uint8_t *datos = pdf_stream(form, &n);
    if (!datos || n == 0) {
        free(datos);
        return 0;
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
        if (usar_ctm_iso && rect_finito(caja))
            e->clip = rect_interseca(e->clip, caja_transformada(caja, ajuste));
        double t0 = perfil_ahora();
        contenido_ejecutar_bytes(d->doc, datos, n,
                                 (PdfObj *)pdf_dict_get(form, "Resources"),
                                 &d->base, d, NULL);
        PERFIL(PERFIL_TRANSPARENCIA, perfil_ns_desde(t0));
        // Un contenido desequilibrado no debe dejar grupos ni estados colgando.
        while (d->n_grupos > grupos_base) grupo_fin(&d->base);
        while (d->n_estado > estado_base) dispositivo_restaurar(&d->base);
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
static void mascara_preparar(DispositivoAnacleto *d, const Grupo *grupo, Rect zona,
                             Rect area, Matriz ctm, int ancho, int alto, GrupoTrans *g) {
    Pintor *pincel = NULL;
    Lienzo *l = lienzo_tomar(d, ancho, alto, &pincel);
    if (!l) return;
    if (!mascara_pintar(d, grupo->mascara, zona, area, ctm, l, &pincel, grupo)) {
        lienzo_devolver(d, l, (Rect){0, 0, ancho, alto}, pincel);
        return;
    }
    LienzoTrans vista;
    if (!lienzo_trans_de(l, &vista)) {
        lienzo_devolver(d, l, (Rect){0, 0, ancho, alto}, pincel);
        return;
    }
    g->mascara = trans_mascara_de_lienzo(&vista, ancho, alto, grupo->mascara_luminancia);
    g->lienzo_mascara = l;
    g->pincel_mascara = pincel;
    g->tiene_mascara = g->mascara.datos != NULL;
    if (!g->tiene_mascara) {
        lienzo_devolver(d, l, (Rect){0, 0, ancho, alto}, pincel);
        g->lienzo_mascara = NULL;
        g->pincel_mascara = NULL;
    }
}

// ------------------------------------------------------------------ grupos

static void grupo_inicio(void *base, const Grupo *grupo) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!grupo) return;
    circ_flush(d);
    d->ult_circ_valido = 0;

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
        if (grupo_empujar(d, &g)) d->saltar++;
        else dispositivo_restaurar(&d->base);
        return;
    }

    size_t estado_n = d->n_estado;
    dispositivo_guardar(&d->base);
    if (d->n_estado <= estado_n) return;  // sin memoria para guardar el estado
    Estado *e = estado_actual(d);
    Rect zona = rect_vacio();
    if (!rect_vacio_p(grupo->caja) && rect_finito(grupo->caja)) {
        zona = caja_transformada(grupo->caja, e->ctm);
        e->clip = rect_interseca(e->clip, zona);
    }

    ModoFusion modo = trans_modo_por_nombre(grupo->fusion);
    // Sin modo de fusión ni máscara el grupo no aísla: se pinta sobre el
    // destino y sus pintadas ya ensucian la zona del padre.
    int aislar = grupo->aislado || grupo->knockout || modo != TRANS_NORMAL ||
                 grupo->mascara != NULL;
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
    int cacheable = grupo->aislado && !grupo->mascara && !grupo->recortado &&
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
            int cbw = pixeles_de(lw * sx);
            int cbh = pixeles_de(lh * sy);
            if (cbw < 1) cbw = 1;
            if (cbh < 1) cbh = 1;
            // Solo cuando la caja entera cabe razonablemente (no un zoom gigante
            // donde solo se ve una esquina).
            int area_w = pixeles_de(area.x1 - area.x0);
            int area_h = pixeles_de(area.y1 - area.y0);
            if (cbw <= 1024 && cbh <= 1024 &&
                (int64_t)cbw * cbh <= 16 * (int64_t)(area_w + 64) * (area_h + 64) &&
                matriz_inversa_d(grupo->ctm_local, &inv_local)) {
                sin_rotar = 1;
                bbox_local = grupo->bbox_local;
                m_local_dev = mt;
                bw = cbw;
                bh = cbh;
            }
        }
    }
    if (cacheable) {
        firma = firma_textura(d, e, grupo, zona, area, sin_rotar);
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

    if (textura) {
        // Se omite el contenido y se compone la textura al cerrar, en el mismo
        // punto del flujo en que se habría pintado el grupo.
        g.textura = textura;
        g.area = area;
        g.saltado = 1;
        if (grupo_empujar(d, &g)) {
            d->saltar = 1;
#ifdef ANACLETO_PRUEBAS
            d->texturas_reutilizadas++;
#endif
        } else {
            dispositivo_restaurar(&d->base);
        }
        return;
    }

    if (!rect_vacio_p(area)) {
        int ancho = sin_rotar ? bw : pixeles_de(area.x1 - area.x0);
        int alto = sin_rotar ? bh : pixeles_de(area.y1 - area.y0);
        if (ancho > 0 && alto > 0) {
            Pintor *aparcado = NULL;
            Lienzo *l = lienzo_tomar(d, ancho, alto, &aparcado);
            if (l) {
                g.lienzo = l;
                g.area = area;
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
                }
                d->sucio = rect_vacio();
                d->pincel = aparcado;
                d->pincel_lienzo = aparcado ? l : NULL;
                // La máscara suave va en su propio lienzo, del mismo tamaño y
                // origen que el del grupo.
                if (grupo->mascara)
                    mascara_preparar(d, grupo, zona, area, e->ctm, ancho, alto, &g);
            }
        }
    }

    if (!grupo_empujar(d, &g)) {
        if (g.lienzo) {
            Pintor *pincel_grupo = d->pincel;
            d->destino = g.anterior;
            d->origen = g.origen_anterior;
            d->sucio = g.sucio_anterior;
            d->pincel = g.pincel_anterior;
            d->pincel_lienzo = g.pincel_lienzo_anterior;
            lienzo_devolver(d, g.lienzo, g.sucio, pincel_grupo);
        }
        if (g.lienzo_mascara)
            lienzo_devolver(d, g.lienzo_mascara,
                            (Rect){0, 0, g.mascara.ancho, g.mascara.alto},
                            g.pincel_mascara);
        dispositivo_restaurar(&d->base);
    }
}

static void grupo_fin(void *base) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (d->n_grupos == 0) return;
    circ_flush(d);
    d->ult_circ_valido = 0;
    GrupoTrans g = d->grupos[--d->n_grupos];
    if (g.saltado) {
        if (g.textura) {
            d->destino = g.anterior;
            d->origen = g.origen_anterior;
            d->pincel = g.pincel_anterior;
            d->pincel_lienzo = g.pincel_lienzo_anterior;
            if (g.textura->sin_rotar)
                textura_componer_afin(d, g.textura->datos, g.textura->ancho, g.textura->alto,
                                      (ptrdiff_t)g.textura->ancho * 4, g.textura->bbox_local,
                                      g.m_local_dev, g.area, g.modo, g.alfa,
                                      g.tiene_mascara ? &g.mascara : NULL);
            else
                textura_componer(d, g.textura, g.area, g.modo, g.alfa);
            Rect en_padre = rect_vacio();
            if (d->destino)
                en_padre = rect_interseca(
                    rect_trasladar(g.area, -g.origen_anterior.x, -g.origen_anterior.y),
                    rect_lienzo(d->destino));
            d->sucio = rect_union(g.sucio_anterior, en_padre);
        }
        while (d->n_estado > g.estado_n) dispositivo_restaurar(&d->base);
        if (d->saltar > 0) d->saltar--;
        return;
    }
    if (g.lienzo) {
        Rect sucio_grupo = d->sucio;
        d->destino = g.anterior;
        d->origen = g.origen_anterior;
        Pintor *pincel_grupo = d->pincel;
        d->pincel = g.pincel_anterior;
        d->pincel_lienzo = g.pincel_lienzo_anterior;
        Rect en_padre = rect_vacio();
        if (d->destino) {
            en_padre = rect_interseca(
                rect_trasladar(g.area, -g.origen_anterior.x, -g.origen_anterior.y),
                rect_lienzo(d->destino));
            LienzoTrans destino, fuente;
            if (!rect_vacio_p(en_padre) && lienzo_trans_de(d->destino, &destino) &&
                lienzo_trans_de(g.lienzo, &fuente)) {
                if (g.sin_rotar) {
                    textura_componer_afin(d, fuente.datos, g.bw, g.bh,
                                          fuente.zancada, g.bbox_local, g.m_local_dev, g.area,
                                          g.modo, g.alfa,
                                          g.tiene_mascara ? &g.mascara : NULL);
                } else {
                    EntrePaso paso;
                    memset(&paso, 0, sizeof paso);
                    paso.lienzo = fuente;
                    paso.modo = g.modo;
                    paso.alfa = g.alfa;
                    paso.mascara = g.tiene_mascara ? &g.mascara : NULL;
                    paso.aislado = 1;
                    trans_componer(&destino, &paso,
                                   (int)floor(g.area.x0 - g.origen_anterior.x),
                                   (int)floor(g.area.y0 - g.origen_anterior.y));
                }
            }
        }
        // La zona compuesta también ensucia el lienzo del padre.
        d->sucio = rect_union(g.sucio_anterior, en_padre);
        // Lo que se repite mucho se guarda como textura antes de reciclar el
        // lienzo: la próxima vez se compone en vez de reinterpretarse.
        if (g.cacheable && g.usos >= TEXTURA_USOS_MIN && !rect_vacio_p(sucio_grupo))
            textura_guardar(d, &g);
        lienzo_devolver(d, g.lienzo, sucio_grupo, pincel_grupo);
    }
    if (g.lienzo_mascara)
        lienzo_devolver(d, g.lienzo_mascara,
                        (Rect){0, 0, g.mascara.ancho, g.mascara.alto}, g.pincel_mascara);
    while (d->n_estado > g.estado_n) dispositivo_restaurar(&d->base);
}

// ------------------------------------------------------------------ vtable y creación

static int dispositivo_saltando(void *base) {
    const DispositivoAnacleto *d = (const DispositivoAnacleto *)base;
    return d && d->saltar > 0;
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
};

Dispositivo *dispositivo_nuevo(Lienzo *lienzo, Pool *pool) {
    DispositivoAnacleto *d = a_calloc(1, sizeof *d);
    if (!d) return NULL;
    d->base = VTABLE;
    d->lienzo = lienzo;
    d->destino = lienzo;
    d->origen = (Punto){0, 0};
    d->pool = pool;
    d->sucio = rect_vacio();
    if (!estado_empujar(d)) {
        dispositivo_libre(&d->base);
        return NULL;
    }
    return &d->base;
}

void dispositivo_libre(Dispositivo *base) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    circ_flush(d);
    free(d->circ_l);
    free(d->circ_r);
    for (int i = 0; i < BANDAS_MAX; i++) pintor_libre(d->pintores_banda[i]);
    free(d->sombra_cache_datos);
    for (int i = 0; i < d->n_libres; i++) {
        pintor_libre(d->libres[i].pincel);
        lienzo_libre(d->libres[i].lienzo);
    }
    free(d->libres);
    free(d->estado);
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
    for (size_t i = 0; i < d->n_sombras; i++) {
        sombra_destruir(d->sombras[i].sombra);
        sombra_pdf_libre(&d->sombras[i].datos);
    }
    free(d->sombras);
    for (int i = 0; i < d->n_texturas; i++) free(d->texturas[i].datos);
    free(d->texturas);
    if (d->pintor_patron) pintor_patron_libre(d->pintor_patron);
    for (int i = 0; i < d->n_patrones; i++) {
        patron_libre(d->patrones[i].patron);
        free(d->patrones[i].contenido);
        free(d->patrones[i].tex);
    }
    free(d->patrones);
    if (d->pincel) pintor_libre(d->pincel);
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
    if (d) d->doc = doc;
}

void dispositivo_matriz(Dispositivo *base, Matriz m) {
    DispositivoAnacleto *d = (DispositivoAnacleto *)base;
    if (!d) return;
    Estado *e = estado_actual(d);
    // Como cm: la nueva matriz se aplica a la coordenada de usuario antes que
    // la CTM ya vigente.
    e->ctm = matriz_mul(m, e->ctm);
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
