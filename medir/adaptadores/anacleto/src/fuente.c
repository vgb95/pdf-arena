// Fuentes y glifos de Anacleto: TrueType/OpenType incrustadas, las 14 fuentes
// estándar de PDF y las codificaciones Latinas.
//
// Ataca al abismo: 1,4 M de rótulos en Helvetica sin incrustar. El ancho sale de
// una tabla de 1000 unidades por em y el dibujo de una única fuente sustituida
// del sistema, compartida entre las Fuente equivalentes; la única memoria por
// glifo es la caché acotada de contornos aplanados, indexada por una tabla hash
// abierta. El resto de monstruos no lleva texto: aquí no se trabaja por píxel.
//
// Lo que no hace, y por qué: CFF CID-keyed con FDArray/FDSelect y variaciones
// de fuente (CFF2). Type 1 (FontFile) y CFF suelto sí se cargan: hacen falta
// para FontFile / FontFile3 y para buscar glifos por nombre.

#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "fuente.h"

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

// Topes de seguridad de una carga de glifo. Un compuesto que se expande en
// exponencial, una subrutina CFF que se llama en cascada o una curva aplanada
// con una tolerancia absurdamente fina se cortan con error en vez de agotar la
// memoria o el tiempo.
#define GLIFO_SEGMENTOS_MAX ((size_t)1 << 20)  // segmentos de una ruta de glifo
#define GLIFO_COMPONENTES_MAX (1 << 16)        // referencias de compuestos por carga
#define T2_OPERACIONES_MAX 65536              // bytecodes de un charstring, subrutinas incluidas

// Tolerancia mínima del aplanado, en puntos: por debajo no se gana detalle
// visible y una Tf minúscula pediría 2^18 segmentos por curva.
#define APLANADO_TOL_MIN 1e-3

// ------------------------------------------------------------------ bytes

static uint16_t u16(const uint8_t *p) {
    return (uint16_t)(((uint16_t)p[0] << 8) | p[1]);
}

static int16_t i16(const uint8_t *p) {
    return (int16_t)u16(p);
}

static uint32_t u32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

// Etiqueta de 4 bytes de una tabla sfnt, sin depender del signo de char.
static uint32_t etiqueta(const char *t) {
    return ((uint32_t)(uint8_t)t[0] << 24) | ((uint32_t)(uint8_t)t[1] << 16) |
           ((uint32_t)(uint8_t)t[2] << 8) | (uint32_t)(uint8_t)t[3];
}

// ------------------------------------------------------------------ rutas

void glifo_inicia(RutaGlifo *r) {
    r->segmentos = NULL;
    r->n = 0;
    r->cap = 0;
}

void glifo_libre(RutaGlifo *r) {
    free(r->segmentos);
    glifo_inicia(r);
}

static int glifo_reserva(RutaGlifo *r, size_t mas) {
    // Tope de seguridad: un compuesto que se expande en exponencial, una
    // subrutina CFF en cascada o una curva aplanada con tolerancia absurda se
    // cortan con error en vez de agotar la memoria.
    if (r->n > GLIFO_SEGMENTOS_MAX || mas > GLIFO_SEGMENTOS_MAX - r->n) return -1;
    if (r->n + mas <= r->cap) return 0;
    size_t cap = r->cap ? r->cap : 16;
    while (cap < r->n + mas) {
        if (cap > SIZE_MAX / 2) return -1;
        cap *= 2;
    }
    GlifoSegmento *s = (GlifoSegmento *)realloc(r->segmentos, cap * sizeof *s);
    if (!s) return -1;
    r->segmentos = s;
    r->cap = cap;
    return 0;
}

static int glifo_anade(RutaGlifo *r, GlifoTipo tipo, Punto c1, Punto c2, Punto destino) {
    if (glifo_reserva(r, 1) != 0) return -1;
    GlifoSegmento *s = &r->segmentos[r->n++];
    s->tipo = tipo;
    s->c1 = c1;
    s->c2 = c2;
    s->destino = destino;
    return 0;
}

int glifo_mover(RutaGlifo *r, Punto p) {
    Punto cero = {0, 0};
    return glifo_anade(r, GLIFO_MOVER, cero, cero, p);
}

int glifo_linea(RutaGlifo *r, Punto p) {
    Punto cero = {0, 0};
    return glifo_anade(r, GLIFO_LINEA, cero, cero, p);
}

int glifo_curva(RutaGlifo *r, Punto c1, Punto c2, Punto p) {
    return glifo_anade(r, GLIFO_CURVA, c1, c2, p);
}

int glifo_cerrar(RutaGlifo *r) {
    Punto cero = {0, 0};
    return glifo_anade(r, GLIFO_CERRAR, cero, cero, cero);
}

static void caja_punto(Rect *c, Punto p) {
    if (p.x < c->x0) c->x0 = p.x;
    if (p.y < c->y0) c->y0 = p.y;
    if (p.x > c->x1) c->x1 = p.x;
    if (p.y > c->y1) c->y1 = p.y;
}

static double bezier(double p0, double p1, double p2, double p3, double t) {
    double s = 1 - t;
    return s * s * s * p0 + 3 * s * s * t * p1 + 3 * s * t * t * p2 + t * t * t * p3;
}

// Extiende [*x0, *x1] con un tramo de Bézier cúbico en un eje.
static void caja_eje(double p0, double p1, double p2, double p3, double *x0, double *x1) {
    if (p0 < *x0) *x0 = p0;
    if (p0 > *x1) *x1 = p0;
    if (p3 < *x0) *x0 = p3;
    if (p3 > *x1) *x1 = p3;
    double a = -p0 + 3 * p1 - 3 * p2 + p3;
    double b = 2 * (p0 - 2 * p1 + p2);
    double c = p1 - p0;
    if (fabs(a) < 1e-12) {
        if (fabs(b) < 1e-12) return;
        double t = -c / b;
        if (t > 0 && t < 1) {
            double v = bezier(p0, p1, p2, p3, t);
            if (v < *x0) *x0 = v;
            if (v > *x1) *x1 = v;
        }
        return;
    }
    double disc = b * b - 4 * a * c;
    if (disc < 0) return;
    double raiz = sqrt(disc);
    for (int k = 0; k < 2; k++) {
        double t = (-b + (k ? -raiz : raiz)) / (2 * a);
        if (t > 0 && t < 1) {
            double v = bezier(p0, p1, p2, p3, t);
            if (v < *x0) *x0 = v;
            if (v > *x1) *x1 = v;
        }
    }
}

Rect glifo_caja(const RutaGlifo *r) {
    Rect c = rect_vacio();
    Punto actual = {0, 0};
    for (size_t k = 0; k < r->n; k++) {
        const GlifoSegmento *s = &r->segmentos[k];
        switch (s->tipo) {
            case GLIFO_MOVER:
            case GLIFO_LINEA:
                caja_punto(&c, s->destino);
                actual = s->destino;
                break;
            case GLIFO_CURVA:
                caja_eje(actual.x, s->c1.x, s->c2.x, s->destino.x, &c.x0, &c.x1);
                caja_eje(actual.y, s->c1.y, s->c2.y, s->destino.y, &c.y0, &c.y1);
                actual = s->destino;
                break;
            case GLIFO_CERRAR:
                break;
        }
    }
    return c;
}

// ------------------------------------------------------------------ aplanado

static Punto punto_medio(Punto a, Punto b) {
    Punto m = {(a.x + b.x) / 2, (a.y + b.y) / 2};
    return m;
}

static int aplanar_curva(RutaGlifo *r, Punto p0, Punto c1, Punto c2, Punto p3, double tol, int prof) {
    // Un punto no finito deja las distancias en NaN, que nunca es <= la
    // tolerancia: sin esto solo cortaría el tope de profundidad (2^18 hojas).
    if (!isfinite(p0.x) || !isfinite(p0.y) || !isfinite(c1.x) || !isfinite(c1.y) ||
        !isfinite(c2.x) || !isfinite(c2.y) || !isfinite(p3.x) || !isfinite(p3.y))
        return glifo_linea(r, p3);
    // La tolerancia no baja de APLANADO_TOL_MIN: con una Tf minúscula la
    // subdivisión llegaría a la profundidad máxima (2^18 segmentos por curva)
    // sin ganar nada visible. También recoge un tol negativo o NaN.
    if (!(tol >= APLANADO_TOL_MIN)) tol = APLANADO_TOL_MIN;
    double dx = p3.x - p0.x;
    double dy = p3.y - p0.y;
    double d1 = (c1.x - p0.x) * dy - (c1.y - p0.y) * dx;
    double d2 = (c2.x - p0.x) * dy - (c2.y - p0.y) * dx;
    double largo2 = dx * dx + dy * dy;
    if (prof >= 18 || (d1 * d1 <= tol * tol * largo2 && d2 * d2 <= tol * tol * largo2))
        return glifo_linea(r, p3);
    Punto a = punto_medio(p0, c1);
    Punto b = punto_medio(c1, c2);
    Punto c = punto_medio(c2, p3);
    Punto d = punto_medio(a, b);
    Punto e = punto_medio(b, c);
    Punto m = punto_medio(d, e);
    if (aplanar_curva(r, p0, a, d, m, tol, prof + 1) != 0) return -1;
    return aplanar_curva(r, m, e, c, p3, tol, prof + 1);
}

// Copia `curvas` a `r` escalada por `escala` y con las curvas aplanadas.
static int aplanar(const RutaGlifo *curvas, double escala, double tol, RutaGlifo *r) {
    Punto actual = {0, 0};
    for (size_t k = 0; k < curvas->n; k++) {
        const GlifoSegmento *s = &curvas->segmentos[k];
        Punto destino = {s->destino.x * escala, s->destino.y * escala};
        switch (s->tipo) {
            case GLIFO_MOVER:
                if (glifo_mover(r, destino) != 0) return -1;
                actual = destino;
                break;
            case GLIFO_LINEA:
                if (glifo_linea(r, destino) != 0) return -1;
                actual = destino;
                break;
            case GLIFO_CURVA: {
                Punto c1 = {s->c1.x * escala, s->c1.y * escala};
                Punto c2 = {s->c2.x * escala, s->c2.y * escala};
                if (aplanar_curva(r, actual, c1, c2, destino, tol, 0) != 0) return -1;
                actual = destino;
                break;
            }
            case GLIFO_CERRAR:
                if (glifo_cerrar(r) != 0) return -1;
                break;
        }
    }
    return 0;
}

static int copia_ruta(const RutaGlifo *origen, RutaGlifo *destino) {
    glifo_inicia(destino);
    if (origen->n == 0) return 0;
    if (glifo_reserva(destino, origen->n) != 0) return -1;
    memcpy(destino->segmentos, origen->segmentos, origen->n * sizeof *origen->segmentos);
    destino->n = origen->n;
    return 0;
}

// ------------------------------------------------------------------ estructuras

typedef struct {
    uint32_t etiqueta;
    uint32_t offset;
    uint32_t largo;
} TablaTTF;

// Font DICT individual dentro de un FDArray de CFF CID-keyed.
typedef struct {
    const uint8_t *subrs, *subrs_off;
    int subrs_tam;
    uint32_t nsubrs;
    double default_width;
    double nominal_width;
    double fm[6];  // matriz completa FontMatrix (has_fm != 0 si está definida)
    int has_fm;
} CffFD;

// Zonas de la tabla CFF ya localizadas.
typedef struct {
    const uint8_t *charstrings, *charstrings_off;
    int charstrings_tam;
    uint32_t ncharstrings;
    const uint8_t *subrs, *subrs_off;
    int subrs_tam;
    uint32_t nsubrs;
    const uint8_t *gsubrs, *gsubrs_off;
    int gsubrs_tam;
    uint32_t ngsubrs;
    const uint8_t *str_datos, *str_off;
    int str_tam;
    uint32_t nstrings;
    uint16_t *sid;  // SID (no-CID) o CID (CID-keyed) por GID; GID 0 es .notdef
    uint16_t enc_gid[256];  // CFF Encoding integrada (op 16): código 0..255 -> GID
    uint8_t tiene_enc;
    double default_width;
    double nominal_width;
    double top_fm[6];
    int has_top_fm;
    int es_cid;
    CffFD *fds;
    uint32_t nfds;
    uint8_t *fd_select;  // índice FD por GID (ncharstrings bytes); NULL si todo es FD 0
} Cff;

// Tabla post formato 1.0 y 2.0 (nombres de glifo para TrueType sin cmap o búsqueda por nombre).
typedef struct {
    int es_v1;
    uint16_t *idx;           // glyphNameIndex[ng]
    uint32_t ng;
    const uint8_t *nombres;  // zona de Pascal strings
    size_t nombres_n;
    uint32_t *custom_off;    // desplazamiento de cada Pascal string dentro de `nombres`
    uint32_t ncustom;
} Post;

typedef struct {
    const char *nombre;
    size_t nombre_n;
    const uint8_t *cs;
    size_t cs_n;
} T1Glifo;

typedef struct {
    uint8_t *mem;
    T1Glifo *glifos;
    int nglifos;
    const uint8_t **subrs;
    size_t *subrs_n;
    int nsubrs;
    double fm[6];
    char *enc[256];
} T1;

typedef struct {
    uint64_t clave;  // (código, tamaño redondeado)
    RutaGlifo ruta;
    Rect caja;
    int usada;
} EntradaCache;

// Caché de glifos: 1024 entradas (unas 80 KB por fuente) en una tabla hash
// abierta de 2048 huecos, así que la carga nunca pasa de 1/2. La expulsión es
// la de siempre: un anillo sobre las entradas que reescribe la más antigua.
#define CACHE_ENTRADAS 1024
#define CACHE_HUECOS (CACHE_ENTRADAS * 2)
#define TTF_MAX_TABLAS 64
#define GLIFO_PROFUNDIDAD_MAX 16

enum { TIPO_TTF = 1, TIPO_ESTANDAR14, TIPO_CFF, TIPO_TYPE1 };
enum { FAM_HELVETICA, FAM_TIMES, FAM_COURIER, FAM_SYMBOL, FAM_ZAPF };

typedef struct SustitutaCompartida SustitutaCompartida;

struct Fuente {
    const uint8_t *datos;  // prestados
    size_t n;
    int tipo;

    int upem;
    int ascendente, descendente, interlineado;  // unidades de glifo

    // TrueType / OpenType
    uint32_t base;
    TablaTTF tablas[TTF_MAX_TABLAS];
    int ntablas;
    int loca_larga;
    int num_glifos;
    int num_hmetrics;
    const uint8_t *loca;
    const uint8_t *glyf, *glyf_fin;
    const uint8_t *hmtx;
    const uint8_t *cmap4, *cmap4_fin;
    int cmap4_es_mac;  // (1, 0) MacRoman formato 4
    const uint8_t *cmap12, *cmap12_fin;
    const uint8_t *cmap0, *cmap0_fin;  // (1, 0) MacRoman formato 0
    const uint8_t *cmap6, *cmap6_fin;  // formato 6 (MacRoman o Unicode)
    int cmap6_es_mac;                  // 1 si cmap6 es (1, 0) MacRoman
    const uint8_t *cmap_sym, *cmap_sym_fin;  // Microsoft Symbol (3, 0) formato 4
    int simbolica;                           // /Flags & 4
    Post post;

    Cff cff;
    T1 t1;

    // 14 estándar
    int familia;
    int estilo;  // 0 normal, 1 negrita, 2 cursiva, 3 ambas
    int estilo_sustituta;  // bits reales de la sustituta cargada (0/1/2/3)
    Fuente *sustituta;
    uint8_t *datos_sustituta;  // solo si no hubo hueco para compartirla
    size_t datos_sustituta_tam;
    SustitutaCompartida *compartida;

    // caché de glifos aplanados por (código, tamaño): tabla hash abierta; el
    // índice guarda entrada + 1 (0 es hueco libre)
    EntradaCache cache[CACHE_ENTRADAS];
    int16_t indice[CACHE_HUECOS];
    unsigned siguiente;

    // buffers de trabajo reutilizados entre glifos, al máximo tamaño visto
    uint8_t *ttf_banderas;
    Punto *ttf_puntos;
    uint8_t *ttf_curva;
    int ttf_capacidad;
    RutaGlifo trabajo;

    // caché de GID canónico y contorno crudo por slice loca (o1, o2)
    struct {
        uint32_t o1, o2;
        int gid;
    } loca_canon[64];
    uint32_t glyf_cache_o1, glyf_cache_o2;
    RutaGlifo glyf_cache_ruta;
    Rect glyf_cache_caja;
    int glyf_cache_ok;
};

// ------------------------------------------------------------------ caché

// Índice de una clave en la tabla: mezcla de 64 bits (splitmix) recortada a los
// bits de CACHE_HUECOS, que es potencia de dos.
static uint32_t cache_hash(uint64_t clave) {
    clave ^= clave >> 30;
    clave *= UINT64_C(0xBF58476D1CE4E5B9);
    clave ^= clave >> 27;
    clave *= UINT64_C(0x94D049BB133111EB);
    clave ^= clave >> 31;
    return (uint32_t)clave & (CACHE_HUECOS - 1);
}

static EntradaCache *cache_busca(Fuente *f, uint64_t clave) {
    uint32_t i = cache_hash(clave);
    for (int paso = 0; paso < CACHE_HUECOS; paso++) {
        int v = f->indice[i];
        if (v == 0) return NULL;
        EntradaCache *e = &f->cache[v - 1];
        if (e->usada && e->clave == clave) return e;
        i = (i + 1) & (CACHE_HUECOS - 1);
    }
    return NULL;
}

// Primer hueco libre de la cadena de `clave`. Siempre hay uno: como mucho
// CACHE_ENTRADAS entradas ocupan CACHE_HUECOS huecos.
static uint32_t cache_hueco(Fuente *f, uint64_t clave) {
    uint32_t i = cache_hash(clave);
    while (f->indice[i] != 0) i = (i + 1) & (CACHE_HUECOS - 1);
    return i;
}

// Borra el hueco `hueco` desplazando hacia atrás el resto de su cadena (sondeo
// lineal): la tabla queda sin lápidas y las cadenas siguen intactas.
static void cache_quita(Fuente *f, uint32_t hueco) {
    uint32_t i = hueco;
    uint32_t j = hueco;
    for (;;) {
        j = (j + 1) & (CACHE_HUECOS - 1);
        int v = f->indice[j];
        if (v == 0) break;
        uint32_t k = cache_hash(f->cache[v - 1].clave);
        int cabe;
        if (i < j) cabe = k <= i || k > j;
        else cabe = k <= i && k > j;
        if (cabe) {
            f->indice[i] = v;
            i = j;
        }
    }
    f->indice[i] = 0;
}

// Saca del índice y libera la entrada `entrada` del anillo de expulsión.
static void cache_expulsa(Fuente *f, unsigned entrada) {
    EntradaCache *e = &f->cache[entrada];
    if (!e->usada) return;
    uint32_t i = cache_hash(e->clave);
    for (int paso = 0; paso < CACHE_HUECOS; paso++) {
        int v = f->indice[i];
        if (v == (int)(entrada + 1)) {
            cache_quita(f, i);
            break;
        }
        if (v == 0) break;
        i = (i + 1) & (CACHE_HUECOS - 1);
    }
    glifo_libre(&e->ruta);
    e->usada = 0;
}

// ------------------------------------------------------------------ TrueType

static const TablaTTF *ttf_tabla(const Fuente *f, const char *nombre) {
    uint32_t t = etiqueta(nombre);
    for (int k = 0; k < f->ntablas; k++)
        if (f->tablas[k].etiqueta == t) return &f->tablas[k];
    return NULL;
}

// Devuelve el estilo (bit 0 = negrita, bit 1 = cursiva) de la cara SFNT en
// `base`, o -1 si la cabecera no es válida.
static int ttf_estilo_cara(const Fuente *f, uint32_t base) {
    if ((uint64_t)base + 12 > f->n) return -1;
    uint32_t version = u32(f->datos + base);
    if (version != 0x00010000u && version != 0x74727565u && version != 0x4F54544Fu) return -1;
    int ntablas = u16(f->datos + base + 4);
    if (ntablas <= 0 || ntablas > TTF_MAX_TABLAS) return -1;
    if ((uint64_t)base + 12 + (uint64_t)ntablas * 16 > f->n) return -1;
    int mac_style = -1;
    int fs_sel = -1;
    uint32_t tag_head = etiqueta("head");
    uint32_t tag_os2 = etiqueta("OS/2");
    for (int k = 0; k < ntablas; k++) {
        const uint8_t *p = f->datos + base + 12 + (size_t)k * 16;
        uint32_t tag = u32(p);
        uint32_t off = u32(p + 8);
        uint32_t len = u32(p + 12);
        if ((size_t)off > f->n || (size_t)len > f->n - off) return -1;
        if (tag == tag_head && len >= 46) mac_style = u16(f->datos + off + 44);
        else if (tag == tag_os2 && len >= 64) fs_sel = u16(f->datos + off + 62);
    }
    int est = (mac_style >= 0) ? (mac_style & 3) : 0;
    if (est == 0 && fs_sel >= 0) {
        if (fs_sel & 0x20) est |= 1;
        if (fs_sel & 0x01) est |= 2;
    }
    return est;
}

static int ttf_carga_tablas(Fuente *f, int cara, int estilo_buscado) {
    if (f->n < 12) return -1;
    uint32_t base = 0;
    if (memcmp(f->datos, "ttcf", 4) == 0) {
        uint32_t ttc_ver = u32(f->datos + 4);
        if (ttc_ver != 0x00010000u && ttc_ver != 0x00020000u) return -1;
        uint32_t ncaras = u32(f->datos + 8);
        if (ncaras == 0 || (uint64_t)12 + (uint64_t)ncaras * 4 > f->n) return -1;
        uint32_t elegida = 0;
        if (cara >= 0) {
            if ((uint32_t)cara >= ncaras) return -1;
            elegida = (uint32_t)cara;
        } else if (estilo_buscado >= 0) {
            uint32_t lim = ncaras < 64u ? ncaras : 64u;
            for (uint32_t i = 0; i < lim; i++) {
                uint32_t off_i = u32(f->datos + 12 + (size_t)i * 4);
                if (ttf_estilo_cara(f, off_i) == (estilo_buscado & 3)) {
                    elegida = i;
                    break;
                }
            }
        }
        base = u32(f->datos + 12 + (size_t)elegida * 4);
        if ((uint64_t)base + 12 > f->n) return -1;
    } else if (cara > 0) {
        return -1;
    }
    f->base = base;
    uint32_t version = u32(f->datos + base);
    if (version != 0x00010000u && version != 0x74727565u && version != 0x4F54544Fu) return -1;
    int ntablas = u16(f->datos + base + 4);
    if (ntablas <= 0 || ntablas > TTF_MAX_TABLAS) return -1;
    if ((uint64_t)base + 12 + (uint64_t)ntablas * 16 > f->n) return -1;
    f->ntablas = ntablas;
    for (int k = 0; k < ntablas; k++) {
        const uint8_t *p = f->datos + base + 12 + (size_t)k * 16;
        f->tablas[k].etiqueta = u32(p);
        f->tablas[k].offset = u32(p + 8);
        f->tablas[k].largo = u32(p + 12);
        if ((size_t)f->tablas[k].offset >= f->n) {
            // Descarta entradas corruptas fuera del fichero (p. ej. issue3405r);
            // ttf_prepara seguirá rechazando si falta una tabla obligatoria.
            f->tablas[k].etiqueta = 0;
            f->tablas[k].offset = 0;
            f->tablas[k].largo = 0;
        } else if ((size_t)f->tablas[k].largo > f->n - f->tablas[k].offset) {
            // Recorta tablas truncadas por pocos bytes (p. ej. bug1050040:
            // /Length un byte menor que /Length1) en lugar de descartar la tabla.
            f->tablas[k].largo = (uint32_t)(f->n - f->tablas[k].offset);
        }
    }
    return 0;
}

static int cff_prepara(Fuente *f, const TablaTTF *tabla);  // más abajo
static int cff_charset_prepara(Fuente *f, const uint8_t *c, const uint8_t *fin, uint32_t offset);
static int cff_encoding_prepara(Fuente *f, const uint8_t *c, const uint8_t *fin, uint32_t offset);
static int ttf_post_prepara(Fuente *f);
static int ttf_post_uni_gid(const Fuente *f, int u);
static int unicode_a_macroman(int u);

static int ttf_cmap_prepara(Fuente *f) {
    const TablaTTF *t = ttf_tabla(f, "cmap");
    if (!t || t->largo < 4) return -1;
    const uint8_t *c = f->datos + t->offset;
    const uint8_t *fin = c + t->largo;
    int nrec = u16(c + 2);
    if ((size_t)(fin - c) < 4 + (size_t)nrec * 8) return -1;
    int mejor4 = -1, mejor12 = -1, mejor0 = -1, mejor6 = -1;
    for (int k = 0; k < nrec; k++) {
        const uint8_t *rec = c + 4 + (size_t)k * 8;
        uint16_t pid = u16(rec), eid = u16(rec + 2);
        uint32_t off = u32(rec + 4);
        if ((size_t)off + 2 > (size_t)(fin - c)) continue;
        const uint8_t *sub = c + off;
        uint16_t formato = u16(sub);
        if (formato == 12) {
            if ((size_t)off + 16 > (size_t)(fin - c)) continue;
            uint32_t grupos = u32(sub + 12);
            uint64_t largo = 16 + (uint64_t)grupos * 12;
            if ((uint64_t)(fin - sub) < largo) continue;
            int puntos = 100;
            if (pid == 3 && eid == 10) puntos += 20;
            else if (pid == 0) puntos += 10;
            else if (pid == 3 && eid == 1) puntos += 5;
            if (puntos > mejor12) {
                mejor12 = puntos;
                f->cmap12 = sub;
                f->cmap12_fin = sub + (size_t)largo;
            }
        } else if (formato == 4) {
            if ((size_t)off + 16 > (size_t)(fin - c)) continue;
            int seg = u16(sub + 6) / 2;
            if (seg <= 0) continue;
            uint32_t largo = u16(sub + 2);
            if (largo < 16u + 8u * (uint32_t)seg) continue;
            if ((size_t)off + largo > (size_t)(fin - c)) continue;
            if (pid == 3 && eid == 0) {
                f->cmap_sym = sub;
                f->cmap_sym_fin = sub + largo;
                continue;
            }
            int puntos = 50;
            if (pid == 3 && eid == 1) puntos += 20;
            else if (pid == 0) puntos += 10;
            else if (pid == 1 && eid == 0) puntos += 5;
            if (puntos > mejor4) {
                mejor4 = puntos;
                f->cmap4 = sub;
                f->cmap4_fin = sub + largo;
                f->cmap4_es_mac = (pid == 1 && eid == 0);
            }
        } else if (formato == 6) {
            if ((size_t)off + 10 > (size_t)(fin - c)) continue;
            uint32_t count = u16(sub + 8);
            uint32_t largo = 10u + count * 2u;
            if ((size_t)off + largo > (size_t)(fin - c)) continue;
            int puntos = -1;
            if (pid == 3 && eid == 1) puntos = 60;
            else if (pid == 0) puntos = 50;
            else if (pid == 1 && eid == 0) puntos = 20;
            if (puntos > mejor6) {
                mejor6 = puntos;
                f->cmap6 = sub;
                f->cmap6_fin = sub + largo;
                f->cmap6_es_mac = (pid == 1 && eid == 0);
            }
        } else if (formato == 0 && pid == 1 && eid == 0) {
            if ((size_t)off + 262 > (size_t)(fin - c)) continue;
            int puntos = (pid == 1 && eid == 0) ? 20 : 10;
            if (puntos > mejor0) {
                mejor0 = puntos;
                f->cmap0 = sub;
                f->cmap0_fin = sub + 262;
            }
        }
    }
    return (f->cmap4 || f->cmap12 || f->cmap_sym || f->cmap6 || f->cmap0) ? 0 : -1;
}

static int ttf_prepara(Fuente *f) {
    const TablaTTF *head = ttf_tabla(f, "head");
    if (!head || head->largo < 54) return -1;
    const uint8_t *h = f->datos + head->offset;
    f->upem = u16(h + 18);
    if (f->upem <= 0) return -1;
    f->loca_larga = i16(h + 50) != 0;

    const TablaTTF *hhea = ttf_tabla(f, "hhea");
    if (!hhea || hhea->largo < 36) return -1;
    const uint8_t *hh = f->datos + hhea->offset;
    f->ascendente = i16(hh + 4);
    f->descendente = i16(hh + 6);
    f->interlineado = i16(hh + 8);
    f->num_hmetrics = u16(hh + 34);

    const TablaTTF *maxp = ttf_tabla(f, "maxp");
    if (!maxp || maxp->largo < 6) return -1;
    f->num_glifos = u16(f->datos + maxp->offset + 4);
    if (f->num_glifos <= 0) return -1;

    const TablaTTF *hmtx = ttf_tabla(f, "hmtx");
    if (!hmtx || hmtx->largo < 4) {
        // Algunos PDF incrustan TrueType sin hmtx (los anchos vienen en /Widths).
        f->hmtx = NULL;
        f->num_hmetrics = 0;
    } else {
        if (f->num_hmetrics < 0 || (size_t)f->num_hmetrics * 4u > hmtx->largo)
            f->num_hmetrics = (int)(hmtx->largo / 4u);
        f->hmtx = f->datos + hmtx->offset;
    }

    const TablaTTF *loca = ttf_tabla(f, "loca");
    const TablaTTF *glyf = ttf_tabla(f, "glyf");
    if (loca && glyf) {
        size_t entry_tam = f->loca_larga ? 4u : 2u;
        size_t necesario = (size_t)(f->num_glifos + 1) * entry_tam;
        if (glyf->largo == 0 || loca->largo < 2u * entry_tam) return -1;
        if (loca->largo < necesario) {
            // Subconjuntos con tabla loca recortada (p. ej. issue14618).
            int max_g = (int)(loca->largo / entry_tam) - 1;
            if (max_g <= 0) return -1;
            f->num_glifos = max_g;
        }
        f->loca = f->datos + loca->offset;
        f->glyf = f->datos + glyf->offset;
        f->glyf_fin = f->glyf + glyf->largo;
    } else {
        const TablaTTF *cff = ttf_tabla(f, "CFF ");
        if (!cff) return -1;  // sin contornos: no sirve
        if (cff_prepara(f, cff) != 0) return -1;
    }
    // TrueType sin cmap sigue siendo útil para dibujar por GID o nombres post v2.0.
    (void)ttf_cmap_prepara(f);
    (void)ttf_post_prepara(f);
    return 0;
}

static uint32_t ttf_loca(const Fuente *f, int gid) {
    if (!f->loca || gid < 0 || gid > f->num_glifos) return 0;
    if (f->loca_larga) return u32(f->loca + (size_t)gid * 4);
    return (uint32_t)u16(f->loca + (size_t)gid * 2) * 2;
}

static int ttf_cmap4_busca(const Fuente *f, const uint8_t *s, const uint8_t *fin_s, int u) {
    if (!s || u < 0 || u > 0xFFFF) return 0;
    int seg = u16(s + 6) / 2;
    if (seg <= 0) return 0;
    const uint8_t *fin = s + 14;
    const uint8_t *ini = fin + (size_t)seg * 2 + 2;
    const uint8_t *delta = ini + (size_t)seg * 2;
    const uint8_t *rango = delta + (size_t)seg * 2;
    int lo = 0, hi = seg;
    while (lo < hi) {
        int mid = (lo + hi) / 2;
        if (u16(fin + (size_t)mid * 2) < u) lo = mid + 1;
        else hi = mid;
    }
    if (lo >= seg) return 0;
    int inicio = u16(ini + (size_t)lo * 2);
    if (u < inicio) return 0;
    int d = i16(delta + (size_t)lo * 2);
    int ro = i16(rango + (size_t)lo * 2);
    int gid;
    if (ro == 0) {
        gid = (u + d) & 0xFFFF;
    } else {
        if (ro < 0) return 0;
        size_t pos = (size_t)(rango - s) + (size_t)lo * 2 + (size_t)ro +
                     (size_t)(u - inicio) * 2;
        if (pos + 2 > (size_t)(fin_s - s)) return 0;
        gid = u16(s + pos);
        if (gid != 0) gid = (gid + d) & 0xFFFF;
    }
    return (gid > 0 && gid < f->num_glifos) ? gid : 0;
}

static int ttf_glifo_simbolico(const Fuente *f, int codigo) {
    if (!f || !f->cmap_sym || codigo < 0) return 0;
    if (codigo <= 0xFF) {
        int g = ttf_cmap4_busca(f, f->cmap_sym, f->cmap_sym_fin, 0xF000 + codigo);
        if (g > 0) return g;
    }
    return ttf_cmap4_busca(f, f->cmap_sym, f->cmap_sym_fin, codigo);
}

static int ttf_glifo_por_unicode_ex(const Fuente *f, int u, int usar_sym) {
    if (u < 0) return 0;
    if (usar_sym && f->simbolica && f->cmap_sym) {
        int g = ttf_glifo_simbolico(f, u);
        if (g > 0) return g;
    }
    if (f->cmap12) {
        const uint8_t *s = f->cmap12;
        uint32_t ng = u32(s + 12);
        uint32_t lo = 0, hi = ng;
        while (lo < hi) {
            uint32_t mid = lo + (hi - lo) / 2;
            const uint8_t *g = s + 16 + (size_t)mid * 12;
            uint32_t ini = u32(g), fin = u32(g + 4), gid = u32(g + 8);
            if ((uint32_t)u < ini) {
                hi = mid;
            } else if ((uint32_t)u > fin) {
                lo = mid + 1;
            } else {
                uint64_t r = (uint64_t)gid + (uint64_t)((uint32_t)u - ini);
                return (r > 0 && r < (uint64_t)f->num_glifos) ? (int)r : 0;
            }
        }
    }
    if (f->cmap4 && !f->cmap4_es_mac && u <= 0xFFFF) {
        int g = ttf_cmap4_busca(f, f->cmap4, f->cmap4_fin, u);
        if (g > 0) return g;
    }
    if (f->cmap4 && f->cmap4_es_mac) {
        int mc = unicode_a_macroman(u);
        if (mc >= 0) {
            int g = ttf_cmap4_busca(f, f->cmap4, f->cmap4_fin, mc);
            if (g > 0) return g;
        }
    }
    if (f->cmap6) {
        int code = f->cmap6_es_mac ? unicode_a_macroman(u) : u;
        if (code >= 0) {
            uint16_t first = u16(f->cmap6 + 6);
            uint16_t count = u16(f->cmap6 + 8);
            if (code >= first && code < first + count) {
                int gid = u16(f->cmap6 + 10 + (size_t)(code - first) * 2);
                if (gid > 0 && gid < f->num_glifos) return gid;
            }
        }
    }
    if (f->cmap0) {
        int mc = unicode_a_macroman(u);
        if (mc >= 0 && mc < 256) {
            int gid = f->cmap0[6 + mc];
            if (gid > 0 && gid < f->num_glifos) return gid;
        }
    }
    if (usar_sym && f->cmap_sym) return ttf_glifo_simbolico(f, u);
    if (!f->cmap4 && !f->cmap12 && !f->cmap6 && !f->cmap0 && (f->post.idx || f->post.es_v1))
        return ttf_post_uni_gid(f, u);
    return 0;
}

static int ttf_glifo_por_unicode(const Fuente *f, int u) {
    return ttf_glifo_por_unicode_ex(f, u, 1);
}

static int ttf_avance_gid(const Fuente *f, int gid) {
    if (!f->hmtx || f->num_hmetrics <= 0) return 0;
    if (gid < 0) gid = 0;
    if (gid >= f->num_hmetrics) gid = f->num_hmetrics - 1;
    return u16(f->hmtx + (size_t)gid * 4);
}

// ------------------------------------------------------------------ contornos glyf

static int glifo_cuadratica(RutaGlifo *r, Punto control, Punto destino) {
    Punto p0 = {0, 0};
    if (r->n > 0) p0 = r->segmentos[r->n - 1].destino;
    Punto c1 = {p0.x + 2.0 / 3.0 * (control.x - p0.x), p0.y + 2.0 / 3.0 * (control.y - p0.y)};
    Punto c2 = {destino.x + 2.0 / 3.0 * (control.x - destino.x),
                destino.y + 2.0 / 3.0 * (control.y - destino.y)};
    return glifo_curva(r, c1, c2, destino);
}

static int contorno_a_ruta(const Punto *pts, const uint8_t *curva, int inicio, int fin, RutaGlifo *r) {
    int n = fin - inicio + 1;
    if (n <= 0) return 0;
    int primero = -1;
    for (int k = 0; k < n; k++)
        if (curva[inicio + k]) {
            primero = k;
            break;
        }
    if (primero < 0) {
        // todos los puntos fuera de curva: se arranca en el punto medio entre
        // el último y el primero, y cada punto es el control del siguiente
        if (glifo_mover(r, punto_medio(pts[fin], pts[inicio])) != 0) return -1;
        for (int k = 0; k < n; k++) {
            Punto control = pts[inicio + k];
            Punto siguiente = pts[inicio + (k + 1) % n];
            if (glifo_cuadratica(r, control, punto_medio(control, siguiente)) != 0) return -1;
        }
        return glifo_cerrar(r);
    }
    if (glifo_mover(r, pts[inicio + primero]) != 0) return -1;
    int paso = 1;
    while (paso <= n) {
        int idx = (primero + paso) % n;
        int ik = inicio + idx;
        if (curva[ik]) {
            if (glifo_linea(r, pts[ik]) != 0) return -1;
            paso++;
        } else {
            Punto control = pts[ik];
            int isig = (idx + 1) % n;
            if (curva[inicio + isig]) {
                if (glifo_cuadratica(r, control, pts[inicio + isig]) != 0) return -1;
                paso += 2;
            } else {
                if (glifo_cuadratica(r, control, punto_medio(control, pts[inicio + isig])) != 0)
                    return -1;
                paso++;
            }
        }
    }
    return glifo_cerrar(r);
}

// Reserva (si hace falta) los buffers de trabajo del intérprete glyf: viven en
// la Fuente y crecen al máximo visto, así que tras el primer glifo grande un
// glifo no reserva nada.
static int ttf_reserva_trabajo(Fuente *f, int npts) {
    if (npts <= f->ttf_capacidad) return 0;
    size_t cap = f->ttf_capacidad > 0 ? (size_t)f->ttf_capacidad : 64;
    while (cap < (size_t)npts) cap *= 2;
    uint8_t *banderas = (uint8_t *)realloc(f->ttf_banderas, cap);
    if (!banderas) return -1;
    f->ttf_banderas = banderas;
    Punto *puntos = (Punto *)realloc(f->ttf_puntos, cap * sizeof *puntos);
    if (!puntos) return -1;
    f->ttf_puntos = puntos;
    uint8_t *curva = (uint8_t *)realloc(f->ttf_curva, cap);
    if (!curva) return -1;
    f->ttf_curva = curva;
    f->ttf_capacidad = (int)cap;
    return 0;
}

static int ttf_simple(Fuente *f, const uint8_t *p, const uint8_t *fin, int ncontornos,
                      RutaGlifo *r) {
    if (ncontornos <= 0) return 0;
    if ((size_t)(fin - p) < (size_t)ncontornos * 2 + 2) return 0;
    const uint8_t *finales = p;
    p += (size_t)ncontornos * 2;
    int npts = (int)u16(finales + (size_t)(ncontornos - 1) * 2) + 1;
    if (npts <= 0 || npts > (1 << 20)) return 0;
    int instrucciones = u16(p);
    p += 2;
    if (fin - p < instrucciones) return 0;
    p += instrucciones;

    if (ttf_reserva_trabajo(f, npts) != 0) return -1;
    uint8_t *banderas = f->ttf_banderas;
    int k = 0;
    while (k < npts) {
        if (p >= fin) return 0;
        uint8_t b = *p++;
        banderas[k++] = b;
        if (b & 8) {
            if (p >= fin) return 0;
            int rep = *p++;
            if (k + rep > npts) return 0;
            while (rep-- > 0) banderas[k++] = b;
        }
    }

    Punto *pts = f->ttf_puntos;
    uint8_t *curva = f->ttf_curva;

    int vx = 0;
    for (int q = 0; q < npts; q++) {
        uint8_t b = banderas[q];
        if (b & 2) {
            if (p >= fin) return 0;
            int d = *p++;
            vx += (b & 16) ? d : -d;
        } else if (!(b & 16)) {
            if (fin - p < 2) return 0;
            vx += i16(p);
            p += 2;
        }
        pts[q].x = vx;
    }
    int vy = 0;
    for (int q = 0; q < npts; q++) {
        uint8_t b = banderas[q];
        if (b & 4) {
            if (p >= fin) return 0;
            int d = *p++;
            vy += (b & 32) ? d : -d;
        } else if (!(b & 32)) {
            if (fin - p < 2) return 0;
            vy += i16(p);
            p += 2;
        }
        pts[q].y = vy;
        curva[q] = (b & 1) ? 1 : 0;
    }

    int inicio = 0;
    for (int c = 0; c < ncontornos; c++) {
        int ultimo = u16(finales + (size_t)c * 2);
        if (ultimo < inicio || ultimo >= npts) break;
        if (contorno_a_ruta(pts, curva, inicio, ultimo, r) != 0) return -1;
        inicio = ultimo + 1;
    }
    return 0;
}

static int ttf_contorno(Fuente *f, int gid, RutaGlifo *r, int profundidad, int *componentes);

static int ttf_compuesto(Fuente *f, const uint8_t *p, const uint8_t *fin, RutaGlifo *r,
                         int profundidad, int *componentes) {
    if (profundidad > GLIFO_PROFUNDIDAD_MAX) return 0;
    for (;;) {
        if (fin - p < 4) return 0;
        uint16_t banderas = u16(p);
        uint16_t gid = u16(p + 2);
        p += 4;
        // Presupuesto de componentes: sin él, un compuesto que se referencia
        // a sí mismo muchas veces explota en anchura aunque no añada segmentos.
        if (*componentes <= 0) return -1;
        (*componentes)--;
        double dx = 0, dy = 0;
        if (banderas & 0x0001) {  // argumentos de 16 bits
            if (fin - p < 4) return 0;
            if (banderas & 0x0002) {
                dx = i16(p);
                dy = i16(p + 2);
            }
            p += 4;
        } else {
            if (fin - p < 2) return 0;
            if (banderas & 0x0002) {
                dx = (int8_t)p[0];
                dy = (int8_t)p[1];
            }
            p += 2;
        }
        double a = 1, b = 0, c = 0, d = 1;
        if (banderas & 0x0008) {  // escala uniforme
            if (fin - p < 2) return 0;
            a = d = i16(p) / 16384.0;
            p += 2;
        } else if (banderas & 0x0040) {  // escala X e Y
            if (fin - p < 4) return 0;
            a = i16(p) / 16384.0;
            d = i16(p + 2) / 16384.0;
            p += 4;
        } else if (banderas & 0x0080) {  // matriz 2x2
            if (fin - p < 8) return 0;
            a = i16(p) / 16384.0;
            b = i16(p + 2) / 16384.0;
            c = i16(p + 4) / 16384.0;
            d = i16(p + 6) / 16384.0;
            p += 8;
        }
        Matriz m = {a, b, c, d, dx, dy};
        size_t desde = r->n;
        if (ttf_contorno(f, gid, r, profundidad + 1, componentes) != 0) return -1;
        for (size_t k = desde; k < r->n; k++) {
            GlifoSegmento *s = &r->segmentos[k];
            s->destino = matriz_aplica(m, s->destino);
            s->c1 = matriz_aplica(m, s->c1);
            s->c2 = matriz_aplica(m, s->c2);
        }
        if (!(banderas & 0x0020)) break;  // más componentes
    }
    return 0;
}

static int ttf_contorno(Fuente *f, int gid, RutaGlifo *r, int profundidad, int *componentes) {
    if (gid <= 0 || gid >= f->num_glifos) return 0;
    if (!f->glyf || !f->loca) return 0;
    if (profundidad > GLIFO_PROFUNDIDAD_MAX) return 0;
    uint32_t o1 = ttf_loca(f, gid);
    uint32_t o2 = ttf_loca(f, gid + 1);
    if (o2 <= o1) return 0;
    if ((size_t)o2 > (size_t)(f->glyf_fin - f->glyf)) return 0;
    const uint8_t *p = f->glyf + o1;
    const uint8_t *fin = f->glyf + o2;
    if (fin - p < 10) return 0;
    int ncontornos = i16(p);
    p += 10;
    if (ncontornos >= 0) return ttf_simple(f, p, fin, ncontornos, r);
    return ttf_compuesto(f, p, fin, r, profundidad, componentes);
}

// ------------------------------------------------------------------ CFF

typedef struct {
    uint32_t charstrings;
    uint32_t privado_tam, privado_off;
    uint32_t subrs_locales;
    uint32_t charset;
    uint32_t encoding;
    uint32_t fd_array;
    uint32_t fd_select;
    int es_cid;
    double fm[6];
    int has_fm;
    double default_width;
    double nominal_width;
} CffDict;

// Número real de un DICT CFF (operando 30): nibbles hasta el 0xF final.
static int cff_real(const uint8_t **p, const uint8_t *fin, double *out) {
    char buf[64];
    int n = 0, listo = 0;
    while (*p < fin && !listo) {
        int byte = *(*p)++;
        for (int k = 0; k < 2 && !listo; k++) {
            int nib = k ? (byte & 15) : (byte >> 4);
            if (nib <= 9) {
                if (n < 63) buf[n++] = (char)('0' + nib);
            } else if (nib == 0xa) {
                if (n < 63) buf[n++] = '.';
            } else if (nib == 0xb) {
                if (n < 63) buf[n++] = 'E';
            } else if (nib == 0xc) {
                if (n < 62) {
                    buf[n++] = 'E';
                    buf[n++] = '-';
                }
            } else if (nib == 0xe) {
                if (n < 63) buf[n++] = '-';
            } else if (nib == 0xf) {
                listo = 1;
            }
        }
    }
    buf[n] = 0;
    double v = 0, frac = 0, escala = 1;
    int i = 0, signo = 1, exp_signo = 1, exp = 0, visto_punto = 0;
    if (buf[i] == '-') {
        signo = -1;
        i++;
    }
    for (; buf[i]; i++) {
        if (buf[i] == '.') {
            visto_punto = 1;
            continue;
        }
        if (buf[i] == 'E') {
            i++;
            if (buf[i] == '-') {
                exp_signo = -1;
                i++;
            }
            for (; buf[i] >= '0' && buf[i] <= '9'; i++)
                if (exp < 1000) exp = exp * 10 + (buf[i] - '0');
            break;
        }
        if (buf[i] < '0' || buf[i] > '9') continue;
        if (!visto_punto) v = v * 10 + (buf[i] - '0');
        else {
            escala *= 10;
            frac = frac * 10 + (buf[i] - '0');
        }
    }
    v = signo * (v + frac / escala);
    while (exp-- > 0) v = exp_signo > 0 ? v * 10 : v / 10;
    *out = v;
    return listo;
}

static uint32_t cff_offset(const uint8_t *tabla, int tam, uint32_t k) {
    const uint8_t *p = tabla + (size_t)k * (size_t)tam;
    uint32_t v = 0;
    for (int i = 0; i < tam; i++) v = (v << 8) | p[i];
    return v;
}

// Lee un INDEX de CFF. Deja en `datos` el inicio de la zona de objetos y en
// `offsets` la tabla de desplazamientos (base 1). Devuelve el número de objetos
// (0 también si el INDEX está mal formado; el llamante valida después).
static uint32_t cff_index(const uint8_t **p, const uint8_t *fin, const uint8_t **datos,
                          const uint8_t **offsets, int *tam) {
    *datos = NULL;
    *offsets = NULL;
    *tam = 0;
    if (fin - *p < 2) return 0;
    uint32_t cuenta = u16(*p);
    *p += 2;
    if (cuenta == 0) {
        *datos = *p;
        return 0;
    }
    if (*p >= fin) return 0;
    int t = **p;
    *p += 1;
    if (t < 1 || t > 4) return 0;
    size_t cabecera = (size_t)(cuenta + 1) * (size_t)t;
    if ((size_t)(fin - *p) < cabecera) return 0;
    *offsets = *p;
    *tam = t;
    *p += cabecera;
    *datos = *p;
    {
        // Los desplazamientos son crecientes y empiezan en 1; el último no
        // puede pasar de la zona de datos.
        uint32_t previo = 1;
        for (uint32_t k = 0; k <= cuenta; k++) {
            uint32_t v = cff_offset(*offsets, t, k);
            if (v < previo) return 0;
            previo = v;
        }
        if (previo - 1 > (uint32_t)(fin - *p)) return 0;
        *p += previo - 1;  // el INDEX siguiente empieza detrás de los objetos
    }
    return cuenta;
}

static const uint8_t *cff_objeto(const uint8_t *datos, const uint8_t *offsets, int tam,
                                uint32_t k, const uint8_t **fin) {
    uint32_t a = cff_offset(offsets, tam, k);
    uint32_t b = cff_offset(offsets, tam, k + 1);
    if (b < a || a == 0) {
        *fin = datos;
        return datos;
    }
    *fin = datos + (b - 1);
    return datos + (a - 1);
}

static uint32_t cff_u32(double v) {
    return (isfinite(v) && v >= 0.0 && v <= 4294967295.0) ? (uint32_t)v : 0u;
}

static void cff_dict(const uint8_t *p, const uint8_t *fin, CffDict *d) {
    double pila[48];
    int n = 0;
    while (p < fin) {
        int b = *p++;
        if (b <= 21) {
            switch (b) {
                case 12: {  // operador de dos bytes
                    if (p >= fin) return;
                    int op2 = *p++;
                    if (op2 == 7 && n >= 1) {  // FontMatrix
                        if (n >= 6) {
                            int ok = 1;
                            for (int i = 0; i < 6; i++) {
                                if (!isfinite(pila[n - 6 + i])) { ok = 0; break; }
                            }
                            if (ok && (pila[n - 6] != 0.0 || pila[n - 5] != 0.0)) {
                                for (int i = 0; i < 6; i++) d->fm[i] = pila[n - 6 + i];
                                if (d->fm[1] == 0.0 && d->fm[2] == 0.0 &&
                                    d->fm[3] == 0.0 && d->fm[0] != 0.0)
                                    d->fm[3] = d->fm[0];
                                d->has_fm = 1;
                            }
                        } else if (isfinite(pila[0]) && pila[0] != 0.0) {
                            d->fm[0] = pila[0];
                            d->fm[1] = 0.0;
                            d->fm[2] = 0.0;
                            d->fm[3] = pila[0];
                            d->fm[4] = 0.0;
                            d->fm[5] = 0.0;
                            d->has_fm = 1;
                        }
                    }
                    else if (op2 == 30) d->es_cid = 1;                                        // ROS
                    else if (op2 == 36 && n >= 1) d->fd_array = cff_u32(pila[n - 1]);         // FDArray
                    else if (op2 == 37 && n >= 1) d->fd_select = cff_u32(pila[n - 1]);        // FDSelect
                    break;
                }
                case 15:  // charset
                    if (n >= 1) d->charset = cff_u32(pila[n - 1]);
                    break;
                case 16:  // Encoding
                    if (n >= 1) d->encoding = cff_u32(pila[n - 1]);
                    break;
                case 17:  // CharStrings
                    if (n >= 1) d->charstrings = cff_u32(pila[n - 1]);
                    break;
                case 18:  // Private [tamaño desplazamiento]
                    if (n >= 2) {
                        d->privado_tam = cff_u32(pila[n - 2]);
                        d->privado_off = cff_u32(pila[n - 1]);
                    }
                    break;
                case 19:  // Subrs (dentro del DICT privado)
                    if (n >= 1) d->subrs_locales = cff_u32(pila[n - 1]);
                    break;
                case 20:  // defaultWidthX (dentro del DICT privado)
                    if (n >= 1) d->default_width = pila[n - 1];
                    break;
                case 21:  // nominalWidthX (dentro del DICT privado)
                    if (n >= 1) d->nominal_width = pila[n - 1];
                    break;
                default:
                    break;
            }
            n = 0;
        } else if (b == 28) {
            if (fin - p < 2) return;
            if (n < 48) pila[n++] = i16(p);
            p += 2;
        } else if (b == 29) {
            if (fin - p < 4) return;
            if (n < 48) pila[n++] = (double)(int32_t)u32(p);
            p += 4;
        } else if (b == 30) {
            double v = 0;
            (void)cff_real(&p, fin, &v);
            if (n < 48) pila[n++] = v;
        } else if (b >= 32 && b <= 246) {
            if (n < 48) pila[n++] = b - 139;
        } else if (b >= 247 && b <= 250) {
            if (p >= fin) return;
            if (n < 48) pila[n++] = (b - 247) * 256 + *p + 108;
            p++;
        } else if (b >= 251 && b <= 254) {
            if (p >= fin) return;
            if (n < 48) pila[n++] = -(b - 251) * 256 - *p - 108;
            p++;
        }
    }
}

static int cff_prepara(Fuente *f, const TablaTTF *tabla) {
    const uint8_t *c = f->datos + tabla->offset;
    const uint8_t *fin = c + tabla->largo;
    if (fin - c < 4) return -1;
    int hdr = c[2];
    if (hdr < 4 || (size_t)hdr > (size_t)(fin - c)) return -1;
    const uint8_t *p = c + hdr;
    const uint8_t *datos = NULL, *offs = NULL;
    int tam = 0;

    (void)cff_index(&p, fin, &datos, &offs, &tam);  // Name INDEX
    const uint8_t *top_datos = NULL, *top_off = NULL;
    int top_tam = 0;
    uint32_t ntop = cff_index(&p, fin, &top_datos, &top_off, &top_tam);
    if (ntop < 1 || !top_off) return -1;
    f->cff.nstrings = cff_index(&p, fin, &f->cff.str_datos, &f->cff.str_off, &f->cff.str_tam);
    f->cff.ngsubrs = cff_index(&p, fin, &f->cff.gsubrs, &f->cff.gsubrs_off,
                              &f->cff.gsubrs_tam);  // Global Subr INDEX

    CffDict d;
    memset(&d, 0, sizeof d);
    const uint8_t *ini, *fin_dict;
    ini = cff_objeto(top_datos, top_off, top_tam, 0, &fin_dict);
    cff_dict(ini, fin_dict, &d);
    if (d.charstrings == 0 || (size_t)d.charstrings >= (size_t)(fin - c)) return -1;

    p = c + d.charstrings;
    f->cff.ncharstrings = cff_index(&p, fin, &f->cff.charstrings, &f->cff.charstrings_off,
                                    &f->cff.charstrings_tam);
    if (f->cff.ncharstrings == 0 || !f->cff.charstrings_off) return -1;

    f->cff.es_cid = d.es_cid;
    memcpy(f->cff.top_fm, d.fm, sizeof d.fm);
    f->cff.has_top_fm = d.has_fm;
    if (d.es_cid && d.fd_array > 0 && (size_t)d.fd_array < (size_t)(fin - c)) {
        const uint8_t *fp = c + d.fd_array;
        const uint8_t *fda_datos = NULL, *fda_off = NULL;
        int fda_tam = 0;
        uint32_t nfds = cff_index(&fp, fin, &fda_datos, &fda_off, &fda_tam);
        if (nfds == 0 || nfds > 256 || !fda_off) return -1;
        f->cff.fds = (CffFD *)calloc(nfds, sizeof *f->cff.fds);
        if (!f->cff.fds) return -1;
        f->cff.nfds = nfds;
        for (uint32_t i = 0; i < nfds; i++) {
            const uint8_t *fd_fin;
            const uint8_t *fd_ini = cff_objeto(fda_datos, fda_off, fda_tam, i, &fd_fin);
            CffDict fd_d;
            memset(&fd_d, 0, sizeof fd_d);
            cff_dict(fd_ini, fd_fin, &fd_d);
            memcpy(f->cff.fds[i].fm, fd_d.fm, sizeof fd_d.fm);
            f->cff.fds[i].has_fm = fd_d.has_fm;
            if (fd_d.privado_tam > 0) {
                if ((uint64_t)fd_d.privado_off + fd_d.privado_tam > (uint64_t)(fin - c))
                    return -1;
                const uint8_t *priv = c + fd_d.privado_off;
                CffDict pd;
                memset(&pd, 0, sizeof pd);
                cff_dict(priv, priv + fd_d.privado_tam, &pd);
                f->cff.fds[i].default_width = pd.default_width;
                f->cff.fds[i].nominal_width = pd.nominal_width;
                if (pd.subrs_locales > 0 &&
                    (uint64_t)fd_d.privado_off + pd.subrs_locales < (uint64_t)(fin - c)) {
                    const uint8_t *sp = priv + pd.subrs_locales;
                    f->cff.fds[i].nsubrs = cff_index(&sp, fin, &f->cff.fds[i].subrs,
                                                     &f->cff.fds[i].subrs_off,
                                                     &f->cff.fds[i].subrs_tam);
                }
            }
        }
        if (d.fd_select > 0 && (size_t)d.fd_select < (size_t)(fin - c)) {
            uint32_t ncs = f->cff.ncharstrings;
            f->cff.fd_select = (uint8_t *)calloc(ncs, 1);
            if (!f->cff.fd_select) return -1;
            const uint8_t *sp = c + d.fd_select;
            int fmt = *sp++;
            if (fmt == 0) {
                if ((size_t)(fin - sp) < ncs) return -1;
                for (uint32_t g = 0; g < ncs; g++)
                    f->cff.fd_select[g] = sp[g] < nfds ? sp[g] : 0;
            } else if (fmt == 3) {
                if (fin - sp < 4) return -1;
                uint32_t nr = u16(sp);
                sp += 2;
                if ((size_t)(fin - sp) < (size_t)nr * 3u + 2u) return -1;
                uint32_t sentinel = u16(sp + (size_t)nr * 3u);
                for (uint32_t r = 0; r < nr; r++) {
                    uint32_t first = u16(sp + (size_t)r * 3u);
                    uint8_t fd = sp[(size_t)r * 3u + 2u];
                    uint32_t last = (r + 1 < nr) ? u16(sp + (size_t)(r + 1) * 3u) : sentinel;
                    if (last > ncs) last = ncs;
                    if (fd >= nfds) fd = 0;
                    for (uint32_t g = first; g < last; g++) f->cff.fd_select[g] = fd;
                }
            } else {
                return -1;
            }
        }
    } else if (d.privado_tam > 0) {
        if ((uint64_t)d.privado_off + d.privado_tam > (uint64_t)(fin - c)) return -1;
        const uint8_t *priv = c + d.privado_off;
        CffDict pd;
        memset(&pd, 0, sizeof pd);
        cff_dict(priv, priv + d.privado_tam, &pd);
        f->cff.default_width = pd.default_width;
        f->cff.nominal_width = pd.nominal_width;
        if (pd.subrs_locales > 0) {
            if ((uint64_t)d.privado_off + pd.subrs_locales >= (uint64_t)(fin - c)) return -1;
            p = priv + pd.subrs_locales;
            f->cff.nsubrs =
                cff_index(&p, fin, &f->cff.subrs, &f->cff.subrs_off, &f->cff.subrs_tam);
        }
    }
    if (f->upem <= 0) {
        double fm = d.has_fm ? d.fm[0] : 0.001;
        if (fm < 0) fm = -fm;
        f->upem = (isfinite(fm) && fm >= 1e-6 && fm <= 1.0) ? (int)(1.0 / fm + 0.5) : 1000;
    }
    (void)cff_charset_prepara(f, c, fin, d.charset);
    if (!d.es_cid) (void)cff_encoding_prepara(f, c, fin, d.encoding);
    return 0;
}

// CFF Standard Strings (SID 0..390). SID >= 391 sale del String INDEX.
static const char *const cff_estandar[391] = {
    ".notdef", "space", "exclam", "quotedbl", "numbersign", "dollar", "percent",
    "ampersand", "quoteright", "parenleft", "parenright", "asterisk", "plus", "comma",
    "hyphen", "period", "slash", "zero", "one", "two", "three", "four", "five", "six",
    "seven", "eight", "nine", "colon", "semicolon", "less", "equal", "greater",
    "question", "at", "A", "B", "C", "D", "E", "F", "G", "H", "I", "J", "K", "L", "M",
    "N", "O", "P", "Q", "R", "S", "T", "U", "V", "W", "X", "Y", "Z", "bracketleft",
    "backslash", "bracketright", "asciicircum", "underscore", "quoteleft", "a", "b", "c",
    "d", "e", "f", "g", "h", "i", "j", "k", "l", "m", "n", "o", "p", "q", "r", "s", "t",
    "u", "v", "w", "x", "y", "z", "braceleft", "bar", "braceright", "asciitilde",
    "exclamdown", "cent", "sterling", "fraction", "yen", "florin", "section", "currency",
    "quotesingle", "quotedblleft", "guillemotleft", "guilsinglleft", "guilsinglright",
    "fi", "fl", "endash", "dagger", "daggerdbl", "periodcentered", "paragraph", "bullet",
    "quotesinglbase", "quotedblbase", "quotedblright", "guillemotright", "ellipsis",
    "perthousand", "questiondown", "grave", "acute", "circumflex", "tilde", "macron",
    "breve", "dotaccent", "dieresis", "ring", "cedilla", "hungarumlaut", "ogonek",
    "caron", "emdash", "AE", "ordfeminine", "Lslash", "Oslash", "OE", "ordmasculine",
    "ae", "dotlessi", "lslash", "oslash", "oe", "germandbls", "onesuperior", "logicalnot",
    "mu", "trademark", "Eth", "onehalf", "plusminus", "Thorn", "onequarter", "divide",
    "brokenbar", "degree", "thorn", "threequarters", "twosuperior", "registered", "minus",
    "eth", "multiply", "threesuperior", "copyright", "Aacute", "Acircumflex", "Adieresis",
    "Agrave", "Aring", "Atilde", "Ccedilla", "Eacute", "Ecircumflex", "Edieresis",
    "Egrave", "Iacute", "Icircumflex", "Idieresis", "Igrave", "Ntilde", "Oacute",
    "Ocircumflex", "Odieresis", "Ograve", "Otilde", "Scaron", "Uacute", "Ucircumflex",
    "Udieresis", "Ugrave", "Yacute", "Ydieresis", "Zcaron", "aacute", "acircumflex",
    "adieresis", "agrave", "aring", "atilde", "ccedilla", "eacute", "ecircumflex",
    "edieresis", "egrave", "iacute", "icircumflex", "idieresis", "igrave", "ntilde",
    "oacute", "ocircumflex", "odieresis", "ograve", "otilde", "scaron", "uacute",
    "ucircumflex", "udieresis", "ugrave", "yacute", "ydieresis", "zcaron", "exclamsmall",
    "Hungarumlautsmall", "dollaroldstyle", "dollarsuperior", "ampersandsmall",
    "Acutesmall", "parenleftsuperior", "parenrightsuperior", "twodotenleader",
    "onedotenleader", "zerooldstyle", "oneoldstyle", "twooldstyle", "threeoldstyle",
    "fouroldstyle", "fiveoldstyle", "sixoldstyle", "sevenoldstyle", "eightoldstyle",
    "nineoldstyle", "commasuperior", "threequartersemdash", "periodsuperior",
    "questionsmall", "asuperior", "bsuperior", "centsuperior", "dsuperior", "esuperior",
    "isuperior", "lsuperior", "msuperior", "nsuperior", "osuperior", "rsuperior",
    "ssuperior", "tsuperior", "ff", "ffi", "ffl", "parenleftinferior",
    "parenrightinferior", "Circumflexsmall", "hyphensuperior", "Gravesmall", "Asmall",
    "Bsmall", "Csmall", "Dsmall", "Esmall", "Fsmall", "Gsmall", "Hsmall", "Ismall",
    "Jsmall", "Ksmall", "Lsmall", "Msmall", "Nsmall", "Osmall", "Psmall", "Qsmall",
    "Rsmall", "Ssmall", "Tsmall", "Usmall", "Vsmall", "Wsmall", "Xsmall", "Ysmall",
    "Zsmall", "colonmonetary", "onefitted", "rupiah", "Tildesmall", "exclamdownsmall",
    "centoldstyle", "Lslashsmall", "Scaronsmall", "Zcaronsmall", "Dieresissmall",
    "Brevesmall", "Caronsmall", "Dotaccentsmall", "Macronsmall", "figuredash",
    "hypheninferior", "Ogoneksmall", "Ringsmall", "Cedillasmall", "questiondownsmall",
    "oneeighth", "threeeighths", "fiveeighths", "seveneighths", "onethird", "twothirds",
    "zerosuperior", "foursuperior", "fivesuperior", "sixsuperior", "sevensuperior",
    "eightsuperior", "ninesuperior", "zeroinferior", "oneinferior", "twoinferior",
    "threeinferior", "fourinferior", "fiveinferior", "sixinferior", "seveninferior",
    "eightinferior", "nineinferior", "centinferior", "dollarinferior", "periodinferior",
    "commainferior", "Agravesmall", "Aacutesmall", "Acircumflexsmall", "Atildesmall",
    "Adieresissmall", "Aringsmall", "AEsmall", "Ccedillasmall", "Egravesmall",
    "Eacutesmall", "Ecircumflexsmall", "Edieresissmall", "Igravesmall", "Iacutesmall",
    "Icircumflexsmall", "Idieresissmall", "Ethsmall", "Ntildesmall", "Ogravesmall",
    "Oacutesmall", "Ocircumflexsmall", "Otildesmall", "Odieresissmall", "OEsmall",
    "Oslashsmall", "Ugravesmall", "Uacutesmall", "Ucircumflexsmall", "Udieresissmall",
    "Yacutesmall", "Thornsmall", "Ydieresissmall", "001.000", "001.001", "001.002",
    "001.003", "Black", "Bold", "Book", "Light", "Medium", "Regular", "Roman", "Semibold",
};

// Charsets predefinidos 1 (Expert) y 2 (ExpertSubset): SID por GID.
static const uint16_t cff_expert[] = {
    0,   1,   229, 230, 231, 232, 233, 234, 235, 236, 237, 238, 13,  14,  15,  99,
    239, 240, 241, 242, 243, 244, 245, 246, 247, 248, 27,  28,  249, 250, 251, 252,
    253, 254, 255, 256, 257, 258, 259, 260, 261, 262, 263, 264, 265, 266, 109, 110,
    267, 268, 269, 270, 271, 272, 273, 274, 275, 276, 277, 278, 279, 280, 281, 282,
    283, 284, 285, 286, 287, 288, 289, 290, 291, 292, 293, 294, 295, 296, 297, 298,
    299, 300, 301, 302, 303, 304, 305, 306, 307, 308, 309, 310, 311, 312, 313, 314,
    315, 316, 317, 318, 158, 155, 163, 319, 320, 321, 322, 323, 324, 325, 326, 150,
    164, 169, 327, 328, 329, 330, 331, 332, 333, 334, 335, 336, 337, 338, 339, 340,
    341, 342, 343, 344, 345, 346, 347, 348, 349, 350, 351, 352, 353, 354, 355, 356,
    357, 358, 359, 360, 361, 362, 363, 364, 365, 366, 367, 368, 369, 370, 371, 372,
    373, 374, 375, 376, 377, 378, 379, 380, 381, 382, 383, 384, 385, 386, 387, 388,
    389, 390,
};
static const uint16_t cff_expert_sub[] = {
    0,   1,   231, 232, 235, 236, 237, 238, 13,  14,  15,  99,  239, 240, 241, 242,
    243, 244, 245, 246, 247, 248, 27,  28,  249, 250, 251, 253, 254, 255, 256, 257,
    258, 259, 260, 261, 262, 263, 264, 265, 266, 109, 110, 267, 268, 269, 270, 272,
    300, 301, 302, 305, 314, 315, 158, 155, 163, 320, 321, 322, 323, 324, 325, 326,
    150, 164, 169, 327, 328, 329, 330, 331, 332, 333, 334, 335, 336, 337, 338, 339,
    340, 341, 342, 343, 344, 345, 346,
};

static int cff_sid_igual(const Fuente *f, uint16_t sid, const char *nombre) {
    if (!nombre) return 0;
    if (sid <= 390) return strcmp(cff_estandar[sid], nombre) == 0;
    uint32_t k = (uint32_t)sid - 391;
    if (k >= f->cff.nstrings || !f->cff.str_off) return 0;
    const uint8_t *fin;
    const uint8_t *s = cff_objeto(f->cff.str_datos, f->cff.str_off, f->cff.str_tam, k, &fin);
    size_t n = (size_t)(fin - s);
    return strlen(nombre) == n && memcmp(s, nombre, n) == 0;
}

static int cff_charset_prepara(Fuente *f, const uint8_t *c, const uint8_t *fin, uint32_t offset) {
    uint32_t n = f->cff.ncharstrings;
    if (n == 0 || n > 65535) return -1;
    free(f->cff.sid);
    f->cff.sid = (uint16_t *)calloc(n, sizeof *f->cff.sid);
    if (!f->cff.sid) return -1;
    if (offset == 0) {  // ISOAdobe: SID = GID en los 229 primeros
        for (uint32_t g = 0; g < n; g++) f->cff.sid[g] = g < 229 ? (uint16_t)g : 0;
        return 0;
    }
    if (offset == 1 || offset == 2) {
        const uint16_t *t = offset == 1 ? cff_expert : cff_expert_sub;
        size_t nt = offset == 1 ? sizeof cff_expert / sizeof cff_expert[0]
                                : sizeof cff_expert_sub / sizeof cff_expert_sub[0];
        for (uint32_t g = 0; g < n; g++) f->cff.sid[g] = g < nt ? t[g] : 0;
        return 0;
    }
    if ((size_t)offset >= (size_t)(fin - c)) return -1;
    const uint8_t *p = c + offset;
    int formato = *p++;
    uint32_t gid = 1;
    if (formato == 0) {
        if ((size_t)(fin - p) < (size_t)(n - 1) * 2) return -1;
        for (; gid < n; gid++, p += 2) f->cff.sid[gid] = u16(p);
        return 0;
    }
    if (formato != 1 && formato != 2) return -1;
    while (gid < n) {
        if (fin - p < (formato == 1 ? 3 : 4)) return -1;
        uint16_t primero = u16(p);
        uint32_t nleft = formato == 1 ? p[2] : u16(p + 2);
        p += formato == 1 ? 3 : 4;
        for (uint32_t i = 0; i <= nleft && gid < n; i++, gid++)
            f->cff.sid[gid] = (uint16_t)(primero + i);
    }
    return 0;
}

static int cff_gid_por_nombre(const Fuente *f, const char *nombre) {
    if (!nombre || !f->cff.sid || f->cff.es_cid) return 0;
    for (uint32_t g = 1; g < f->cff.ncharstrings; g++)
        if (cff_sid_igual(f, f->cff.sid[g], nombre)) return (int)g;
    return 0;
}

static uint16_t cff_gid_por_sid(const Fuente *f, uint16_t sid) {
    if (!f || !f->cff.sid || f->cff.es_cid || sid == 0) return 0;
    for (uint32_t g = 1; g < f->cff.ncharstrings; g++)
        if (f->cff.sid[g] == sid) return (uint16_t)g;
    return 0;
}

// Adobe TechNote #5176 Appendix B: ExpertEncoding (código 0..255 -> SID).
static const uint16_t cff_expert_enc[256] = {
    [32] = 1,    [33] = 229,  [34] = 230,  [36] = 231,  [37] = 232,  [38] = 233,
    [39] = 234,  [40] = 235,  [41] = 236,  [42] = 237,  [43] = 238,  [44] = 13,
    [45] = 14,   [46] = 15,   [47] = 99,   [48] = 239,  [49] = 240,  [50] = 241,
    [51] = 242,  [52] = 243,  [53] = 244,  [54] = 245,  [55] = 246,  [56] = 247,
    [57] = 248,  [58] = 27,   [59] = 28,   [60] = 249,  [61] = 250,  [62] = 251,
    [63] = 252,  [65] = 253,  [66] = 254,  [67] = 255,  [68] = 256,  [69] = 257,
    [73] = 258,  [76] = 259,  [77] = 260,  [78] = 261,  [79] = 262,  [82] = 263,
    [83] = 264,  [84] = 265,  [86] = 266,  [87] = 109,  [88] = 110,  [89] = 267,
    [90] = 268,  [91] = 269,  [93] = 270,  [94] = 271,  [95] = 272,  [96] = 273,
    [97] = 274,  [98] = 275,  [99] = 276,  [100] = 277, [101] = 278, [102] = 279,
    [103] = 280, [104] = 281, [105] = 282, [106] = 283, [107] = 284, [108] = 285,
    [109] = 286, [110] = 287, [111] = 288, [112] = 289, [113] = 290, [114] = 291,
    [115] = 292, [116] = 293, [117] = 294, [118] = 295, [119] = 296, [120] = 297,
    [121] = 298, [122] = 299, [123] = 300, [124] = 301, [125] = 302, [126] = 303,
    [161] = 304, [162] = 305, [163] = 306, [166] = 307, [167] = 308, [168] = 309,
    [169] = 310, [170] = 311, [172] = 312, [175] = 313, [178] = 314, [179] = 315,
    [182] = 316, [183] = 317, [184] = 318, [188] = 158, [189] = 155, [190] = 163,
    [191] = 319, [192] = 320, [193] = 321, [194] = 322, [195] = 323, [196] = 324,
    [197] = 325, [200] = 326, [201] = 150, [202] = 164, [203] = 169, [204] = 327,
    [205] = 328, [206] = 329, [207] = 330, [208] = 331, [209] = 332, [210] = 333,
    [211] = 334, [212] = 335, [213] = 336, [214] = 337, [215] = 338, [216] = 339,
    [217] = 340, [218] = 341, [219] = 342, [220] = 343, [221] = 344, [222] = 345,
    [223] = 346, [224] = 347, [225] = 348, [226] = 349, [227] = 350, [228] = 351,
    [229] = 352, [230] = 353, [231] = 354, [232] = 355, [233] = 356, [234] = 357,
    [235] = 358, [236] = 359, [237] = 360, [238] = 361, [239] = 362, [240] = 363,
    [241] = 364, [242] = 365, [243] = 366, [244] = 367, [245] = 368, [246] = 369,
    [247] = 370, [248] = 371, [249] = 372, [250] = 373, [251] = 374, [252] = 375,
    [253] = 376, [254] = 377, [255] = 378,
};

static const char *const t1_standard[256];

static int cff_encoding_prepara(Fuente *f, const uint8_t *c, const uint8_t *fin, uint32_t offset) {
    uint32_t n = f->cff.ncharstrings;
    if (n == 0 || !f->cff.sid || f->cff.es_cid) return -1;
    memset(f->cff.enc_gid, 0, sizeof f->cff.enc_gid);
    f->cff.tiene_enc = 0;
    if (offset == 0) {  // StandardEncoding
        for (int code = 0; code < 256; code++) {
            if (!t1_standard[code]) continue;
            int g = cff_gid_por_nombre(f, t1_standard[code]);
            if (g > 0 && (uint32_t)g < n) f->cff.enc_gid[code] = (uint16_t)g;
        }
        f->cff.tiene_enc = 1;
        return 0;
    }
    if (offset == 1) {  // ExpertEncoding
        for (int code = 0; code < 256; code++) {
            uint16_t sid = cff_expert_enc[code];
            if (sid == 0) continue;
            uint16_t g = cff_gid_por_sid(f, sid);
            if (g > 0 && (uint32_t)g < n) f->cff.enc_gid[code] = g;
        }
        f->cff.tiene_enc = 1;
        return 0;
    }
    if ((size_t)offset >= (size_t)(fin - c)) return -1;
    const uint8_t *p = c + offset;
    uint8_t formato = *p++;
    int fmt = formato & 0x7F;
    if (fmt == 0) {
        if (p >= fin) return -1;
        uint32_t ncodes = *p++;
        if ((size_t)(fin - p) < ncodes) return -1;
        for (uint32_t i = 0; i < ncodes; i++) {
            uint8_t code = p[i];
            uint32_t gid = i + 1u;
            if (gid < n && f->cff.enc_gid[code] == 0) f->cff.enc_gid[code] = (uint16_t)gid;
        }
        p += ncodes;
    } else if (fmt == 1) {
        if (p >= fin) return -1;
        uint32_t nranges = *p++;
        if ((size_t)(fin - p) < (size_t)nranges * 2u) return -1;
        uint32_t gid = 1;
        for (uint32_t r = 0; r < nranges; r++) {
            uint32_t first = p[0];
            uint32_t nleft = p[1];
            p += 2;
            for (uint32_t j = 0; j <= nleft && gid < n; j++, gid++) {
                uint32_t code = first + j;
                if (code < 256u && f->cff.enc_gid[code] == 0)
                    f->cff.enc_gid[code] = (uint16_t)gid;
            }
        }
    } else {
        return -1;
    }
    if (formato & 0x80) {  // Supplemental encoding (TechNote #5176 §12)
        if (p < fin) {
            uint32_t nsups = *p++;
            for (uint32_t s = 0; s < nsups && (size_t)(fin - p) >= 3u; s++, p += 3) {
                uint8_t code = p[0];
                uint16_t sid = u16(p + 1);
                uint16_t gid = cff_gid_por_sid(f, sid);
                if (gid > 0 && (uint32_t)gid < n) f->cff.enc_gid[code] = gid;
            }
        }
    }
    f->cff.tiene_enc = 1;
    return 0;
}

// ponytail: escaneo lineal sobre el charset (típico < pocos miles de glifos);
// si un CJK gigante lo hace cuello de botella, indexar con tabla ordenada/hash.
// Devuelve GID (0..ncharstrings-1), o -1 si no existe / fuera de rango.
static int cff_gid_por_cid(const Fuente *f, int cid) {
    if (!f || !f->cff.es_cid || cid < 0 || cid > 0xFFFF) return -1;
    if (cid == 0) return f->cff.ncharstrings > 0 ? 0 : -1;
    if (!f->cff.sid) return -1;
    uint16_t busq = (uint16_t)cid;
    for (uint32_t g = 1; g < f->cff.ncharstrings; g++)
        if (f->cff.sid[g] == busq) return (int)g;
    return -1;
}

static const CffFD *cff_fd_para_gid(const Fuente *f, int gid) {
    if (!f || !f->cff.es_cid || !f->cff.fds || f->cff.nfds == 0) return NULL;
    uint32_t fi = (f->cff.fd_select && gid >= 0 && (uint32_t)gid < f->cff.ncharstrings)
                      ? f->cff.fd_select[gid]
                      : 0u;
    return fi < f->cff.nfds ? &f->cff.fds[fi] : &f->cff.fds[0];
}

// Multiplica matrices afines vector-fila: aplica primero `a`, luego `b`.
static void mat_mul6(const double a[6], const double b[6], double out[6]) {
    out[0] = a[0] * b[0] + a[1] * b[2];
    out[1] = a[0] * b[1] + a[1] * b[3];
    out[2] = a[2] * b[0] + a[3] * b[2];
    out[3] = a[2] * b[1] + a[3] * b[3];
    out[4] = a[4] * b[0] + a[5] * b[2] + b[4];
    out[5] = a[4] * b[1] + a[5] * b[3] + b[5];
}

static void cff_gid_fm(const Fuente *f, int gid, double out[6]) {
    const CffFD *fd = cff_fd_para_gid(f, gid);
    int has_top = f->cff.has_top_fm;
    int has_fd = fd && fd->has_fm;
    // TechNote #5176 §18.3: cuando Top DICT y Font DICT traen FontMatrix, se
    // concatenan (producto FD · Top). Si Top DICT la omite, FD.FontMatrix manda sola.
    if (has_top && has_fd) {
        mat_mul6(fd->fm, f->cff.top_fm, out);
    } else if (has_top) {
        memcpy(out, f->cff.top_fm, 6 * sizeof(double));
    } else if (has_fd) {
        memcpy(out, fd->fm, 6 * sizeof(double));
    } else {
        double e = f->upem > 0 ? 1.0 / (double)f->upem : 0.001;
        out[0] = e; out[1] = 0.0; out[2] = 0.0; out[3] = e; out[4] = 0.0; out[5] = 0.0;
        return;
    }
    double det = out[0] * out[3] - out[1] * out[2];
    if (!isfinite(det) || fabs(det) < 1e-12 || fabs(out[0]) > 1.0 || fabs(out[3]) > 1.0) {
        double e = f->upem > 0 ? 1.0 / (double)f->upem : 0.001;
        out[0] = e; out[1] = 0.0; out[2] = 0.0; out[3] = e; out[4] = 0.0; out[5] = 0.0;
    }
}

static double cff_gid_escala(const Fuente *f, int gid) {
    double fm[6];
    cff_gid_fm(f, gid, fm);
    double ax = fabs(fm[0]);
    if (isfinite(ax) && ax >= 1e-6 && ax <= 1.0) return ax;
    return f->upem > 0 ? 1.0 / (double)f->upem : 0.001;
}

// ------------------------------------------------------------------ charstrings tipo 2

typedef struct {
    Fuente *f;
    const CffFD *fd;
    RutaGlifo *r;
    double pila[48];
    int n;
    double trans[32];  // TransientArray de Type 2 (put / get)
    uint32_t rng;      // estado determinista para random (12 23)
    Punto actual;
    int ancho_visto;     // el primer operando de ancho ya se procesó
    int ancho_definido;  // 1 si el charstring trajo delta sobre nominalWidthX
    int solo_ancho;      // 1 para parar en cuanto se determine el ancho
    double nominal_width;
    double ancho;
    int nhints;
    int prof;
    int terminado;     // 1 tras endchar (detiene el retorno en callsubr/callgsubr)
    long operaciones;  // bytecodes ejecutados, subrutinas incluidas
} T2;

static int t2_linea(T2 *t, double dx, double dy) {
    t->actual.x += dx;
    t->actual.y += dy;
    return t->r ? glifo_linea(t->r, t->actual) : 0;
}

static int t2_curva(T2 *t, double dx1, double dy1, double dx2, double dy2, double dx3,
                    double dy3) {
    Punto c1 = {t->actual.x + dx1, t->actual.y + dy1};
    Punto c2 = {c1.x + dx2, c1.y + dy2};
    Punto p = {c2.x + dx3, c2.y + dy3};
    if (t->r && glifo_curva(t->r, c1, c2, p) != 0) return -1;
    t->actual = p;
    return 0;
}

static int t2_mover(T2 *t) {
    if (!t->r) return 0;
    if (t->r->n > 0) {
        GlifoTipo ultimo = t->r->segmentos[t->r->n - 1].tipo;
        if (ultimo != GLIFO_MOVER && ultimo != GLIFO_CERRAR)
            if (glifo_cerrar(t->r) != 0) return -1;
    }
    return glifo_mover(t->r, t->actual);
}

static void t2_registra_ancho(T2 *t, int tiene_ancho) {
    if (t->ancho_visto) return;
    if (tiene_ancho && t->n > 0) {
        t->ancho = t->nominal_width + t->pila[0];
        t->ancho_definido = 1;
        memmove(t->pila, t->pila + 1, (size_t)(t->n - 1) * sizeof t->pila[0]);
        t->n--;
    }
    t->ancho_visto = 1;
}

// Registra y descarta el ancho si está presente: es el primer operando cuando
// sobran argumentos para el operador.
static void t2_ancho(T2 *t, int esperados) {
    if (t->ancho_visto) return;
    if (t->n > esperados) {
        t->ancho = t->nominal_width + t->pila[0];
        t->ancho_definido = 1;
        memmove(t->pila, t->pila + (t->n - esperados),
                (size_t)esperados * sizeof t->pila[0]);
        t->n = esperados;
    }
    t->ancho_visto = 1;
}

static int t1_a_int(double v);
static int t2_ejecuta(T2 *t, const uint8_t *p, const uint8_t *fin);

// Operador obsoleto seac en endchar tipo 2 (adx ady bchar achar endchar,
// TechNote #5177 §4.3): compone glifo base y acento desde StandardEncoding.
static int cff_seac(T2 *t, int bchar, int achar, double adx, double ady) {
    if (!t->f || t->prof >= 4) return t->prof >= 4 ? -1 : 0;
    if (bchar < 0 || bchar > 255 || achar < 0 || achar > 255) return 0;
    if (!t->f->cff.charstrings_off) return 0;
    const char *nb = t1_standard[bchar], *na = t1_standard[achar];
    int gb = cff_gid_por_nombre(t->f, nb);
    int ga = cff_gid_por_nombre(t->f, na);
    if (gb > 0 && (uint32_t)gb < t->f->cff.ncharstrings) {
        const uint8_t *fin_b;
        const uint8_t *pb = cff_objeto(t->f->cff.charstrings, t->f->cff.charstrings_off,
                                       t->f->cff.charstrings_tam, (uint32_t)gb, &fin_b);
        T2 tb;
        memset(&tb, 0, sizeof tb);
        tb.f = t->f;
        tb.fd = t->fd;
        tb.r = t->r;
        tb.prof = t->prof + 1;
        tb.operaciones = t->operaciones;
        int res = t2_ejecuta(&tb, pb, fin_b);
        t->operaciones = tb.operaciones;
        if (res != 0) return -1;
    }
    if (ga > 0 && (uint32_t)ga < t->f->cff.ncharstrings) {
        const uint8_t *fin_a;
        const uint8_t *pa = cff_objeto(t->f->cff.charstrings, t->f->cff.charstrings_off,
                                       t->f->cff.charstrings_tam, (uint32_t)ga, &fin_a);
        size_t desde_a = t->r->n;
        T2 ta;
        memset(&ta, 0, sizeof ta);
        ta.f = t->f;
        ta.fd = t->fd;
        ta.r = t->r;
        ta.prof = t->prof + 1;
        ta.operaciones = t->operaciones;
        int res = t2_ejecuta(&ta, pa, fin_a);
        t->operaciones = ta.operaciones;
        if (res != 0) return -1;
        for (size_t k = desde_a; k < t->r->n; k++) {
            GlifoSegmento *s = &t->r->segmentos[k];
            if (s->tipo == GLIFO_CERRAR) continue;
            s->destino.x += adx;
            s->destino.y += ady;
            if (s->tipo == GLIFO_CURVA) {
                s->c1.x += adx;
                s->c1.y += ady;
                s->c2.x += adx;
                s->c2.y += ady;
            }
        }
    }
    return 0;
}

static int t2_ejecuta(T2 *t, const uint8_t *p, const uint8_t *fin) {
    while (p < fin) {
        // Contador de operaciones, no solo profundidad: un callsubr que se
        // multiplica en cascada se corta aunque cada rama sea poco profunda.
        if (++t->operaciones > T2_OPERACIONES_MAX) return -1;
        int b = *p++;
        if (b >= 32 || b == 28) {
            double v;
            if (b == 28) {
                if (fin - p < 2) return -1;
                v = i16(p);
                p += 2;
            } else if (b <= 246) {
                v = b - 139;
            } else if (b <= 250) {
                if (p >= fin) return -1;
                v = (b - 247) * 256 + *p + 108;
                p++;
            } else if (b <= 254) {
                if (p >= fin) return -1;
                v = -(b - 251) * 256 - *p - 108;
                p++;
            } else {
                if (fin - p < 4) return -1;
                v = (double)(int32_t)u32(p) / 65536.0;
                p += 4;
            }
            if (t->n < 48) t->pila[t->n++] = v;
            continue;
        }
        switch (b) {
            case 1:   // hstem
            case 3:   // vstem
            case 18:  // hstemhm
            case 23:  // vstemhm
                t2_registra_ancho(t, t->n & 1);
                if (t->solo_ancho) return 0;
                t->nhints += t->n / 2;
                t->n = 0;
                break;
            case 19:  // hintmask
            case 20:  // cntrmask
                t2_registra_ancho(t, t->n & 1);
                if (t->solo_ancho) return 0;
                t->nhints += t->n / 2;
                t->n = 0;
                {
                    int mascara = (t->nhints + 7) / 8;
                    if (fin - p < mascara) return -1;
                    p += mascara;
                }
                break;
            case 21:  // rmoveto
                t2_ancho(t, 2);
                if (t->solo_ancho) return 0;
                if (t->n >= 2) {
                    t->actual.x += t->pila[t->n - 2];
                    t->actual.y += t->pila[t->n - 1];
                }
                t->n = 0;
                if (t2_mover(t) != 0) return -1;
                break;
            case 22:  // hmoveto
                t2_ancho(t, 1);
                if (t->solo_ancho) return 0;
                if (t->n >= 1) t->actual.x += t->pila[t->n - 1];
                t->n = 0;
                if (t2_mover(t) != 0) return -1;
                break;
            case 4:  // vmoveto
                t2_ancho(t, 1);
                if (t->solo_ancho) return 0;
                if (t->n >= 1) t->actual.y += t->pila[t->n - 1];
                t->n = 0;
                if (t2_mover(t) != 0) return -1;
                break;
            case 5:  // rlineto
                for (int k = 0; k + 1 < t->n; k += 2)
                    if (t2_linea(t, t->pila[k], t->pila[k + 1]) != 0) return -1;
                t->n = 0;
                break;
            case 6:  // hlineto
            case 7: {  // vlineto
                int horizontal = b == 6;
                for (int k = 0; k < t->n; k++) {
                    int res = horizontal ? t2_linea(t, t->pila[k], 0)
                                         : t2_linea(t, 0, t->pila[k]);
                    if (res != 0) return -1;
                    horizontal = !horizontal;
                }
                t->n = 0;
                break;
            }
            case 8:  // rrcurveto
                for (int k = 0; k + 5 < t->n; k += 6)
                    if (t2_curva(t, t->pila[k], t->pila[k + 1], t->pila[k + 2],
                                 t->pila[k + 3], t->pila[k + 4], t->pila[k + 5]) != 0)
                        return -1;
                t->n = 0;
                break;
            case 24: {  // rcurveline
                int k = 0;
                while (t->n - k >= 8) {
                    if (t2_curva(t, t->pila[k], t->pila[k + 1], t->pila[k + 2],
                                 t->pila[k + 3], t->pila[k + 4], t->pila[k + 5]) != 0)
                        return -1;
                    k += 6;
                }
                if (t->n - k >= 2)
                    if (t2_linea(t, t->pila[k], t->pila[k + 1]) != 0) return -1;
                t->n = 0;
                break;
            }
            case 25: {  // rlinecurve
                int k = 0;
                while (t->n - k > 6) {
                    if (t2_linea(t, t->pila[k], t->pila[k + 1]) != 0) return -1;
                    k += 2;
                }
                if (t->n - k >= 6)
                    if (t2_curva(t, t->pila[k], t->pila[k + 1], t->pila[k + 2],
                                 t->pila[k + 3], t->pila[k + 4], t->pila[k + 5]) != 0)
                        return -1;
                t->n = 0;
                break;
            }
            case 26: {  // vvcurveto
                int k = 0;
                double dx1 = 0;
                if (t->n & 1) dx1 = t->pila[k++];
                while (t->n - k >= 4) {
                    if (t2_curva(t, dx1, t->pila[k], t->pila[k + 1], t->pila[k + 2], 0,
                                 t->pila[k + 3]) != 0)
                        return -1;
                    dx1 = 0;
                    k += 4;
                }
                t->n = 0;
                break;
            }
            case 27: {  // hhcurveto
                int k = 0;
                double dy1 = 0;
                if (t->n & 1) dy1 = t->pila[k++];
                while (t->n - k >= 4) {
                    if (t2_curva(t, t->pila[k], dy1, t->pila[k + 1], t->pila[k + 2],
                                 t->pila[k + 3], 0) != 0)
                        return -1;
                    dy1 = 0;
                    k += 4;
                }
                t->n = 0;
                break;
            }
            case 30:  // vhcurveto
            case 31: {  // hvcurveto
                int horizontal = b == 31;
                int k = 0;
                while (t->n - k >= 4) {
                    double d1 = t->pila[k], d2 = t->pila[k + 1];
                    double d3 = t->pila[k + 2], d4 = t->pila[k + 3];
                    double extra = (t->n - k == 5) ? t->pila[k + 4] : 0;
                    int res = horizontal ? t2_curva(t, d1, 0, d2, d3, extra, d4)
                                         : t2_curva(t, 0, d1, d2, d3, d4, extra);
                    if (res != 0) return -1;
                    horizontal = !horizontal;
                    k += 4;
                }
                t->n = 0;
                break;
            }
            case 10:  // callsubr
            case 29: {  // callgsubr
                if (t->n <= 0) {
                    t->n = 0;
                    break;
                }
                int idx = (int)t->pila[--t->n];
                const uint8_t *datos, *offs, *ini, *fin_sub;
                int tam;
                uint32_t cuenta;
                if (b == 10) {
                    if (t->fd) {
                        datos = t->fd->subrs;
                        offs = t->fd->subrs_off;
                        tam = t->fd->subrs_tam;
                        cuenta = t->fd->nsubrs;
                    } else {
                        datos = t->f->cff.subrs;
                        offs = t->f->cff.subrs_off;
                        tam = t->f->cff.subrs_tam;
                        cuenta = t->f->cff.nsubrs;
                    }
                } else {
                    datos = t->f->cff.gsubrs;
                    offs = t->f->cff.gsubrs_off;
                    tam = t->f->cff.gsubrs_tam;
                    cuenta = t->f->cff.ngsubrs;
                }
                if (cuenta == 0 || !offs) break;
                int sesgo = cuenta < 1240 ? 107 : (cuenta < 33900 ? 1131 : 32768);
                idx += sesgo;
                if (idx < 0 || (uint32_t)idx >= cuenta) break;
                ini = cff_objeto(datos, offs, tam, (uint32_t)idx, &fin_sub);
                if (t->prof >= 10) return -1;
                t->prof++;
                int res = t2_ejecuta(t, ini, fin_sub);
                t->prof--;
                if (res != 0) return -1;
                if (t->terminado || (t->solo_ancho && t->ancho_visto)) return 0;
                break;
            }
            case 11:  // return
                return 0;
            case 14: {  // endchar
                t2_registra_ancho(t, t->n == 1 || t->n == 5);
                t->terminado = 1;
                if (t->solo_ancho) return 0;
                int es_seac = (t->n >= 4);
                double adx = es_seac ? t->pila[t->n - 4] : 0;
                double ady = es_seac ? t->pila[t->n - 3] : 0;
                int bchar = es_seac ? t1_a_int(t->pila[t->n - 2]) : -1;
                int achar = es_seac ? t1_a_int(t->pila[t->n - 1]) : -1;
                t->n = 0;
                if (t->r && t->r->n > 0 && t->r->segmentos[t->r->n - 1].tipo != GLIFO_CERRAR)
                    if (glifo_cerrar(t->r) != 0) return -1;
                if (es_seac && t->f && t->r) return cff_seac(t, bchar, achar, adx, ady);
                return 0;
            }
            case 12: {  // escape (TechNote #5177 §4.4–§4.5)
                if (p >= fin) return -1;
                int b2 = *p++;
                switch (b2) {
                    case 3:  // and
                        if (t->n >= 2) {
                            t->pila[t->n - 2] =
                                (t->pila[t->n - 2] != 0.0 && t->pila[t->n - 1] != 0.0) ? 1.0 : 0.0;
                            t->n--;
                        }
                        break;
                    case 4:  // or
                        if (t->n >= 2) {
                            t->pila[t->n - 2] =
                                (t->pila[t->n - 2] != 0.0 || t->pila[t->n - 1] != 0.0) ? 1.0 : 0.0;
                            t->n--;
                        }
                        break;
                    case 5:  // not
                        if (t->n >= 1)
                            t->pila[t->n - 1] = (t->pila[t->n - 1] == 0.0) ? 1.0 : 0.0;
                        break;
                    case 9:  // abs
                        if (t->n >= 1) t->pila[t->n - 1] = fabs(t->pila[t->n - 1]);
                        break;
                    case 10:  // add
                        if (t->n >= 2) {
                            t->pila[t->n - 2] += t->pila[t->n - 1];
                            t->n--;
                        }
                        break;
                    case 11:  // sub
                        if (t->n >= 2) {
                            t->pila[t->n - 2] -= t->pila[t->n - 1];
                            t->n--;
                        }
                        break;
                    case 12:  // div
                        if (t->n >= 2) {
                            double d = t->pila[t->n - 1];
                            double r = (d != 0.0 && isfinite(d)) ? t->pila[t->n - 2] / d : 0.0;
                            t->pila[t->n - 2] = isfinite(r) ? r : 0.0;
                            t->n--;
                        }
                        break;
                    case 14:  // neg
                        if (t->n >= 1) t->pila[t->n - 1] = -t->pila[t->n - 1];
                        break;
                    case 15:  // eq
                        if (t->n >= 2) {
                            t->pila[t->n - 2] =
                                (t->pila[t->n - 2] == t->pila[t->n - 1]) ? 1.0 : 0.0;
                            t->n--;
                        }
                        break;
                    case 18:  // drop
                        if (t->n >= 1) t->n--;
                        break;
                    case 20:  // put (val i put)
                        if (t->n >= 2) {
                            int idx = t1_a_int(t->pila[t->n - 1]);
                            if (idx >= 0 && idx < 32) t->trans[idx] = t->pila[t->n - 2];
                            t->n -= 2;
                        }
                        break;
                    case 21:  // get (i get)
                        if (t->n >= 1) {
                            int idx = t1_a_int(t->pila[t->n - 1]);
                            t->pila[t->n - 1] = (idx >= 0 && idx < 32) ? t->trans[idx] : 0.0;
                        }
                        break;
                    case 22:  // ifelse (s1 s2 v1 v2 ifelse -> s1 si v1 <= v2, si no s2)
                        if (t->n >= 4) {
                            double s1 = t->pila[t->n - 4];
                            double s2 = t->pila[t->n - 3];
                            double v1 = t->pila[t->n - 2];
                            double v2 = t->pila[t->n - 1];
                            t->pila[t->n - 4] = (v1 <= v2) ? s1 : s2;
                            t->n -= 3;
                        }
                        break;
                    case 23:  // random -> (0, 1]
                        if (t->n < 48) {
                            uint32_t x = t->rng ? t->rng : 0x12345678u;
                            x ^= x << 13;
                            x ^= x >> 17;
                            x ^= x << 5;
                            t->rng = x;
                            t->pila[t->n++] = (double)((x & 0xFFFFFFu) + 1u) / 16777216.0;
                        }
                        break;
                    case 24:  // mul
                        if (t->n >= 2) {
                            double r = t->pila[t->n - 2] * t->pila[t->n - 1];
                            t->pila[t->n - 2] = isfinite(r) ? r : 0.0;
                            t->n--;
                        }
                        break;
                    case 26:  // sqrt
                        if (t->n >= 1) {
                            double v = t->pila[t->n - 1];
                            t->pila[t->n - 1] = (v > 0.0 && isfinite(v)) ? sqrt(v) : 0.0;
                        }
                        break;
                    case 27:  // dup
                        if (t->n >= 1 && t->n < 48) {
                            t->pila[t->n] = t->pila[t->n - 1];
                            t->n++;
                        }
                        break;
                    case 28:  // exch
                        if (t->n >= 2) {
                            double tmp = t->pila[t->n - 1];
                            t->pila[t->n - 1] = t->pila[t->n - 2];
                            t->pila[t->n - 2] = tmp;
                        }
                        break;
                    case 29:  // index
                        if (t->n >= 1) {
                            int idx = t1_a_int(t->pila[--t->n]);
                            if (idx < 0) idx = 0;
                            if (t->n > 0 && t->n < 48) {
                                int pos = idx < t->n ? (t->n - 1 - idx) : 0;
                                t->pila[t->n] = t->pila[pos];
                                t->n++;
                            }
                        }
                        break;
                    case 30:  // roll (num_0..num_{N-1} N J roll)
                        if (t->n >= 2) {
                            int j = t1_a_int(t->pila[--t->n]);
                            int cnt = t1_a_int(t->pila[--t->n]);
                            if (cnt > 1 && cnt <= t->n && cnt <= 48) {
                                int rot = j % cnt;
                                if (rot < 0) rot += cnt;
                                if (rot > 0) {
                                    double tmp[48];
                                    int base = t->n - cnt;
                                    for (int i = 0; i < cnt; i++)
                                        tmp[(i + rot) % cnt] = t->pila[base + i];
                                    memcpy(t->pila + base, tmp, (size_t)cnt * sizeof tmp[0]);
                                }
                            }
                        }
                        break;
                    case 34:  // hflex
                        if (t->n >= 7) {
                            const double *a = t->pila + (t->n - 7);
                            if (t2_curva(t, a[0], 0, a[1], a[2], a[3], 0) != 0 ||
                                t2_curva(t, a[4], 0, a[5], -a[2], a[6], 0) != 0)
                                return -1;
                        }
                        t->n = 0;
                        break;
                    case 35:  // flex
                        if (t->n >= 13) {
                            const double *a = t->pila + (t->n - 13);
                            if (t2_curva(t, a[0], a[1], a[2], a[3], a[4], a[5]) != 0 ||
                                t2_curva(t, a[6], a[7], a[8], a[9], a[10], a[11]) != 0)
                                return -1;
                        }
                        t->n = 0;
                        break;
                    case 36:  // hflex1
                        if (t->n >= 9) {
                            const double *a = t->pila + (t->n - 9);
                            if (t2_curva(t, a[0], a[1], a[2], a[3], a[4], 0) != 0 ||
                                t2_curva(t, a[5], 0, a[6], a[7], a[8],
                                         -(a[1] + a[3] + a[7])) != 0)
                                return -1;
                        }
                        t->n = 0;
                        break;
                    case 37: {  // flex1
                        if (t->n >= 11) {
                            const double *a = t->pila + (t->n - 11);
                            double sx = a[0] + a[2] + a[4] + a[6] + a[8];
                            double sy = a[1] + a[3] + a[5] + a[7] + a[9];
                            double dx6, dy6;
                            if (fabs(sx) > fabs(sy)) {
                                dx6 = a[10];
                                dy6 = -sy;
                            } else {
                                dx6 = -sx;
                                dy6 = a[10];
                            }
                            if (t2_curva(t, a[0], a[1], a[2], a[3], a[4], a[5]) != 0 ||
                                t2_curva(t, a[6], a[7], a[8], a[9], dx6, dy6) != 0)
                                return -1;
                        }
                        t->n = 0;
                        break;
                    }
                    default:
                        t->n = 0;
                        break;
                }
                break;
            }
            default:
                t->n = 0;
                break;
        }
    }
    return 0;
}

static int cff_contorno(Fuente *f, int gid, RutaGlifo *r) {
    if (gid < 0 || (uint32_t)gid >= f->cff.ncharstrings) return 0;
    if (!f->cff.charstrings_off) return 0;
    const uint8_t *fin;
    const uint8_t *p = cff_objeto(f->cff.charstrings, f->cff.charstrings_off,
                                 f->cff.charstrings_tam, (uint32_t)gid, &fin);
    T2 t;
    memset(&t, 0, sizeof t);
    t.f = f;
    t.fd = cff_fd_para_gid(f, gid);
    t.nominal_width = t.fd ? t.fd->nominal_width : f->cff.nominal_width;
    t.rng = 0x12345678u;
    t.r = r;
    return t2_ejecuta(&t, p, fin);
}

static double cff_ancho_gid(Fuente *f, int gid) {
    if (gid < 0 || (uint32_t)gid >= f->cff.ncharstrings || !f->cff.charstrings_off) return 0;
    const CffFD *fd = cff_fd_para_gid(f, gid);
    double def_w = fd ? fd->default_width : f->cff.default_width;
    double nom_w = fd ? fd->nominal_width : f->cff.nominal_width;
    const uint8_t *fin;
    const uint8_t *p = cff_objeto(f->cff.charstrings, f->cff.charstrings_off,
                                 f->cff.charstrings_tam, (uint32_t)gid, &fin);
    T2 t;
    memset(&t, 0, sizeof t);
    t.f = f;
    t.fd = fd;
    t.nominal_width = nom_w;
    t.solo_ancho = 1;
    (void)t2_ejecuta(&t, p, fin);
    return t.ancho_definido ? t.ancho : def_w;
}

// ------------------------------------------------------------------ Type 1

static int t1_blanco(int c) {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\0';
}

static int t1_hex(int c) {
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F') || (c >= 'a' && c <= 'f');
}

static int t1_hexval(int c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return c - 'a' + 10;
}

static void t1_descifra(uint8_t *p, size_t n, uint16_t r) {
    for (size_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        p[i] = (uint8_t)(c ^ (r >> 8));
        r = (uint16_t)(((uint32_t)c + r) * 52845u + 22719u);
    }
}

static const uint8_t *t1_busca(const uint8_t *p, const uint8_t *fin, const char *s) {
    size_t n = strlen(s);
    if (n == 0 || (size_t)(fin - p) < n) return NULL;
    for (; p + n <= fin; p++)
        if (memcmp(p, s, n) == 0) return p;
    return NULL;
}

static const uint8_t *t1_salta(const uint8_t *p, const uint8_t *fin) {
    while (p < fin && t1_blanco(*p)) p++;
    return p;
}

static int t1_entero(const uint8_t **p, const uint8_t *fin, int *out) {
    *p = t1_salta(*p, fin);
    if (*p >= fin || **p < '0' || **p > '9') return -1;
    int v = 0;
    while (*p < fin && **p >= '0' && **p <= '9') {
        if (v > 100000000) return -1;
        v = v * 10 + (*(*p)++ - '0');
    }
    *out = v;
    return 0;
}

// Ensambla un PFB (segmentos 0x80 0x01/0x02) o copia el FontFile tal cual.
static uint8_t *t1_plano(const uint8_t *datos, size_t n, size_t *out_n) {
    if (n >= 2 && datos[0] == 0x80 && (datos[1] == 1 || datos[1] == 2)) {
        size_t total = 0, i = 0;
        while (i + 2 <= n && datos[i] == 0x80) {
            if (datos[i + 1] == 3) break;
            if (datos[i + 1] != 1 && datos[i + 1] != 2) return NULL;
            if (i + 6 > n) return NULL;
            uint32_t largo = (uint32_t)datos[i + 2] | ((uint32_t)datos[i + 3] << 8) |
                             ((uint32_t)datos[i + 4] << 16) | ((uint32_t)datos[i + 5] << 24);
            if (largo > n - i - 6) return NULL;
            if (total > SIZE_MAX - largo) return NULL;
            total += largo;
            i += 6 + largo;
        }
        uint8_t *plano = (uint8_t *)malloc(total + 1);
        if (!plano) return NULL;
        size_t o = 0;
        i = 0;
        while (i + 2 <= n && datos[i] == 0x80) {
            if (datos[i + 1] == 3) break;
            uint32_t largo = (uint32_t)datos[i + 2] | ((uint32_t)datos[i + 3] << 8) |
                             ((uint32_t)datos[i + 4] << 16) | ((uint32_t)datos[i + 5] << 24);
            memcpy(plano + o, datos + i + 6, largo);
            o += largo;
            i += 6 + largo;
        }
        plano[total] = 0;
        *out_n = total;
        return plano;
    }
    uint8_t *plano = (uint8_t *)malloc(n + 1);
    if (!plano) return NULL;
    memcpy(plano, datos, n);
    plano[n] = 0;
    *out_n = n;
    return plano;
}

static double t1_numero(const uint8_t *p, const uint8_t *fin, const uint8_t **sig) {
    p = t1_salta(p, fin);
    int signo = 1;
    if (p < fin && (*p == '+' || *p == '-')) {
        if (*p == '-') signo = -1;
        p++;
    }
    double v = 0, escala = 1;
    int visto = 0, punto = 0;
    while (p < fin) {
        if (*p == '.' && !punto) {
            punto = 1;
            p++;
            continue;
        }
        if (*p < '0' || *p > '9') break;
        visto = 1;
        if (!punto) v = v * 10 + (*p - '0');
        else {
            escala *= 10;
            v += (*p - '0') / escala;
        }
        p++;
    }
    if (p < fin && (*p == 'e' || *p == 'E')) {
        p++;
        int es = 1, exp = 0;
        if (p < fin && (*p == '+' || *p == '-')) {
            if (*p == '-') es = -1;
            p++;
        }
        while (p < fin && *p >= '0' && *p <= '9') {
            if (exp < 1000) exp = exp * 10 + (*p - '0');
            p++;
        }
        while (exp-- > 0) v = es > 0 ? v * 10 : v / 10;
    }
    if (sig) *sig = p;
    return visto ? signo * v : 0;
}

static void t1_fontmatrix(const uint8_t *p, const uint8_t *fin, double out[6]) {
    out[0] = 0.001; out[1] = 0.0; out[2] = 0.0; out[3] = 0.001; out[4] = 0.0; out[5] = 0.0;
    const uint8_t *m = t1_busca(p, fin, "/FontMatrix");
    if (!m) return;
    m += 11;
    m = t1_salta(m, fin);
    if (m >= fin || *m != '[') return;
    m++;
    double tmp[6];
    for (int i = 0; i < 6; i++) {
        const uint8_t *sig = m;
        double v = t1_numero(m, fin, &sig);
        if (sig == m || !isfinite(v)) return;
        tmp[i] = v;
        m = sig;
    }
    if (tmp[0] == 0.0 && tmp[1] == 0.0) return;
    memcpy(out, tmp, sizeof tmp);
}

static int t1_rd(const uint8_t **p, const uint8_t *fin) {
    *p = t1_salta(*p, fin);
    if (fin - *p >= 2 && (*p)[0] == 'R' && (*p)[1] == 'D' &&
        (fin - *p == 2 || t1_blanco((*p)[2]) || (*p)[2] == '-')) {
        *p += 2;
    } else if (fin - *p >= 2 && (*p)[0] == '-' && (*p)[1] == '|') {
        *p += 2;
    } else {
        return -1;
    }
    if (*p < fin && t1_blanco(**p)) (*p)++;  // un blanco tras RD / -|
    return 0;
}

static int t1_nombre(const uint8_t **p, const uint8_t *fin, const char **nombre, size_t *nn) {
    *p = t1_salta(*p, fin);
    if (*p >= fin || **p != '/') return -1;
    (*p)++;
    const uint8_t *ini = *p;
    while (*p < fin && !t1_blanco(**p) && **p != '/' && **p != '[' && **p != ']' &&
           **p != '{' && **p != '}')
        (*p)++;
    if (*p == ini) return -1;
    *nombre = (const char *)ini;
    *nn = (size_t)(*p - ini);
    return 0;
}

static int t1_parse_subrs(Fuente *f, uint8_t *p, const uint8_t *fin, int leniv) {
    uint8_t *s = (uint8_t *)t1_busca(p, fin, "/Subrs");
    if (!s) return 0;
    s += 6;
    int n = 0;
    const uint8_t *cs = s;
    if (t1_entero(&cs, fin, &n) != 0 || n < 0 || n > 65535) return 0;
    s = p + (cs - p);
    if (n == 0) return 0;
    f->t1.subrs = (const uint8_t **)calloc((size_t)n, sizeof *f->t1.subrs);
    f->t1.subrs_n = (size_t *)calloc((size_t)n, sizeof *f->t1.subrs_n);
    if (!f->t1.subrs || !f->t1.subrs_n) return -1;
    f->t1.nsubrs = n;
    int vistos_subrs = 0;
    for (;;) {
        s = (uint8_t *)t1_salta(s, fin);
        if (s >= fin) break;
        if (fin - s >= 3 && memcmp(s, "end", 3) == 0 && (fin - s == 3 || t1_blanco(s[3]))) break;
        if (fin - s >= 12 && memcmp(s, "/CharStrings", 12) == 0) break;
        // Truco hires/lowres (p. ej. issue18548): evita que un segundo /Subrs
        // vacío sobrescriba las subrutinas de la primera definición.
        if (vistos_subrs && fin - s >= 6 && memcmp(s, "/Subrs", 6) == 0) break;
        if (fin - s >= 3 && memcmp(s, "dup", 3) == 0 && (fin - s == 3 || t1_blanco(s[3]))) {
            s += 3;
            int idx = 0, largo = 0;
            cs = s;
            if (t1_entero(&cs, fin, &idx) != 0 || t1_entero(&cs, fin, &largo) != 0) break;
            if (t1_rd(&cs, fin) != 0) break;
            s = p + (cs - p);
            if (largo < 0 || (size_t)largo > (size_t)(fin - s)) return -1;
            if (idx >= 0 && idx < n) {
                t1_descifra(s, (size_t)largo, 4330);
                int skip = leniv;
                if (skip > largo) skip = largo;
                f->t1.subrs[idx] = s + skip;
                f->t1.subrs_n[idx] = (size_t)(largo - skip);
                vistos_subrs = 1;
            }
            s += largo;
            continue;
        }
        s++;
    }
    return 0;
}

static int t1_parse_chars(Fuente *f, uint8_t *p, const uint8_t *fin, int leniv) {
    uint8_t *s = (uint8_t *)t1_busca(p, fin, "/CharStrings");
    if (!s) return -1;
    s += 12;
    int n = 0;
    const uint8_t *cs = s;
    if (t1_entero(&cs, fin, &n) != 0 || n <= 0 || n > 65535) return -1;
    s = p + (cs - p);
    f->t1.glifos = (T1Glifo *)calloc((size_t)n + 1, sizeof *f->t1.glifos);
    if (!f->t1.glifos) return -1;
    int usados = 0, notdef = -1;
    T1Glifo *tmp = (T1Glifo *)calloc((size_t)n, sizeof *tmp);
    if (!tmp) return -1;
    for (;;) {
        const uint8_t *q = t1_salta(s, fin);
        s = (uint8_t *)q;
        if (s >= fin) break;
        if (fin - s >= 3 && memcmp(s, "end", 3) == 0 && (fin - s == 3 || t1_blanco(s[3]))) break;
        const char *nombre = NULL;
        size_t nn = 0;
        cs = s;
        if (t1_nombre(&cs, fin, &nombre, &nn) != 0) {
            s++;
            continue;
        }
        s = p + (cs - p);
        int largo = 0;
        cs = s;
        if (t1_entero(&cs, fin, &largo) != 0) {
            s++;
            continue;
        }
        if (t1_rd(&cs, fin) != 0) {
            s++;
            continue;
        }
        s = p + (cs - p);
        if (largo < 0 || (size_t)largo > (size_t)(fin - s)) {
            free(tmp);
            return -1;
        }
        t1_descifra(s, (size_t)largo, 4330);
        int skip = leniv;
        if (skip > largo) skip = largo;
        if (usados < n) {
            tmp[usados].nombre = nombre;
            tmp[usados].nombre_n = nn;
            tmp[usados].cs = s + skip;
            tmp[usados].cs_n = (size_t)(largo - skip);
            if (nn == 7 && memcmp(nombre, ".notdef", 7) == 0) notdef = usados;
            usados++;
        }
        s += largo;
    }
    // GID 0 queda para .notdef (vacío si no está); el resto empieza en GID 1.
    if (notdef >= 0) f->t1.glifos[0] = tmp[notdef];
    int g = 1;
    for (int i = 0; i < usados; i++)
        if (i != notdef && g <= n) f->t1.glifos[g++] = tmp[i];
    f->t1.nglifos = g;
    f->num_glifos = g;
    free(tmp);
    return usados > 0 ? 0 : -1;
}

static char *t1_copia_nombre(const char *s, size_t n) {
    char *c = (char *)malloc(n + 1);
    if (!c) return NULL;
    memcpy(c, s, n);
    c[n] = '\0';
    return c;
}

static int t1_es_pal(const uint8_t *inicio, const uint8_t *q, const uint8_t *fin,
                     const char *pal, size_t lp) {
    if ((size_t)(fin - q) < lp) return 0;
    if (q > inicio && !t1_blanco(q[-1]) && q[-1] != '}' && q[-1] != ']' && q[-1] != ')')
        return 0;
    if (memcmp(q, pal, lp) != 0) return 0;
    return ((size_t)(fin - q) == lp || t1_blanco(q[lp]) || q[lp] == '/' || q[lp] == '{' ||
            q[lp] == '}');
}

static void t1_parse_encoding(Fuente *f, const uint8_t *p, const uint8_t *fin) {
    const uint8_t *e = t1_busca(p, fin, "/Encoding");
    if (!e) return;
    e += 9;
    e = t1_salta(e, fin);
    if (t1_es_pal(p, e, fin, "StandardEncoding", 16)) {
        for (int i = 0; i < 256; i++) {
            if (t1_standard[i])
                f->t1.enc[i] = t1_copia_nombre(t1_standard[i], strlen(t1_standard[i]));
        }
        return;
    }
    const uint8_t *q = e;
    int tam = 0;
    if (t1_entero(&q, fin, &tam) != 0 || tam <= 0 || tam > 256) return;
    q = t1_salta(q, fin);
    if (!t1_es_pal(p, q, fin, "array", 5)) return;
    q += 5;
    while (q < fin) {
        q = t1_salta(q, fin);
        if (q >= fin) break;
        if (t1_es_pal(p, q, fin, "def", 3) || t1_es_pal(p, q, fin, "readonly", 8) ||
            t1_es_pal(p, q, fin, "currentdict", 11))
            break;
        if (t1_es_pal(p, q, fin, "dup", 3)) {
            const uint8_t *c = q + 3;
            int cod = -1;
            const char *nom = NULL;
            size_t nn = 0;
            if (t1_entero(&c, fin, &cod) == 0 && t1_nombre(&c, fin, &nom, &nn) == 0 &&
                cod >= 0 && cod < 256) {
                c = t1_salta(c, fin);
                if (t1_es_pal(p, c, fin, "put", 3)) {
                    free(f->t1.enc[cod]);
                    f->t1.enc[cod] = (nn == 7 && memcmp(nom, ".notdef", 7) == 0)
                                         ? NULL
                                         : t1_copia_nombre(nom, nn);
                    q = c + 3;
                    continue;
                }
            }
        }
        q++;
    }
}

static int t1_prepara(Fuente *f, const uint8_t *datos, size_t n) {
    size_t plano_n = 0;
    uint8_t *plano = t1_plano(datos, n, &plano_n);
    if (!plano) return -1;
    t1_fontmatrix(plano, plano + plano_n, f->t1.fm);
    double fm = f->t1.fm[0] < 0 ? -f->t1.fm[0] : f->t1.fm[0];
    f->upem = (isfinite(fm) && fm >= 1e-6 && fm <= 1.0) ? (int)(1.0 / fm + 0.5) : 1000;

    const uint8_t *fin_plano = plano + plano_n;
    const uint8_t *eexec = t1_busca(plano, fin_plano, "eexec");
    if (!eexec) {
        free(plano);
        return -1;
    }
    t1_parse_encoding(f, plano, eexec);
    eexec += 5;
    const uint8_t *h = t1_salta(eexec, fin_plano);
    size_t resto_h = (size_t)(fin_plano - h);
    int hex = resto_h >= 4 && t1_hex(h[0]) && t1_hex(h[1]) && t1_hex(h[2]) && t1_hex(h[3]);
    if (hex) {
        eexec = h;
    } else if (eexec < fin_plano && *eexec == '\r') {
        eexec++;
        if (eexec < fin_plano && *eexec == '\n') eexec++;
    } else if (eexec < fin_plano && (*eexec == '\n' || t1_blanco(*eexec))) {
        eexec++;
    }
    size_t resto = (size_t)(fin_plano - eexec);
    uint8_t *bin = NULL;
    size_t bin_n = 0;
    if (hex) {
        bin = (uint8_t *)malloc(resto / 2 + 1);
        if (!bin) {
            free(plano);
            return -1;
        }
        int hi = -1;
        for (size_t i = 0; i < resto; i++) {
            if (!t1_hex(eexec[i])) {
                if (t1_blanco(eexec[i])) continue;
                break;
            }
            int v = t1_hexval(eexec[i]);
            if (hi < 0) hi = v;
            else {
                bin[bin_n++] = (uint8_t)((hi << 4) | v);
                hi = -1;
            }
        }
    } else {
        bin = (uint8_t *)malloc(resto ? resto : 1);
        if (!bin) {
            free(plano);
            return -1;
        }
        memcpy(bin, eexec, resto);
        bin_n = resto;
    }
    free(plano);
    t1_descifra(bin, bin_n, 55665);
    if (bin_n < 4) {
        free(bin);
        return -1;
    }
    f->t1.mem = bin;
    uint8_t *priv = bin + 4;
    size_t priv_n = bin_n - 4;
    int leniv = 4;
    const uint8_t *liv = t1_busca(priv, priv + priv_n, "/lenIV");
    if (liv) {
        const uint8_t *q = liv + 6;
        int v = 0;
        if (t1_entero(&q, priv + priv_n, &v) == 0 && v >= 0 && v <= 16) leniv = v;
    }
    if (t1_parse_subrs(f, priv, priv + priv_n, leniv) != 0) return -1;
    return t1_parse_chars(f, priv, priv + priv_n, leniv);
}

// StandardEncoding: códigos 0..255 -> nombre, para seac.
static const char *const t1_standard[256] = {
    [32] = "space", [33] = "exclam", [34] = "quotedbl", [35] = "numbersign",
    [36] = "dollar", [37] = "percent", [38] = "ampersand", [39] = "quoteright",
    [40] = "parenleft", [41] = "parenright", [42] = "asterisk", [43] = "plus",
    [44] = "comma", [45] = "hyphen", [46] = "period", [47] = "slash",
    [48] = "zero", [49] = "one", [50] = "two", [51] = "three", [52] = "four",
    [53] = "five", [54] = "six", [55] = "seven", [56] = "eight", [57] = "nine",
    [58] = "colon", [59] = "semicolon", [60] = "less", [61] = "equal",
    [62] = "greater", [63] = "question", [64] = "at",
    [65] = "A", [66] = "B", [67] = "C", [68] = "D", [69] = "E", [70] = "F",
    [71] = "G", [72] = "H", [73] = "I", [74] = "J", [75] = "K", [76] = "L",
    [77] = "M", [78] = "N", [79] = "O", [80] = "P", [81] = "Q", [82] = "R",
    [83] = "S", [84] = "T", [85] = "U", [86] = "V", [87] = "W", [88] = "X",
    [89] = "Y", [90] = "Z", [91] = "bracketleft", [92] = "backslash",
    [93] = "bracketright", [94] = "asciicircum", [95] = "underscore", [96] = "quoteleft",
    [97] = "a", [98] = "b", [99] = "c", [100] = "d", [101] = "e", [102] = "f",
    [103] = "g", [104] = "h", [105] = "i", [106] = "j", [107] = "k", [108] = "l",
    [109] = "m", [110] = "n", [111] = "o", [112] = "p", [113] = "q", [114] = "r",
    [115] = "s", [116] = "t", [117] = "u", [118] = "v", [119] = "w", [120] = "x",
    [121] = "y", [122] = "z", [123] = "braceleft", [124] = "bar", [125] = "braceright",
    [126] = "asciitilde",
    [161] = "exclamdown", [162] = "cent", [163] = "sterling", [164] = "fraction",
    [165] = "yen", [166] = "florin", [167] = "section", [168] = "currency",
    [169] = "quotesingle", [170] = "quotedblleft", [171] = "guillemotleft",
    [172] = "guilsinglleft", [173] = "guilsinglright", [174] = "fi", [175] = "fl",
    [177] = "endash", [178] = "dagger", [179] = "daggerdbl", [180] = "periodcentered",
    [182] = "paragraph", [183] = "bullet", [184] = "quotesinglbase",
    [185] = "quotedblbase", [186] = "quotedblright", [187] = "guillemotright",
    [188] = "ellipsis", [189] = "perthousand", [191] = "questiondown",
    [193] = "grave", [194] = "acute", [195] = "circumflex", [196] = "tilde",
    [197] = "macron", [198] = "breve", [199] = "dotaccent", [200] = "dieresis",
    [202] = "ring", [203] = "cedilla", [205] = "hungarumlaut", [206] = "ogonek",
    [207] = "caron", [208] = "emdash", [225] = "AE", [227] = "ordfeminine",
    [232] = "Lslash", [233] = "Oslash", [234] = "OE", [235] = "ordmasculine",
    [241] = "ae", [245] = "dotlessi", [248] = "lslash", [249] = "oslash",
    [250] = "oe", [251] = "germandbls",
};

typedef struct {
    Fuente *f;
    RutaGlifo *r;
    double pila[48];
    int n;
    double ps[8];
    int nps;
    Punto actual, inicio;
    int abierto;
    int prof;
    long operaciones;
    Punto flex[8];
    int nflex;
    int en_flex;
    double ancho;
    int ancho_definido;
    int solo_ancho;
    int terminado;
} T1E;

static int t1_gid_nombre(const Fuente *f, const char *nombre, size_t nn) {
    if (!nombre) return -1;
    if (nn == 0) nn = strlen(nombre);
    for (int g = 0; g < f->t1.nglifos; g++)
        if (f->t1.glifos[g].nombre_n == nn && memcmp(f->t1.glifos[g].nombre, nombre, nn) == 0)
            return g;
    return -1;
}

static int t1_linea(T1E *t, double dx, double dy) {
    t->actual.x += dx;
    t->actual.y += dy;
    return t->r ? glifo_linea(t->r, t->actual) : 0;
}

static int t1_curva(T1E *t, double dx1, double dy1, double dx2, double dy2, double dx3,
                    double dy3) {
    Punto c1 = {t->actual.x + dx1, t->actual.y + dy1};
    Punto c2 = {c1.x + dx2, c1.y + dy2};
    Punto p = {c2.x + dx3, c2.y + dy3};
    if (t->r && glifo_curva(t->r, c1, c2, p) != 0) return -1;
    t->actual = p;
    return 0;
}

static int t1_mover(T1E *t) {
    if (!t->r) return 0;
    if (t->abierto) {
        if (glifo_cerrar(t->r) != 0) return -1;
        t->abierto = 0;
    }
    t->inicio = t->actual;
    t->abierto = 1;
    return glifo_mover(t->r, t->actual);
}

static int t1_cerrar(T1E *t) {
    if (!t->r || !t->abierto) return 0;
    t->abierto = 0;
    // En Type 1 (TechNote #5015 §6.1), closepath NO mueve el punto actual.
    return glifo_cerrar(t->r);
}

static int t1_ejecuta(T1E *t, const uint8_t *p, const uint8_t *fin);

static int t1_seac(T1E *t, int bchar, int achar, double sbx, double asb, double adx, double ady) {
    if (!t->r || t->prof >= 4) return t->prof >= 4 ? -1 : 0;
    if (bchar < 0 || bchar > 255 || achar < 0 || achar > 255) return 0;
    const char *nb = t1_standard[bchar], *na = t1_standard[achar];
    int gb = t1_gid_nombre(t->f, nb, 0), ga = t1_gid_nombre(t->f, na, 0);
    if (gb < 0 || ga < 0) return 0;
    T1E tb;
    memset(&tb, 0, sizeof tb);
    tb.f = t->f;
    tb.r = t->r;
    tb.prof = t->prof + 1;
    tb.operaciones = t->operaciones;
    int res = t1_ejecuta(&tb, t->f->t1.glifos[gb].cs,
                         t->f->t1.glifos[gb].cs + t->f->t1.glifos[gb].cs_n);
    t->operaciones = tb.operaciones;
    if (res != 0) return -1;
    size_t desde_a = t->r->n;
    T1E ta;
    memset(&ta, 0, sizeof ta);
    ta.f = t->f;
    ta.r = t->r;
    ta.prof = t->prof + 1;
    ta.operaciones = t->operaciones;
    res = t1_ejecuta(&ta, t->f->t1.glifos[ga].cs,
                     t->f->t1.glifos[ga].cs + t->f->t1.glifos[ga].cs_n);
    t->operaciones = ta.operaciones;
    if (res != 0) return -1;
    double sx = sbx + adx - asb, sy = ady;
    for (size_t k = desde_a; k < t->r->n; k++) {
        GlifoSegmento *s = &t->r->segmentos[k];
        if (s->tipo == GLIFO_CERRAR) continue;
        s->destino.x += sx;
        s->destino.y += sy;
        if (s->tipo == GLIFO_CURVA) {
            s->c1.x += sx;
            s->c1.y += sy;
            s->c2.x += sx;
            s->c2.y += sy;
        }
    }
    return 0;
}

static int t1_flex_cierra(T1E *t) {
    t->en_flex = 0;
    if (t->nflex < 7) {
        t->nflex = 0;
        return 0;
    }
    // Estándar Type 1: 7 puntos [ref, c1, c2, mid, c3, c4, end] (o 8 si el
    // primero repite el punto inicial). Las dos cúbicas parten del punto actual
    // previo al begin-flex, sin saltar al punto de referencia.
    Punto *p = t->flex;
    int base = (t->nflex >= 8) ? 2 : 1;
    if (t->r) {
        if (glifo_curva(t->r, p[base], p[base + 1], p[base + 2]) != 0 ||
            glifo_curva(t->r, p[base + 3], p[base + 4], p[base + 5]) != 0) {
            t->nflex = 0;
            return -1;
        }
    }
    t->actual = p[base + 5];
    t->nflex = 0;
    return 0;
}

static int t1_a_int(double v) {
    return (isfinite(v) && v >= -1e9 && v <= 1e9) ? (int)lround(v) : -1;
}

static int t1_ejecuta(T1E *t, const uint8_t *p, const uint8_t *fin) {
    if (!p) return 0;
    while (p < fin) {
        if (++t->operaciones > T2_OPERACIONES_MAX) return -1;
        int b = *p++;
        if (b >= 32) {
            double v;
            if (b <= 246) {
                v = b - 139;
            } else if (b <= 250) {
                if (p >= fin) return -1;
                v = (b - 247) * 256 + *p + 108;
                p++;
            } else if (b <= 254) {
                if (p >= fin) return -1;
                v = -(b - 251) * 256 - *p - 108;
                p++;
            } else {
                if (fin - p < 4) return -1;
                v = (double)(int32_t)u32(p);
                p += 4;
            }
            if (t->n < 48) t->pila[t->n++] = v;
            continue;
        }
        switch (b) {
            case 1:  // hstem
            case 3:  // vstem
                t->n = 0;
                break;
            case 4:  // vmoveto
                if (t->n >= 1) t->actual.y += t->pila[t->n - 1];
                t->n = 0;
                if (!t->en_flex && t1_mover(t) != 0) return -1;
                break;
            case 5:  // rlineto
                if (t->n >= 2 && t1_linea(t, t->pila[t->n - 2], t->pila[t->n - 1]) != 0)
                    return -1;
                t->n = 0;
                break;
            case 6:  // hlineto
                if (t->n >= 1 && t1_linea(t, t->pila[t->n - 1], 0) != 0) return -1;
                t->n = 0;
                break;
            case 7:  // vlineto
                if (t->n >= 1 && t1_linea(t, 0, t->pila[t->n - 1]) != 0) return -1;
                t->n = 0;
                break;
            case 8:  // rrcurveto
                if (t->n >= 6 &&
                    t1_curva(t, t->pila[0], t->pila[1], t->pila[2], t->pila[3], t->pila[4],
                             t->pila[5]) != 0)
                    return -1;
                t->n = 0;
                break;
            case 9:  // closepath
                if (t1_cerrar(t) != 0) return -1;
                t->n = 0;
                break;
            case 10: {  // callsubr
                if (t->n <= 0) break;
                int idx = t1_a_int(t->pila[--t->n]);
                if (idx < 0 || idx >= t->f->t1.nsubrs || !t->f->t1.subrs ||
                    !t->f->t1.subrs[idx])
                    break;
                if (t->prof >= 10) return -1;
                t->prof++;
                int res = t1_ejecuta(t, t->f->t1.subrs[idx],
                                     t->f->t1.subrs[idx] + t->f->t1.subrs_n[idx]);
                t->prof--;
                if (res != 0) return -1;
                if (t->terminado || (t->solo_ancho && t->ancho_definido)) return 0;
                break;
            }
            case 11:  // return
                return 0;
            case 13:  // hsbw
                if (t->n >= 2) {
                    t->actual.x = t->pila[t->n - 2];
                    t->actual.y = 0;
                    if (!t->ancho_definido) {
                        t->ancho = t->pila[t->n - 1];
                        t->ancho_definido = 1;
                    }
                }
                t->n = 0;
                if (t->solo_ancho && t->ancho_definido) return 0;
                break;
            case 14:  // endchar
                t->terminado = 1;
                if (t1_cerrar(t) != 0) return -1;
                return 0;
            case 21:  // rmoveto
                if (t->n >= 2) {
                    t->actual.x += t->pila[t->n - 2];
                    t->actual.y += t->pila[t->n - 1];
                }
                t->n = 0;
                if (!t->en_flex && t1_mover(t) != 0) return -1;
                break;
            case 22:  // hmoveto
                if (t->n >= 1) t->actual.x += t->pila[t->n - 1];
                t->n = 0;
                if (!t->en_flex && t1_mover(t) != 0) return -1;
                break;
            case 30:  // vhcurveto
                if (t->n >= 4 &&
                    t1_curva(t, 0, t->pila[0], t->pila[1], t->pila[2], t->pila[3],
                             t->n >= 5 ? t->pila[4] : 0) != 0)
                    return -1;
                t->n = 0;
                break;
            case 31:  // hvcurveto
                if (t->n >= 4 &&
                    t1_curva(t, t->pila[0], 0, t->pila[1], t->pila[2],
                             t->n >= 5 ? t->pila[4] : 0, t->pila[3]) != 0)
                    return -1;
                t->n = 0;
                break;
            case 12: {  // escape
                if (p >= fin) return -1;
                int b2 = *p++;
                switch (b2) {
                    case 0:  // dotsection
                    case 1:  // vstem3
                    case 2:  // hstem3
                        t->n = 0;
                        break;
                    case 6:  // seac
                        if (t->n >= 5) {
                            int res = t1_seac(t, t1_a_int(t->pila[t->n - 2]),
                                              t1_a_int(t->pila[t->n - 1]), t->actual.x,
                                              t->pila[t->n - 5], t->pila[t->n - 4],
                                              t->pila[t->n - 3]);
                            t->n = 0;
                            if (res != 0) return -1;
                            return 0;
                        }
                        t->n = 0;
                        break;
                    case 7:  // sbw
                        if (t->n >= 4) {
                            t->actual.x = t->pila[t->n - 4];
                            t->actual.y = t->pila[t->n - 3];
                            if (!t->ancho_definido) {
                                t->ancho = t->pila[t->n - 2];
                                t->ancho_definido = 1;
                            }
                        }
                        t->n = 0;
                        if (t->solo_ancho && t->ancho_definido) return 0;
                        break;
                    case 12:  // div
                        if (t->n >= 2) {
                            double d = t->pila[t->n - 1];
                            double r = (d != 0.0 && isfinite(d)) ? t->pila[t->n - 2] / d : 0.0;
                            t->pila[t->n - 2] = isfinite(r) ? r : 0.0;
                            t->n--;
                        }
                        break;
                    case 16: {  // callothersubr
                        if (t->n < 2) {
                            t->n = 0;
                            break;
                        }
                        int subr = t1_a_int(t->pila[--t->n]);
                        int nargs = t1_a_int(t->pila[--t->n]);
                        if (nargs < 0) nargs = 0;
                        if (nargs > t->n) nargs = t->n;
                        double args[8];
                        int na = nargs < 8 ? nargs : 8;
                        for (int i = 0; i < na; i++) args[i] = t->pila[t->n - nargs + i];
                        t->n -= nargs;
                        if (subr == 1) {
                            t->nflex = 0;
                            t->en_flex = 1;
                        } else if (subr == 2) {
                            if (t->nflex < 8) t->flex[t->nflex++] = t->actual;
                        } else if (subr == 0) {
                            if (t1_flex_cierra(t) != 0) return -1;
                            // LIFO: empuja Y primero para que el primer pop dé X y el segundo Y.
                            if (t->nps < 8) t->ps[t->nps++] = t->actual.y;
                            if (t->nps < 8) t->ps[t->nps++] = t->actual.x;
                        } else if (subr == 3) {
                            if (t->nps < 8) t->ps[t->nps++] = 3;
                        } else {
                            for (int i = 0; i < na && t->nps < 8; i++) t->ps[t->nps++] = args[i];
                        }
                        break;
                    }
                    case 17:  // pop
                        if (t->nps > 0 && t->n < 48) t->pila[t->n++] = t->ps[--t->nps];
                        break;
                    case 33:  // setcurrentpoint
                        if (t->n >= 2) {
                            t->actual.x = t->pila[t->n - 2];
                            t->actual.y = t->pila[t->n - 1];
                        }
                        t->n = 0;
                        break;
                    default:
                        t->n = 0;
                        break;
                }
                break;
            }
            default:
                t->n = 0;
                break;
        }
    }
    return 0;
}

static int t1_contorno(Fuente *f, int gid, RutaGlifo *r) {
    if (gid < 0 || gid >= f->t1.nglifos) return 0;
    T1E t;
    memset(&t, 0, sizeof t);
    t.f = f;
    t.r = r;
    return t1_ejecuta(&t, f->t1.glifos[gid].cs, f->t1.glifos[gid].cs + f->t1.glifos[gid].cs_n);
}

static double t1_ancho_gid(Fuente *f, int gid) {
    if (gid < 0 || gid >= f->t1.nglifos) return 0;
    T1E t;
    memset(&t, 0, sizeof t);
    t.f = f;
    t.solo_ancho = 1;
    (void)t1_ejecuta(&t, f->t1.glifos[gid].cs, f->t1.glifos[gid].cs + f->t1.glifos[gid].cs_n);
    return t.ancho_definido ? t.ancho : 0;
}

// ------------------------------------------------------------------ 14 estándar

static uint8_t *mapear_fichero(const char *ruta, size_t *n) {
    int fd = open(ruta, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size <= 0 || st.st_size > 64L * 1024 * 1024) {
        close(fd);
        return NULL;
    }
    size_t tam = (size_t)st.st_size;
    void *p = mmap(NULL, tam, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (p == MAP_FAILED) return NULL;
    *n = tam;
    return (uint8_t *)p;
}

// Primera candidata de macOS según familia y estilo (0 normal, 1 negrita,
// 2 cursiva, 3 negrita cursiva). NULL si la familia no la tiene.
static const char *sustituta_mac(int familia, int estilo) {
    static const char *const arial[4] = {
        "/System/Library/Fonts/Supplemental/Arial.ttf",
        "/System/Library/Fonts/Supplemental/Arial Bold.ttf",
        "/System/Library/Fonts/Supplemental/Arial Italic.ttf",
        "/System/Library/Fonts/Supplemental/Arial Bold Italic.ttf",
    };
    static const char *const times[4] = {
        "/System/Library/Fonts/Supplemental/Times New Roman.ttf",
        "/System/Library/Fonts/Supplemental/Times New Roman Bold.ttf",
        "/System/Library/Fonts/Supplemental/Times New Roman Italic.ttf",
        "/System/Library/Fonts/Supplemental/Times New Roman Bold Italic.ttf",
    };
    static const char *const courier[4] = {
        "/System/Library/Fonts/Supplemental/Courier New.ttf",
        "/System/Library/Fonts/Supplemental/Courier New Bold.ttf",
        "/System/Library/Fonts/Supplemental/Courier New Italic.ttf",
        "/System/Library/Fonts/Supplemental/Courier New Bold Italic.ttf",
    };
    switch (familia) {
        case FAM_HELVETICA: return arial[estilo];
        case FAM_TIMES: return times[estilo];
        case FAM_COURIER: return courier[estilo];
        default: return NULL;
    }
}

// Fuentes sustitutas compartidas entre Fuente equivalentes (misma familia y
// estilo): el fichero del sistema se lee y se analiza una sola vez. Cada
// Fuente que la usa suma un uso y la última que la suelta la libera. La tabla
// es del proceso y no lleva cerrojo: un dispositivo dibuja sus páginas desde un
// solo hilo.
struct SustitutaCompartida {
    int familia;
    int estilo;
    int estilo_real;
    int usos;
    Fuente *fuente;
    uint8_t *datos;
    size_t datos_tam;
};

#define SUSTITUTAS_COMPARTIDAS 20  // 5 familias × 4 estilos

static SustitutaCompartida sustitutas[SUSTITUTAS_COMPARTIDAS];

static Fuente *fuente_ttf_estilo(const uint8_t *datos, size_t n, int cara, int estilo_buscado);

// Intenta cargar una fuente del sistema para poder dibujar los glifos. Es
// best-effort: sin ella todo sigue funcionando con cajas del ancho correcto.
static void carga_sustituta(Fuente *f) {
    for (int k = 0; k < SUSTITUTAS_COMPARTIDAS; k++) {
        SustitutaCompartida *c = &sustitutas[k];
        if (c->usos > 0 && c->familia == f->familia && c->estilo == f->estilo) {
            c->usos++;
            f->sustituta = c->fuente;
            f->estilo_sustituta = c->estilo_real;
            f->compartida = c;
            return;
        }
    }
    const char *candidatas[16];
    int k = 0;
    const char *mac = sustituta_mac(f->familia, f->estilo);
    switch (f->familia) {
        case FAM_HELVETICA:
            candidatas[k++] = "/System/Library/Fonts/Helvetica.ttc";
            if (mac) candidatas[k++] = mac;
            if ((f->estilo & 3) == 3) {
                candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationSans-BoldItalic.ttf";
                candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationSans-BoldItalic.ttf";
                candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusSans-BoldItalic.otf";
                candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSans-BoldOblique.ttf";
            } else if (f->estilo & 1) {
                candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationSans-Bold.ttf";
                candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationSans-Bold.ttf";
                candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusSans-Bold.otf";
                candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf";
            } else if (f->estilo & 2) {
                candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationSans-Italic.ttf";
                candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationSans-Italic.ttf";
                candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusSans-Italic.otf";
                candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSans-Oblique.ttf";
            }
            candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationSans-Regular.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf";
            candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusSans-Regular.otf";
            candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/freefont/FreeSans.ttf";
            break;
        case FAM_TIMES:
            candidatas[k++] = "/System/Library/Fonts/Times.ttc";
            if (mac) candidatas[k++] = mac;
            if ((f->estilo & 3) == 3) {
                candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationSerif-BoldItalic.ttf";
                candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationSerif-BoldItalic.ttf";
                candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusRoman-BoldItalic.otf";
                candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSerif-BoldItalic.ttf";
            } else if (f->estilo & 1) {
                candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationSerif-Bold.ttf";
                candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationSerif-Bold.ttf";
                candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusRoman-Bold.otf";
                candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSerif-Bold.ttf";
            } else if (f->estilo & 2) {
                candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationSerif-Italic.ttf";
                candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationSerif-Italic.ttf";
                candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusRoman-Italic.otf";
                candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSerif-Italic.ttf";
            }
            candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationSerif-Regular.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationSerif-Regular.ttf";
            candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusRoman-Regular.otf";
            candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/freefont/FreeSerif.ttf";
            break;
        case FAM_COURIER:
            candidatas[k++] = "/System/Library/Fonts/Courier.ttc";
            if (mac) candidatas[k++] = mac;
            if ((f->estilo & 3) == 3) {
                candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationMono-BoldItalic.ttf";
                candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationMono-BoldItalic.ttf";
                candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusMonoPS-BoldItalic.otf";
            } else if (f->estilo & 1) {
                candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationMono-Bold.ttf";
                candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationMono-Bold.ttf";
                candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusMonoPS-Bold.otf";
                candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf";
            } else if (f->estilo & 2) {
                candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationMono-Italic.ttf";
                candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationMono-Italic.ttf";
                candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusMonoPS-Italic.otf";
            }
            candidatas[k++] = "/usr/share/fonts/truetype/liberation2/LiberationMono-Regular.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf";
            candidatas[k++] = "/usr/share/fonts/opentype/urw-base35/NimbusMonoPS-Regular.otf";
            candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/freefont/FreeMono.ttf";
            break;
        case FAM_SYMBOL:
            candidatas[k++] = "/System/Library/Fonts/Symbol.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
            break;
        case FAM_ZAPF:
            candidatas[k++] = "/System/Library/Fonts/ZapfDingbats.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
            break;
    }
    candidatas[k] = NULL;
    for (int i = 0; candidatas[i]; i++) {
        size_t n = 0;
        uint8_t *datos = mapear_fichero(candidatas[i], &n);
        if (!datos) continue;
        Fuente *s = fuente_ttf_estilo(datos, n, -1, f->estilo);
        if (!s || (!s->cmap4 && !s->cmap12 && !s->cmap_sym)) {
            if (s) fuente_libre(s);
            munmap(datos, n);
            continue;
        }
        int est_real = ttf_estilo_cara(s, s->base);
        if (est_real < 0) est_real = 0;
        f->sustituta = s;
        f->estilo_sustituta = est_real;
        for (int h = 0; h < SUSTITUTAS_COMPARTIDAS; h++) {
            SustitutaCompartida *c = &sustitutas[h];
            if (c->usos > 0) continue;
            c->familia = f->familia;
            c->estilo = f->estilo;
            c->estilo_real = est_real;
            c->usos = 1;
            c->fuente = s;
            c->datos = datos;
            c->datos_tam = n;
            f->compartida = c;
            return;
        }
        f->datos_sustituta = datos;  // sin hueco (no debería pasar): en privado
        f->datos_sustituta_tam = n;
        return;
    }
}

// Suelta la sustituta de `f`: la compartida solo se libera cuando ya no la usa
// ninguna otra Fuente.
static void suelta_sustituta(Fuente *f) {
    if (f->compartida) {
        SustitutaCompartida *c = f->compartida;
        f->compartida = NULL;
        f->sustituta = NULL;
        if (c->usos > 0) c->usos--;
        if (c->usos == 0) {
            fuente_libre(c->fuente);
            if (c->datos && c->datos_tam) munmap(c->datos, c->datos_tam);
            c->fuente = NULL;
            c->datos = NULL;
            c->datos_tam = 0;
            c->familia = -1;
            c->estilo = -1;
        }
        return;
    }
    if (f->sustituta) fuente_libre(f->sustituta);
    f->sustituta = NULL;
    if (f->datos_sustituta && f->datos_sustituta_tam)
        munmap(f->datos_sustituta, f->datos_sustituta_tam);
    f->datos_sustituta = NULL;
    f->datos_sustituta_tam = 0;
}

Fuente *fuente_sistema_cjk(const char *ordering) {
    const char *candidatas[24];
    int k = 0;
    int es_jp = ordering && strstr(ordering, "Japan") != NULL;
    int es_kr = ordering && strstr(ordering, "Korea") != NULL;
    if (es_jp) {
        candidatas[k++] = "/System/Library/Fonts/Supplemental/Arial Unicode.ttf";
        candidatas[k++] = "/System/Library/Fonts/Hiragino Sans GB.ttc";
        candidatas[k++] = "/System/Library/Fonts/Supplemental/Songti.ttc";
        candidatas[k++] = "/System/Library/Fonts/Songti.ttc";
        candidatas[k++] = "/System/Library/Fonts/PingFang.ttc";
        candidatas[k++] = "/System/Library/Fonts/STHeiti Light.ttc";
        candidatas[k++] = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";
        candidatas[k++] = "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc";
        candidatas[k++] = "/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc";
        candidatas[k++] = "/usr/share/fonts/opentype/ipafont-gothic/ipag.ttf";
        candidatas[k++] = "/usr/share/fonts/opentype/ipafont-gothic/ipagp.ttf";
        candidatas[k++] = "/usr/share/fonts/opentype/ipafont-mincho/ipam.ttf";
        candidatas[k++] = "/usr/share/fonts/truetype/takao-gothic/TakaoGothic.ttf";
        candidatas[k++] = "/usr/share/fonts/truetype/takao-gothic/TakaoPGothic.ttf";
        candidatas[k++] = "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf";
    } else if (es_kr) {
        candidatas[k++] = "/System/Library/Fonts/AppleSDGothicNeo.ttc";
        candidatas[k++] = "/System/Library/Fonts/Supplemental/Arial Unicode.ttf";
        candidatas[k++] = "/System/Library/Fonts/Supplemental/Songti.ttc";
        candidatas[k++] = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";
        candidatas[k++] = "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc";
        candidatas[k++] = "/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc";
        candidatas[k++] = "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf";
    } else {
        candidatas[k++] = "/System/Library/Fonts/PingFang.ttc";
        candidatas[k++] = "/System/Library/Fonts/Supplemental/Songti.ttc";
        candidatas[k++] = "/System/Library/Fonts/Songti.ttc";
        candidatas[k++] = "/System/Library/Fonts/Hiragino Sans GB.ttc";
        candidatas[k++] = "/System/Library/Fonts/STHeiti Light.ttc";
        candidatas[k++] = "/System/Library/Fonts/STHeiti Medium.ttc";
        candidatas[k++] = "/System/Library/Fonts/Supplemental/Arial Unicode.ttf";
        candidatas[k++] = "/usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc";
        candidatas[k++] = "/usr/share/fonts/truetype/noto/NotoSansCJK-Regular.ttc";
        candidatas[k++] = "/usr/share/fonts/opentype/noto/NotoSerifCJK-Regular.ttc";
        candidatas[k++] = "/usr/share/fonts/truetype/droid/DroidSansFallbackFull.ttf";
    }
    candidatas[k++] = "/System/Library/Fonts/Supplemental/STIXTwoText-Regular.otf";
    candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
    candidatas[k] = NULL;
    for (int i = 0; candidatas[i]; i++) {
        size_t n = 0;
        uint8_t *datos = mapear_fichero(candidatas[i], &n);
        if (!datos) continue;
        Fuente *s = fuente_ttf(datos, n);
        if (!s || (!s->cmap4 && !s->cmap12)) {
            if (s) fuente_libre(s);
            munmap(datos, n);
            continue;
        }
        s->datos_sustituta = datos;
        s->datos_sustituta_tam = n;
        return s;
    }
    return NULL;
}

static void metricas_estandar(int familia, int *asc, int *desc, int *hueco) {
    switch (familia) {
        case FAM_TIMES: *asc = 683; *desc = -217; break;
        case FAM_COURIER: *asc = 629; *desc = -157; break;
        case FAM_SYMBOL: *asc = 673; *desc = -216; break;
        case FAM_ZAPF: *asc = 820; *desc = -143; break;
        default: *asc = 718; *desc = -207; break;  // Helvetica
    }
    *hueco = 0;
}

// Anchos AFM de Helvetica para ASCII, del 32 al 126.
static const uint16_t ancho_helvetica_ascii[95] = {
    278, 278, 355, 556, 556, 889, 667, 191,  // 32-39
    333, 333, 389, 584, 278, 333, 278, 278,  // 40-47
    556, 556, 556, 556, 556, 556, 556, 556,  // 48-55
    556, 556, 278, 278, 584, 584, 584, 556,  // 56-63
    1015, 667, 667, 722, 722, 667, 611, 778, // 64-71
    722, 278, 500, 667, 556, 833, 722, 778,  // 72-79
    667, 778, 722, 667, 611, 722, 667, 944,  // 80-87
    667, 667, 611, 278, 278, 278, 469, 556,  // 88-95
    333, 556, 556, 500, 556, 556, 278, 556,  // 96-103
    556, 222, 222, 500, 222, 833, 556, 556,  // 104-111
    556, 556, 333, 500, 278, 556, 500, 722,  // 112-119
    500, 500, 500, 334, 260, 334, 584,       // 120-126
};

// Anchos AFM de Times-Roman para ASCII, del 32 al 126.
static const uint16_t ancho_times_ascii[95] = {
    250, 333, 408, 500, 500, 833, 778, 180,  // 32-39
    333, 333, 500, 564, 250, 333, 250, 278,  // 40-47
    500, 500, 500, 500, 500, 500, 500, 500,  // 48-55
    500, 500, 278, 278, 564, 564, 564, 444,  // 56-63
    921, 722, 667, 667, 722, 611, 556, 722,  // 64-71
    722, 333, 389, 722, 611, 889, 722, 722,  // 72-79
    556, 722, 667, 556, 611, 722, 722, 944,  // 80-87
    722, 722, 611, 333, 278, 333, 469, 500,  // 88-95
    333, 444, 500, 444, 500, 444, 333, 500,  // 96-103
    500, 278, 278, 500, 278, 778, 500, 500,  // 104-111
    500, 500, 333, 389, 278, 500, 500, 722,  // 112-119
    500, 500, 444, 480, 200, 480, 541,       // 120-126
};

// Letra sin acento de una vocal o consonante con signo diacrítico de Latin-1,
// para no repetir anchos: los glifos acentuados del AFM miden como su base.
static int letra_base(int u) {
    if (u >= 0xC0 && u <= 0xC5) return 'A';
    if (u == 0xC7) return 'C';
    if (u >= 0xC8 && u <= 0xCB) return 'E';
    if (u >= 0xCC && u <= 0xCF) return 'I';
    if (u == 0xD1) return 'N';
    if (u >= 0xD2 && u <= 0xD6) return 'O';
    if (u >= 0xD9 && u <= 0xDC) return 'U';
    if (u == 0xDD) return 'Y';
    if (u >= 0xE0 && u <= 0xE5) return 'a';
    if (u == 0xE7) return 'c';
    if (u >= 0xE8 && u <= 0xEB) return 'e';
    if (u >= 0xEC && u <= 0xEF) return 'i';
    if (u == 0xF1) return 'n';
    if (u >= 0xF2 && u <= 0xF6) return 'o';
    if (u >= 0xF9 && u <= 0xFC) return 'u';
    if (u == 0xFD || u == 0xFF) return 'y';
    return -1;
}

static int ancho_helvetica(int u) {
    if (u >= 32 && u <= 126) return ancho_helvetica_ascii[u - 32];
    switch (u) {
        case 0x80: return 556;   // euro
        case 0x82: return 222;   // comilla baja simple
        case 0x83: return 556;   // florín
        case 0x84: return 333;   // comilla baja doble
        case 0x85: return 1000;  // puntos suspensivos
        case 0x86: return 556;   // daga
        case 0x87: return 556;   // doble daga
        case 0x88: return 333;   // circunflejo
        case 0x89: return 1000;  // por mil
        case 0x8A: return 667;   // Š
        case 0x8B: return 333;   // guillemet izquierdo simple
        case 0x8C: return 1000;  // Œ
        case 0x8E: return 611;   // Ž
        case 0x91: return 222;   // comilla izquierda
        case 0x92: return 222;   // comilla derecha
        case 0x93: return 333;   // comilla doble izquierda
        case 0x94: return 333;   // comilla doble derecha
        case 0x95: return 350;   // viñeta
        case 0x96: return 556;   // semirraya
        case 0x97: return 1000;  // raya
        case 0x98: return 333;   // tilde
        case 0x99: return 1000;  // marca registrada
        case 0x9A: return 500;   // š
        case 0x9B: return 333;   // guillemet derecho simple
        case 0x9C: return 944;   // œ
        case 0x9E: return 500;   // ž
        case 0x9F: return 667;   // Ÿ
        case 0xA0: return 278;   // espacio duro
        case 0xA1: return 333;   // exclamación invertida
        case 0xA2: return 556;   // centavo
        case 0xA3: return 556;   // libra
        case 0xA4: return 556;   // moneda
        case 0xA5: return 556;   // yen
        case 0xA6: return 260;   // barra partida
        case 0xA7: return 556;   // sección
        case 0xA8: return 333;   // diéresis
        case 0xA9: return 737;   // copyright
        case 0xAA: return 370;   // ordinal femenino
        case 0xAB: return 556;   // guillemet izquierdo
        case 0xAC: return 584;   // negación
        case 0xAD: return 333;   // guion
        case 0xAE: return 737;   // registrado
        case 0xAF: return 333;   // macrón
        case 0xB0: return 400;   // grado
        case 0xB1: return 584;   // más-menos
        case 0xB2: return 333;   // superíndice 2
        case 0xB3: return 333;   // superíndice 3
        case 0xB4: return 333;   // acento agudo
        case 0xB5: return 556;   // micro
        case 0xB6: return 537;   // párrafo
        case 0xB7: return 278;   // punto medio
        case 0xB8: return 333;   // cedilla
        case 0xB9: return 333;   // superíndice 1
        case 0xBA: return 365;   // ordinal masculino
        case 0xBB: return 556;   // guillemet derecho
        case 0xBC: return 834;   // un cuarto
        case 0xBD: return 834;   // un medio
        case 0xBE: return 834;   // tres cuartos
        case 0xBF: return 611;   // interrogación invertida
        case 0xD0: return 722;   // Ð
        case 0xD7: return 584;   // multiplicación
        case 0xD8: return 778;   // Ø
        case 0xDE: return 667;   // Þ
        case 0xDF: return 611;   // ß
        case 0xC6: return 1000;  // Æ
        case 0xE6: return 889;   // æ
        case 0xF0: return 556;   // ð
        case 0xF7: return 584;   // división
        case 0xF8: return 611;   // ø
        case 0xFE: return 556;   // þ
        case 0xFB01: return 500; // fi
        case 0xFB02: return 500; // fl
        default: break;
    }
    int base = letra_base(u);
    if (base >= 0 && base != u) return ancho_helvetica(base);
    return -1;
}

static int ancho_times(int u) {
    if (u >= 32 && u <= 126) return ancho_times_ascii[u - 32];
    switch (u) {
        case 0x80: return 500;
        case 0x82: return 333;
        case 0x83: return 500;
        case 0x84: return 444;
        case 0x85: return 1000;
        case 0x86: return 500;
        case 0x87: return 500;
        case 0x88: return 333;
        case 0x89: return 1000;
        case 0x8A: return 556;
        case 0x8B: return 333;
        case 0x8C: return 889;
        case 0x8E: return 611;
        case 0x91: return 333;
        case 0x92: return 333;
        case 0x93: return 444;
        case 0x94: return 444;
        case 0x95: return 350;
        case 0x96: return 500;
        case 0x97: return 1000;
        case 0x98: return 333;
        case 0x99: return 980;
        case 0x9A: return 389;
        case 0x9B: return 333;
        case 0x9C: return 722;
        case 0x9E: return 444;
        case 0x9F: return 722;
        case 0xA0: return 250;
        case 0xA1: return 333;
        case 0xA2: return 500;
        case 0xA3: return 500;
        case 0xA4: return 500;
        case 0xA5: return 500;
        case 0xA6: return 200;
        case 0xA7: return 500;
        case 0xA8: return 333;
        case 0xA9: return 760;
        case 0xAA: return 276;
        case 0xAB: return 500;
        case 0xAC: return 564;
        case 0xAD: return 333;
        case 0xAE: return 760;
        case 0xAF: return 333;
        case 0xB0: return 400;
        case 0xB1: return 564;
        case 0xB2: return 300;
        case 0xB3: return 300;
        case 0xB4: return 333;
        case 0xB5: return 500;
        case 0xB6: return 453;
        case 0xB7: return 250;
        case 0xB8: return 333;
        case 0xB9: return 300;
        case 0xBA: return 310;
        case 0xBB: return 500;
        case 0xBC: return 750;
        case 0xBD: return 750;
        case 0xBE: return 750;
        case 0xBF: return 444;
        case 0xD0: return 722;
        case 0xD7: return 564;
        case 0xD8: return 722;
        case 0xDE: return 556;
        case 0xDF: return 500;
        case 0xC6: return 889;
        case 0xE6: return 667;
        case 0xF0: return 500;
        case 0xF7: return 564;
        case 0xF8: return 500;
        case 0xFE: return 500;
        case 0xFB01: return 556; // fi
        case 0xFB02: return 556; // fl
        default: break;
    }
    int base = letra_base(u);
    if (base >= 0 && base != u) return ancho_times(base);
    return -1;
}

// Symbol y ZapfDingbats solo tienen anchos aproximados: los códigos habituales
// (espacio, dígitos) son los del AFM y el resto va a un valor medio.
static int ancho_symbol(int u) {
    if (u == ' ') return 250;
    if (u >= '0' && u <= '9') return 500;
    return 600;
}

static int ancho_zapf(int u) {
    if (u == ' ') return 278;
    return 800;
}

static int ancho_estandar(int familia, int u) {
    switch (familia) {
        case FAM_COURIER: return u >= 32 ? 600 : -1;
        case FAM_TIMES: return ancho_times(u);
        case FAM_SYMBOL: return ancho_symbol(u);
        case FAM_ZAPF: return ancho_zapf(u);
        default: return ancho_helvetica(u);
    }
}

// ------------------------------------------------------------------ codificaciones

static const uint16_t tabla_winansi[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0020, 0x0021, 0x0022, 0x0023, 0x0024, 0x0025, 0x0026, 0x0027,
    0x0028, 0x0029, 0x002A, 0x002B, 0x002C, 0x002D, 0x002E, 0x002F,
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
    0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F,
    0x0040, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,
    0x0048, 0x0049, 0x004A, 0x004B, 0x004C, 0x004D, 0x004E, 0x004F,
    0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,
    0x0058, 0x0059, 0x005A, 0x005B, 0x005C, 0x005D, 0x005E, 0x005F,
    0x0060, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
    0x0068, 0x0069, 0x006A, 0x006B, 0x006C, 0x006D, 0x006E, 0x006F,
    0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,
    0x0078, 0x0079, 0x007A, 0x007B, 0x007C, 0x007D, 0x007E, 0x0000,
    0x20AC, 0x0000, 0x201A, 0x0192, 0x201E, 0x2026, 0x2020, 0x2021,
    0x02C6, 0x2030, 0x0160, 0x2039, 0x0152, 0x0000, 0x017D, 0x0000,
    0x0000, 0x2018, 0x2019, 0x201C, 0x201D, 0x2022, 0x2013, 0x2014,
    0x02DC, 0x2122, 0x0161, 0x203A, 0x0153, 0x0000, 0x017E, 0x0178,
    0x0020, 0x00A1, 0x00A2, 0x00A3, 0x00A4, 0x00A5, 0x00A6, 0x00A7,
    0x00A8, 0x00A9, 0x00AA, 0x00AB, 0x00AC, 0x002D, 0x00AE, 0x00AF,
    0x00B0, 0x00B1, 0x00B2, 0x00B3, 0x00B4, 0x00B5, 0x00B6, 0x00B7,
    0x00B8, 0x00B9, 0x00BA, 0x00BB, 0x00BC, 0x00BD, 0x00BE, 0x00BF,
    0x00C0, 0x00C1, 0x00C2, 0x00C3, 0x00C4, 0x00C5, 0x00C6, 0x00C7,
    0x00C8, 0x00C9, 0x00CA, 0x00CB, 0x00CC, 0x00CD, 0x00CE, 0x00CF,
    0x00D0, 0x00D1, 0x00D2, 0x00D3, 0x00D4, 0x00D5, 0x00D6, 0x00D7,
    0x00D8, 0x00D9, 0x00DA, 0x00DB, 0x00DC, 0x00DD, 0x00DE, 0x00DF,
    0x00E0, 0x00E1, 0x00E2, 0x00E3, 0x00E4, 0x00E5, 0x00E6, 0x00E7,
    0x00E8, 0x00E9, 0x00EA, 0x00EB, 0x00EC, 0x00ED, 0x00EE, 0x00EF,
    0x00F0, 0x00F1, 0x00F2, 0x00F3, 0x00F4, 0x00F5, 0x00F6, 0x00F7,
    0x00F8, 0x00F9, 0x00FA, 0x00FB, 0x00FC, 0x00FD, 0x00FE, 0x00FF,
};

static const uint16_t tabla_macroman[256] = {
    0x0000, 0x0001, 0x0002, 0x0003, 0x0004, 0x0005, 0x0006, 0x0007,
    0x0008, 0x0009, 0x000A, 0x000B, 0x000C, 0x000D, 0x000E, 0x000F,
    0x0010, 0x0011, 0x0012, 0x0013, 0x0014, 0x0015, 0x0016, 0x0017,
    0x0018, 0x0019, 0x001A, 0x001B, 0x001C, 0x001D, 0x001E, 0x001F,
    0x0020, 0x0021, 0x0022, 0x0023, 0x0024, 0x0025, 0x0026, 0x0027,
    0x0028, 0x0029, 0x002A, 0x002B, 0x002C, 0x002D, 0x002E, 0x002F,
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
    0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F,
    0x0040, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,
    0x0048, 0x0049, 0x004A, 0x004B, 0x004C, 0x004D, 0x004E, 0x004F,
    0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,
    0x0058, 0x0059, 0x005A, 0x005B, 0x005C, 0x005D, 0x005E, 0x005F,
    0x0060, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
    0x0068, 0x0069, 0x006A, 0x006B, 0x006C, 0x006D, 0x006E, 0x006F,
    0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,
    0x0078, 0x0079, 0x007A, 0x007B, 0x007C, 0x007D, 0x007E, 0x007F,
    0x00C4, 0x00C5, 0x00C7, 0x00C9, 0x00D1, 0x00D6, 0x00DC, 0x00E1,
    0x00E0, 0x00E2, 0x00E4, 0x00E3, 0x00E5, 0x00E7, 0x00E9, 0x00E8,
    0x00EA, 0x00EB, 0x00ED, 0x00EC, 0x00EE, 0x00EF, 0x00F1, 0x00F3,
    0x00F2, 0x00F4, 0x00F6, 0x00F5, 0x00FA, 0x00F9, 0x00FB, 0x00FC,
    0x2020, 0x00B0, 0x00A2, 0x00A3, 0x00A7, 0x2022, 0x00B6, 0x00DF,
    0x00AE, 0x00A9, 0x2122, 0x00B4, 0x00A8, 0x2260, 0x00C6, 0x00D8,
    0x221E, 0x00B1, 0x2264, 0x2265, 0x00A5, 0x00B5, 0x2202, 0x2211,
    0x220F, 0x03C0, 0x222B, 0x00AA, 0x00BA, 0x03A9, 0x00E6, 0x00F8,
    0x00BF, 0x00A1, 0x00AC, 0x221A, 0x0192, 0x2248, 0x2206, 0x00AB,
    0x00BB, 0x2026, 0x0020, 0x00C0, 0x00C3, 0x00D5, 0x0152, 0x0153,
    0x2013, 0x2014, 0x201C, 0x201D, 0x2018, 0x2019, 0x00F7, 0x25CA,
    0x00FF, 0x0178, 0x2044, 0x20AC, 0x2039, 0x203A, 0xFB01, 0xFB02,
    0x2021, 0x00B7, 0x201A, 0x201E, 0x2030, 0x00C2, 0x00CA, 0x00C1,
    0x00CB, 0x00C8, 0x00CD, 0x00CE, 0x00CF, 0x00CC, 0x00D3, 0x00D4,
    0xF8FF, 0x00D2, 0x00DA, 0x00DB, 0x00D9, 0x0131, 0x02C6, 0x02DC,
    0x00AF, 0x02D8, 0x02D9, 0x02DA, 0x00B8, 0x02DD, 0x02DB, 0x02C7,
};

static const uint16_t tabla_standard[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0020, 0x0021, 0x0022, 0x0023, 0x0024, 0x0025, 0x0026, 0x2019,
    0x0028, 0x0029, 0x002A, 0x002B, 0x002C, 0x002D, 0x002E, 0x002F,
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
    0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F,
    0x0040, 0x0041, 0x0042, 0x0043, 0x0044, 0x0045, 0x0046, 0x0047,
    0x0048, 0x0049, 0x004A, 0x004B, 0x004C, 0x004D, 0x004E, 0x004F,
    0x0050, 0x0051, 0x0052, 0x0053, 0x0054, 0x0055, 0x0056, 0x0057,
    0x0058, 0x0059, 0x005A, 0x005B, 0x005C, 0x005D, 0x005E, 0x005F,
    0x2018, 0x0061, 0x0062, 0x0063, 0x0064, 0x0065, 0x0066, 0x0067,
    0x0068, 0x0069, 0x006A, 0x006B, 0x006C, 0x006D, 0x006E, 0x006F,
    0x0070, 0x0071, 0x0072, 0x0073, 0x0074, 0x0075, 0x0076, 0x0077,
    0x0078, 0x0079, 0x007A, 0x007B, 0x007C, 0x007D, 0x007E, 0x0000,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0x00A1, 0x00A2, 0x00A3, 0x2044, 0x00A5, 0x0192, 0x00A7,
    0x00A4, 0x0027, 0x201C, 0x00AB, 0x2039, 0x203A, 0xFB01, 0xFB02,
    0x0000, 0x2013, 0x2020, 0x2021, 0x00B7, 0x0000, 0x00B6, 0x2022,
    0x201A, 0x201E, 0x201D, 0x00BB, 0x2026, 0x2030, 0x0000, 0x00BF,
    0x0000, 0x0060, 0x00B4, 0x02C6, 0x02DC, 0x00AF, 0x02D8, 0x02D9,
    0x00A8, 0x0000, 0x02DA, 0x00B8, 0x0000, 0x02DD, 0x02DB, 0x02C7,
    0x2014, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x00C6, 0x0000, 0x00AA, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000, 0x0000,
    0x0000, 0x00E6, 0x0000, 0x0000, 0x0000, 0x0131, 0x0000, 0x0000,
    0x0141, 0x00D8, 0x0152, 0x00BA, 0x0000, 0x0000, 0x0000, 0x00DF,
};

static const uint16_t tabla_symbol[256] = {
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0x0020, 0x0021, 0x2200, 0x0023, 0x2203, 0x0025, 0x0026, 0x220B,
    0x0028, 0x0029, 0x2217, 0x002B, 0x002C, 0x2212, 0x002E, 0x002F,
    0x0030, 0x0031, 0x0032, 0x0033, 0x0034, 0x0035, 0x0036, 0x0037,
    0x0038, 0x0039, 0x003A, 0x003B, 0x003C, 0x003D, 0x003E, 0x003F,
    0x2245, 0x0391, 0x0392, 0x03A7, 0x0394, 0x0395, 0x03A6, 0x0393,
    0x0397, 0x0399, 0x03D1, 0x039A, 0x039B, 0x039C, 0x039D, 0x039F,
    0x03A0, 0x0398, 0x03A1, 0x03A3, 0x03A4, 0x03A5, 0x03C2, 0x03A9,
    0x039E, 0x03A8, 0x0396, 0x005B, 0x2234, 0x005D, 0x22A5, 0x005F,
    0x203E, 0x03B1, 0x03B2, 0x03C7, 0x03B4, 0x03B5, 0x03C6, 0x03B3,
    0x03B7, 0x03B9, 0x03D5, 0x03BA, 0x03BB, 0x03BC, 0x03BD, 0x03BF,
    0x03C0, 0x03B8, 0x03C1, 0x03C3, 0x03C4, 0x03C5, 0x03D6, 0x03C9,
    0x03BE, 0x03C8, 0x03B6, 0x007B, 0x007C, 0x007D, 0x223C, 0x0000,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0x20AC, 0x03D2, 0x2032, 0x2264, 0x2044, 0x221E, 0x0192, 0x2663,
    0x2666, 0x2665, 0x2660, 0x2194, 0x2190, 0x2191, 0x2192, 0x2193,
    0x00B0, 0x00B1, 0x2033, 0x2265, 0x00D7, 0x221D, 0x2202, 0x2022,
    0x00F7, 0x2260, 0x2261, 0x2248, 0x2026, 0x23D0, 0x23AF, 0x21B5,
    0x2135, 0x2111, 0x211C, 0x2118, 0x2297, 0x2295, 0x2205, 0x2229,
    0x222A, 0x2283, 0x2287, 0x2284, 0x2282, 0x2286, 0x2208, 0x2209,
    0x2220, 0x2207, 0x00AE, 0x00A9, 0x2122, 0x220F, 0x221A, 0x22C5,
    0x00AC, 0x2227, 0x2228, 0x21D4, 0x21D0, 0x21D1, 0x21D2, 0x21D3,
    0x25CA, 0x2329, 0x00AE, 0x00A9, 0x2122, 0x2211, 0x239B, 0x239C,
    0x239D, 0x23A1, 0x23A2, 0x23A3, 0x23A7, 0x23A8, 0x23A9, 0x23AA,
    0x0000, 0x232A, 0x222B, 0x2320, 0x23AE, 0x2321, 0x239E, 0x239F,
    0x23A0, 0x23A4, 0x23A5, 0x23A6, 0x23AB, 0x23AC, 0x23AD, 0x0000,
};

int codificacion_a_unicode(const char *nombre, int codigo) {
    if (!nombre || codigo < 0 || codigo > 255) return -1;
    const uint16_t *tabla = NULL;
    if (strcmp(nombre, "WinAnsiEncoding") == 0) tabla = tabla_winansi;
    else if (strcmp(nombre, "MacRomanEncoding") == 0) tabla = tabla_macroman;
    else if (strcmp(nombre, "StandardEncoding") == 0) tabla = tabla_standard;
    else if (strcmp(nombre, "SymbolEncoding") == 0) tabla = tabla_symbol;
    else return -1;
    return tabla[codigo] ? tabla[codigo] : -1;
}

static int unicode_a_macroman(int u) {
    if (u >= 0x20 && u <= 0x7E) return u;
    if (u <= 0) return -1;
    for (int c = 128; c < 256; c++)
        if (tabla_macroman[c] == (uint16_t)u) return c;
    return -1;
}

// Nombres estándar Macintosh de la tabla TrueType `post` formato 2.0 (índices 0..257).
static const char *const post_mac_std[258] = {
    ".notdef", ".null", "nonmarkingreturn", "space", "exclam", "quotedbl", "numbersign", "dollar",
    "percent", "ampersand", "quotesingle", "parenleft", "parenright", "asterisk", "plus", "comma",
    "hyphen", "period", "slash", "zero", "one", "two", "three", "four",
    "five", "six", "seven", "eight", "nine", "colon", "semicolon", "less",
    "equal", "greater", "question", "at", "A", "B", "C", "D",
    "E", "F", "G", "H", "I", "J", "K", "L",
    "M", "N", "O", "P", "Q", "R", "S", "T",
    "U", "V", "W", "X", "Y", "Z", "bracketleft", "backslash",
    "bracketright", "asciicircum", "underscore", "grave", "a", "b", "c", "d",
    "e", "f", "g", "h", "i", "j", "k", "l",
    "m", "n", "o", "p", "q", "r", "s", "t",
    "u", "v", "w", "x", "y", "z", "braceleft", "bar",
    "braceright", "asciitilde", "Adieresis", "Aring", "Ccedilla", "Eacute", "Ntilde", "Odieresis",
    "Udieresis", "aacute", "agrave", "acircumflex", "adieresis", "atilde", "aring", "ccedilla",
    "eacute", "egrave", "ecircumflex", "edieresis", "iacute", "igrave", "icircumflex", "idieresis",
    "ntilde", "oacute", "ograve", "ocircumflex", "odieresis", "otilde", "uacute", "ugrave",
    "ucircumflex", "udieresis", "dagger", "degree", "cent", "sterling", "section", "bullet",
    "paragraph", "germandbls", "registered", "copyright", "trademark", "acute", "dieresis", "notequal",
    "AE", "Oslash", "infinity", "plusminus", "lessequal", "greaterequal", "yen", "mu",
    "partialdiff", "summation", "product", "pi", "integral", "ordfeminine", "ordmasculine", "Omega",
    "ae", "oslash", "questiondown", "exclamdown", "logicalnot", "radical", "florin", "approxequal",
    "Delta", "guillemotleft", "guillemotright", "ellipsis", "nonbreakingspace", "Agrave", "Atilde", "Otilde",
    "OE", "oe", "endash", "emdash", "quotedblleft", "quotedblright", "quoteleft", "quoteright",
    "divide", "lozenge", "ydieresis", "Ydieresis", "fraction", "currency", "guilsinglleft", "guilsinglright",
    "fi", "fl", "daggerdbl", "periodcentered", "quotesinglbase", "quotedblbase", "perthousand", "Acircumflex",
    "Ecircumflex", "Aacute", "Edieresis", "Egrave", "Iacute", "Icircumflex", "Idieresis", "Igrave",
    "Oacute", "Ocircumflex", "apple", "Ograve", "Uacute", "Ucircumflex", "Ugrave", "dotlessi",
    "circumflex", "tilde", "macron", "breve", "dotaccent", "ring", "cedilla", "hungarumlaut",
    "ogonek", "caron", "Lslash", "lslash", "Scaron", "scaron", "Zcaron", "zcaron",
    "brokenbar", "Eth", "eth", "Yacute", "yacute", "Thorn", "thorn", "minus",
    "multiply", "onesuperior", "twosuperior", "threesuperior", "onehalf", "onequarter", "threequarters", "franc",
    "Gbreve", "gbreve", "Idotaccent", "Scedilla", "scedilla", "Cacute", "cacute", "Ccaron",
    "ccaron", "dcroat",
};

static int ttf_post_prepara(Fuente *f) {
    const TablaTTF *t = ttf_tabla(f, "post");
    if (!t || t->largo < 32) return -1;
    const uint8_t *p = f->datos + t->offset;
    uint32_t ver = u32(p);
    if (ver == 0x00010000u) {
        f->post.es_v1 = 1;
        f->post.ng = f->num_glifos > 0 ? (uint32_t)f->num_glifos : 0u;
        if (f->post.ng > 258u) f->post.ng = 258u;
        return 0;
    }
    if (ver != 0x00020000u || t->largo < 34) return -1;
    uint32_t ng = u16(p + 32);
    if (ng == 0 || 34u + (size_t)ng * 2u > t->largo) return -1;
    uint16_t *idx = (uint16_t *)malloc((size_t)ng * sizeof *idx);
    if (!idx) return -1;
    uint32_t max_custom = 0;
    for (uint32_t g = 0; g < ng; g++) {
        uint16_t v = u16(p + 34u + (size_t)g * 2u);
        idx[g] = v;
        if (v >= 258 && (uint32_t)(v - 257) > max_custom) max_custom = (uint32_t)(v - 257);
    }
    f->post.idx = idx;
    f->post.ng = ng;
    f->post.nombres = p + 34u + (size_t)ng * 2u;
    f->post.nombres_n = t->largo - (34u + (size_t)ng * 2u);
    if (max_custom > 0 && f->post.nombres_n > 0) {
        uint32_t *offs = (uint32_t *)malloc((size_t)max_custom * sizeof *offs);
        if (offs) {
            uint32_t cnt = 0;
            size_t pos = 0;
            while (cnt < max_custom && pos < f->post.nombres_n) {
                uint8_t len = f->post.nombres[pos];
                if (pos + 1 + len > f->post.nombres_n) break;
                offs[cnt++] = (uint32_t)pos;
                pos += 1 + len;
            }
            f->post.custom_off = offs;
            f->post.ncustom = cnt;
        }
    }
    return 0;
}

static const char *ttf_post_nombre(const Fuente *f, uint32_t gid, size_t *out_n) {
    if (f->post.es_v1) {
        if (gid >= 258u || gid >= f->post.ng) return NULL;
        const char *s = post_mac_std[gid];
        *out_n = strlen(s);
        return s;
    }
    if (!f->post.idx || gid >= f->post.ng) return NULL;
    uint16_t idx = f->post.idx[gid];
    if (idx < 258) {
        const char *s = post_mac_std[idx];
        *out_n = strlen(s);
        return s;
    }
    uint32_t k = (uint32_t)(idx - 258);
    if (k >= f->post.ncustom || !f->post.custom_off) return NULL;
    size_t pos = f->post.custom_off[k];
    uint8_t len = f->post.nombres[pos];
    *out_n = len;
    return (const char *)(f->post.nombres + pos + 1);
}

static int ttf_post_nombre_gid(const Fuente *f, const char *nombre) {
    if ((!f->post.idx && !f->post.es_v1) || !nombre) return 0;
    size_t n = strlen(nombre);
    for (uint32_t g = 1; g < f->post.ng && g < (uint32_t)f->num_glifos; g++) {
        size_t ln = 0;
        const char *gn = ttf_post_nombre(f, g, &ln);
        if (gn && ln == n && memcmp(gn, nombre, n) == 0) return (int)g;
    }
    return 0;
}

static int ttf_post_uni_gid(const Fuente *f, int u) {
    if ((!f->post.idx && !f->post.es_v1) || u <= 0) return 0;
    char buf[64];
    for (uint32_t g = 1; g < f->post.ng && g < (uint32_t)f->num_glifos; g++) {
        size_t ln = 0;
        const char *gn = ttf_post_nombre(f, g, &ln);
        if (!gn || ln == 0 || ln >= sizeof buf) continue;
        memcpy(buf, gn, ln);
        buf[ln] = '\0';
        if (nombre_glifo_a_unicode(buf) == u) return (int)g;
    }
    return 0;
}

// Subconjunto ordenado (ASCII) de la Adobe Glyph List: latinos acentuados,
// griego, símbolos matemáticos/TeX y nombres ZapfDingbats a1..a206.
typedef struct {
    const char *nombre;
    uint16_t uni;
} AglEntrada;

static const AglEntrada agl_tabla[] = {
    {"AE",0x00C6}, {"Aacute",0x00C1}, {"Abreve",0x0102}, {"Acircumflex",0x00C2}, {"Adieresis",0x00C4},
    {"Agrave",0x00C0}, {"Alpha",0x0391}, {"Amacron",0x0100}, {"Aogonek",0x0104}, {"Aring",0x00C5},
    {"Atilde",0x00C3}, {"Beta",0x0392}, {"Cacute",0x0106}, {"Ccaron",0x010C}, {"Ccedilla",0x00C7},
    {"Ccircumflex",0x0108}, {"Cdotaccent",0x010A}, {"Chi",0x03A7}, {"Dcaron",0x010E}, {"Dcroat",0x0110},
    {"Delta",0x0394}, {"Eacute",0x00C9}, {"Ebreve",0x0114}, {"Ecaron",0x011A}, {"Ecircumflex",0x00CA},
    {"Edieresis",0x00CB}, {"Edotaccent",0x0116}, {"Egrave",0x00C8}, {"Emacron",0x0112}, {"Eogonek",0x0118},
    {"Epsilon",0x0395}, {"Eta",0x0397}, {"Eth",0x00D0}, {"Euro",0x20AC}, {"Gamma",0x0393},
    {"Gbreve",0x011E}, {"Gcircumflex",0x011C}, {"Gcommaaccent",0x0122}, {"Gdotaccent",0x0120}, {"Hbar",0x0126},
    {"Hcircumflex",0x0124}, {"IJ",0x0132}, {"Iacute",0x00CD}, {"Ibreve",0x012C}, {"Icircumflex",0x00CE},
    {"Idieresis",0x00CF}, {"Idotaccent",0x0130}, {"Ifraktur",0x2111}, {"Igrave",0x00CC}, {"Imacron",0x012A},
    {"Iogonek",0x012E}, {"Iota",0x0399}, {"Itilde",0x0128}, {"Jcircumflex",0x0134}, {"Kappa",0x039A},
    {"Kcommaaccent",0x0136}, {"Lacute",0x0139}, {"Lambda",0x039B}, {"Lcaron",0x013D}, {"Lcommaaccent",0x013B},
    {"Ldot",0x013F}, {"Lslash",0x0141}, {"Mu",0x039C}, {"Nacute",0x0143}, {"Ncaron",0x0147},
    {"Ncommaaccent",0x0145}, {"Ntilde",0x00D1}, {"Nu",0x039D}, {"OE",0x0152}, {"Oacute",0x00D3},
    {"Obreve",0x014E}, {"Ocircumflex",0x00D4}, {"Odieresis",0x00D6}, {"Ograve",0x00D2}, {"Ohm",0x2126},
    {"Ohungarumlaut",0x0150}, {"Omacron",0x014C}, {"Omega",0x03A9}, {"Omicron",0x039F}, {"Oslash",0x00D8},
    {"Otilde",0x00D5}, {"Phi",0x03A6}, {"Pi",0x03A0}, {"Psi",0x03A8}, {"Racute",0x0154},
    {"Rcaron",0x0158}, {"Rcommaaccent",0x0156}, {"Rfraktur",0x211C}, {"Rho",0x03A1}, {"Sacute",0x015A},
    {"Scaron",0x0160}, {"Scedilla",0x015E}, {"Scircumflex",0x015C}, {"Scommaaccent",0x0218}, {"Sigma",0x03A3},
    {"Tau",0x03A4}, {"Tbar",0x0166}, {"Tcaron",0x0164}, {"Tcedilla",0x0162}, {"Tcommaaccent",0x021A},
    {"Theta",0x0398}, {"Thorn",0x00DE}, {"Uacute",0x00DA}, {"Ubreve",0x016C}, {"Ucircumflex",0x00DB},
    {"Udieresis",0x00DC}, {"Ugrave",0x00D9}, {"Uhungarumlaut",0x0170}, {"Umacron",0x016A}, {"Uogonek",0x0172},
    {"Upsilon",0x03A5}, {"Upsilon1",0x03D2}, {"Uring",0x016E}, {"Utilde",0x0168}, {"Wcircumflex",0x0174},
    {"Xi",0x039E}, {"Yacute",0x00DD}, {"Ycircumflex",0x0176}, {"Ydieresis",0x0178}, {"Zacute",0x0179},
    {"Zcaron",0x017D}, {"Zdotaccent",0x017B}, {"Zeta",0x0396}, {"a1",0x2701}, {"a10",0x2721},
    {"a100",0x275E}, {"a101",0x2761}, {"a102",0x2762}, {"a103",0x2763}, {"a104",0x2764},
    {"a105",0x2710}, {"a106",0x2765}, {"a107",0x2766}, {"a108",0x2767}, {"a109",0x2660},
    {"a11",0x261B}, {"a110",0x2665}, {"a111",0x2666}, {"a112",0x2663}, {"a117",0x2709},
    {"a118",0x2708}, {"a119",0x2707}, {"a12",0x261E}, {"a120",0x2460}, {"a121",0x2461},
    {"a122",0x2462}, {"a123",0x2463}, {"a124",0x2464}, {"a125",0x2465}, {"a126",0x2466},
    {"a127",0x2467}, {"a128",0x2468}, {"a129",0x2469}, {"a13",0x270C}, {"a130",0x2776},
    {"a131",0x2777}, {"a132",0x2778}, {"a133",0x2779}, {"a134",0x277A}, {"a135",0x277B},
    {"a136",0x277C}, {"a137",0x277D}, {"a138",0x277E}, {"a139",0x277F}, {"a14",0x270D},
    {"a140",0x2780}, {"a141",0x2781}, {"a142",0x2782}, {"a143",0x2783}, {"a144",0x2784},
    {"a145",0x2785}, {"a146",0x2786}, {"a147",0x2787}, {"a148",0x2788}, {"a149",0x2789},
    {"a15",0x270E}, {"a150",0x278A}, {"a151",0x278B}, {"a152",0x278C}, {"a153",0x278D},
    {"a154",0x278E}, {"a155",0x278F}, {"a156",0x2790}, {"a157",0x2791}, {"a158",0x2792},
    {"a159",0x2793}, {"a16",0x270F}, {"a160",0x2794}, {"a161",0x2192}, {"a162",0x27A3},
    {"a163",0x2194}, {"a164",0x2195}, {"a165",0x2799}, {"a166",0x279B}, {"a167",0x279C},
    {"a168",0x279D}, {"a169",0x279E}, {"a17",0x2711}, {"a170",0x279F}, {"a171",0x27A0},
    {"a172",0x27A1}, {"a173",0x27A2}, {"a174",0x27A4}, {"a175",0x27A5}, {"a176",0x27A6},
    {"a177",0x27A7}, {"a178",0x27A8}, {"a179",0x27A9}, {"a18",0x2712}, {"a180",0x27AB},
    {"a181",0x27AD}, {"a182",0x27AF}, {"a183",0x27B2}, {"a184",0x27B3}, {"a185",0x27B5},
    {"a186",0x27B8}, {"a187",0x27BA}, {"a188",0x27BB}, {"a189",0x27BC}, {"a19",0x2713},
    {"a190",0x27BD}, {"a191",0x27BE}, {"a192",0x279A}, {"a193",0x27AA}, {"a194",0x27B6},
    {"a195",0x27B9}, {"a196",0x2798}, {"a197",0x27B4}, {"a198",0x27B7}, {"a199",0x27AC},
    {"a2",0x2702}, {"a20",0x2714}, {"a200",0x27AE}, {"a201",0x27B1}, {"a202",0x2703},
    {"a203",0x2750}, {"a204",0x2752}, {"a205",0x2039}, {"a206",0x2770}, {"a21",0x2715},
    {"a22",0x2716}, {"a23",0x2717}, {"a24",0x2718}, {"a25",0x2719}, {"a26",0x271A},
    {"a27",0x271B}, {"a28",0x271C}, {"a29",0x2722}, {"a3",0x2704}, {"a30",0x2723},
    {"a31",0x2724}, {"a32",0x2725}, {"a33",0x2726}, {"a34",0x2727}, {"a35",0x2605},
    {"a36",0x2729}, {"a37",0x272A}, {"a38",0x272B}, {"a39",0x272C}, {"a4",0x260E},
    {"a40",0x272D}, {"a41",0x272E}, {"a42",0x272F}, {"a43",0x2730}, {"a44",0x2731},
    {"a45",0x2732}, {"a46",0x2733}, {"a47",0x2734}, {"a48",0x2735}, {"a49",0x2736},
    {"a5",0x2706}, {"a50",0x2737}, {"a51",0x2738}, {"a52",0x2739}, {"a53",0x273A},
    {"a54",0x273B}, {"a55",0x273C}, {"a56",0x273D}, {"a57",0x273E}, {"a58",0x273F},
    {"a59",0x2740}, {"a6",0x271D}, {"a60",0x2741}, {"a61",0x2742}, {"a62",0x2743},
    {"a63",0x2744}, {"a64",0x2745}, {"a65",0x2746}, {"a66",0x2747}, {"a67",0x2748},
    {"a68",0x2749}, {"a69",0x274A}, {"a7",0x271E}, {"a70",0x274B}, {"a71",0x25CF},
    {"a72",0x274D}, {"a73",0x25A0}, {"a74",0x274F}, {"a75",0x2751}, {"a76",0x25B2},
    {"a77",0x25BC}, {"a78",0x25C6}, {"a79",0x2756}, {"a8",0x271F}, {"a81",0x25D7},
    {"a82",0x2758}, {"a83",0x2759}, {"a84",0x275A}, {"a85",0x203A}, {"a86",0x2771},
    {"a87",0x2772}, {"a88",0x2773}, {"a89",0x0028}, {"a9",0x2720}, {"a90",0x0029},
    {"a91",0x276C}, {"a92",0x276D}, {"a93",0x276A}, {"a94",0x276B}, {"a95",0x007B},
    {"a96",0x007D}, {"a97",0x275B}, {"a98",0x275C}, {"a99",0x275D}, {"aacute",0x00E1},
    {"abreve",0x0103}, {"acircumflex",0x00E2}, {"acute",0x00B4}, {"adieresis",0x00E4}, {"ae",0x00E6},
    {"agrave",0x00E0}, {"aleph",0x2135}, {"alpha",0x03B1}, {"amacron",0x0101}, {"ampersand",0x0026},
    {"angle",0x2220}, {"angleleft",0x2329}, {"angleright",0x232A}, {"aogonek",0x0105}, {"approxequal",0x2248},
    {"aring",0x00E5}, {"arrowboth",0x2194}, {"arrowdblboth",0x21D4}, {"arrowdbldown",0x21D3}, {"arrowdblleft",0x21D0},
    {"arrowdblright",0x21D2}, {"arrowdblup",0x21D1}, {"arrowdown",0x2193}, {"arrowleft",0x2190}, {"arrowright",0x2192},
    {"arrowup",0x2191}, {"asciicircum",0x005E}, {"asciitilde",0x007E}, {"asterisk",0x002A}, {"asteriskmath",0x2217},
    {"at",0x0040}, {"atilde",0x00E3}, {"backslash",0x005C}, {"bar",0x007C}, {"beta",0x03B2},
    {"braceleft",0x007B}, {"braceright",0x007D}, {"bracketleft",0x005B}, {"bracketright",0x005D}, {"breve",0x02D8},
    {"brokenbar",0x00A6}, {"bullet",0x2022}, {"cacute",0x0107}, {"caron",0x02C7}, {"carriagereturn",0x21B5},
    {"ccaron",0x010D}, {"ccedilla",0x00E7}, {"ccircumflex",0x0109}, {"cdotaccent",0x010B}, {"cedilla",0x00B8},
    {"cent",0x00A2}, {"chi",0x03C7}, {"circlemultiply",0x2297}, {"circleplus",0x2295}, {"circumflex",0x02C6},
    {"club",0x2663}, {"colon",0x003A}, {"comma",0x002C}, {"congruent",0x2245}, {"copyright",0x00A9},
    {"currency",0x00A4}, {"dagger",0x2020}, {"daggerdbl",0x2021}, {"dcaron",0x010F}, {"dcroat",0x0111},
    {"degree",0x00B0}, {"delta",0x03B4}, {"diamond",0x2666}, {"dieresis",0x00A8}, {"divide",0x00F7},
    {"divisionslash",0x2215}, {"dollar",0x0024}, {"dotaccent",0x02D9}, {"dotlessi",0x0131}, {"dotlessj",0x0237},
    {"dotmath",0x22C5}, {"eacute",0x00E9}, {"ebreve",0x0115}, {"ecaron",0x011B}, {"ecircumflex",0x00EA},
    {"edieresis",0x00EB}, {"edotaccent",0x0117}, {"egrave",0x00E8}, {"eight",0x0038}, {"element",0x2208},
    {"ellipsis",0x2026}, {"emacron",0x0113}, {"emdash",0x2014}, {"emptyset",0x2205}, {"endash",0x2013},
    {"eogonek",0x0119}, {"epsilon",0x03B5}, {"equal",0x003D}, {"equivalence",0x2261}, {"eta",0x03B7},
    {"eth",0x00F0}, {"exclam",0x0021}, {"exclamdown",0x00A1}, {"existential",0x2203}, {"ff",0xFB00},
    {"ffi",0xFB03}, {"ffl",0xFB04}, {"fi",0xFB01}, {"figuredash",0x2012}, {"five",0x0035},
    {"fl",0xFB02}, {"florin",0x0192}, {"four",0x0034}, {"fraction",0x2044}, {"gamma",0x03B3},
    {"gbreve",0x011F}, {"gcircumflex",0x011D}, {"gcommaaccent",0x0123}, {"gdotaccent",0x0121}, {"germandbls",0x00DF},
    {"grave",0x0060}, {"greater",0x003E}, {"greaterequal",0x2265}, {"guillemotleft",0x00AB}, {"guillemotright",0x00BB},
    {"guilsinglleft",0x2039}, {"guilsinglright",0x203A}, {"hbar",0x0127}, {"hcircumflex",0x0125}, {"heart",0x2665},
    {"hungarumlaut",0x02DD}, {"hyphen",0x002D}, {"iacute",0x00ED}, {"ibreve",0x012D}, {"icircumflex",0x00EE},
    {"idieresis",0x00EF}, {"igrave",0x00EC}, {"ij",0x0133}, {"imacron",0x012B}, {"infinity",0x221E},
    {"integral",0x222B}, {"intersection",0x2229}, {"iogonek",0x012F}, {"iota",0x03B9}, {"itilde",0x0129},
    {"jcircumflex",0x0135}, {"kappa",0x03BA}, {"kcommaaccent",0x0137}, {"lacute",0x013A}, {"lambda",0x03BB},
    {"lcaron",0x013E}, {"lcommaaccent",0x013C}, {"ldot",0x0140}, {"less",0x003C}, {"lessequal",0x2264},
    {"logicaland",0x2227}, {"logicalnot",0x00AC}, {"logicalor",0x2228}, {"longs",0x017F}, {"lozenge",0x25CA},
    {"lslash",0x0142}, {"macron",0x00AF}, {"minus",0x2212}, {"minute",0x2032}, {"mu",0x00B5},
    {"multiply",0x00D7}, {"nabla",0x2207}, {"nacute",0x0144}, {"nbspace",0x00A0}, {"ncaron",0x0148},
    {"ncommaaccent",0x0146}, {"nine",0x0039}, {"notelement",0x2209}, {"notequal",0x2260}, {"notsubset",0x2284},
    {"ntilde",0x00F1}, {"nu",0x03BD}, {"numbersign",0x0023}, {"oacute",0x00F3}, {"obreve",0x014F},
    {"ocircumflex",0x00F4}, {"odieresis",0x00F6}, {"oe",0x0153}, {"ogonek",0x02DB}, {"ograve",0x00F2},
    {"ohungarumlaut",0x0151}, {"omacron",0x014D}, {"omega",0x03C9}, {"omega1",0x03D6}, {"omicron",0x03BF},
    {"one",0x0031}, {"onedotenleader",0x2024}, {"onehalf",0x00BD}, {"onequarter",0x00BC}, {"onesuperior",0x00B9},
    {"openbullet",0x25E6}, {"ordfeminine",0x00AA}, {"ordmasculine",0x00BA}, {"oslash",0x00F8}, {"otilde",0x00F5},
    {"paragraph",0x00B6}, {"parenleft",0x0028}, {"parenright",0x0029}, {"partialdiff",0x2202}, {"percent",0x0025},
    {"period",0x002E}, {"periodcentered",0x00B7}, {"perpendicular",0x22A5}, {"perthousand",0x2030}, {"phi",0x03C6},
    {"phi1",0x03D5}, {"pi",0x03C0}, {"plus",0x002B}, {"plusminus",0x00B1}, {"product",0x220F},
    {"propersubset",0x2282}, {"propersuperset",0x2283}, {"proportional",0x221D}, {"psi",0x03C8}, {"question",0x003F},
    {"questiondown",0x00BF}, {"quotedbl",0x0022}, {"quotedblbase",0x201E}, {"quotedblleft",0x201C}, {"quotedblright",0x201D},
    {"quoteleft",0x2018}, {"quoteright",0x2019}, {"quotesinglbase",0x201A}, {"quotesingle",0x0027}, {"racute",0x0155},
    {"radical",0x221A}, {"rcaron",0x0159}, {"rcommaaccent",0x0157}, {"reflexsubset",0x2286}, {"reflexsuperset",0x2287},
    {"registered",0x00AE}, {"rho",0x03C1}, {"ring",0x02DA}, {"sacute",0x015B}, {"scaron",0x0161},
    {"scedilla",0x015F}, {"scircumflex",0x015D}, {"scommaaccent",0x0219}, {"second",0x2033}, {"section",0x00A7},
    {"semicolon",0x003B}, {"seven",0x0037}, {"sigma",0x03C3}, {"sigma1",0x03C2}, {"similar",0x223C},
    {"six",0x0036}, {"slash",0x002F}, {"softhyphen",0x00AD}, {"space",0x0020}, {"spade",0x2660},
    {"sterling",0x00A3}, {"suchthat",0x220B}, {"summation",0x2211}, {"tau",0x03C4}, {"tbar",0x0167},
    {"tcaron",0x0165}, {"tcedilla",0x0163}, {"tcommaaccent",0x021B}, {"therefore",0x2234}, {"theta",0x03B8},
    {"theta1",0x03D1}, {"thorn",0x00FE}, {"three",0x0033}, {"threequarters",0x00BE}, {"threesuperior",0x00B3},
    {"tilde",0x02DC}, {"trademark",0x2122}, {"two",0x0032}, {"twodotenleader",0x2025}, {"twosuperior",0x00B2},
    {"uacute",0x00FA}, {"ubreve",0x016D}, {"ucircumflex",0x00FB}, {"udieresis",0x00FC}, {"ugrave",0x00F9},
    {"uhungarumlaut",0x0171}, {"umacron",0x016B}, {"underscore",0x005F}, {"union",0x222A}, {"universal",0x2200},
    {"uogonek",0x0173}, {"upsilon",0x03C5}, {"uring",0x016F}, {"utilde",0x0169}, {"wcircumflex",0x0175},
    {"weierstrass",0x2118}, {"xi",0x03BE}, {"yacute",0x00FD}, {"ycircumflex",0x0177}, {"ydieresis",0x00FF},
    {"yen",0x00A5}, {"zacute",0x017A}, {"zcaron",0x017E}, {"zdotaccent",0x017C}, {"zero",0x0030},
    {"zeta",0x03B6},
};

static int agl_cmp(const void *clave, const void *elem) {
    return strcmp((const char *)clave, ((const AglEntrada *)elem)->nombre);
}

static int hex_may_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

int nombre_glifo_a_unicode(const char *nombre) {
    if (!nombre || !nombre[0]) return -1;
    char buf[64];
    const char *punto = strchr(nombre, '.');
    if (punto && punto != nombre) {
        size_t len = (size_t)(punto - nombre);
        if (len >= sizeof buf) return -1;
        memcpy(buf, nombre, len);
        buf[len] = '\0';
        nombre = buf;
    }
    size_t len = strlen(nombre);
    if (len == 1 && (unsigned char)nombre[0] >= 0x21 && (unsigned char)nombre[0] <= 0x7E)
        return (unsigned char)nombre[0];
    const AglEntrada *e = (const AglEntrada *)bsearch(
        nombre, agl_tabla, sizeof agl_tabla / sizeof agl_tabla[0], sizeof agl_tabla[0], agl_cmp);
    if (e) return e->uni;
    // Formas estándar uniXXXX y uXXXX..uXXXXXX (mayúsculas hexadecimales).
    if (len == 7 && memcmp(nombre, "uni", 3) == 0) {
        uint32_t v = 0;
        for (int i = 3; i < 7; i++) {
            int d = hex_may_val(nombre[i]);
            if (d < 0) return -1;
            v = (v << 4) | (uint32_t)d;
        }
        return (v > 0 && (v < 0xD800u || v > 0xDFFFu)) ? (int)v : -1;
    }
    if (nombre[0] == 'u' && len >= 5 && len <= 7) {
        uint32_t v = 0;
        for (size_t i = 1; i < len; i++) {
            int d = hex_may_val(nombre[i]);
            if (d < 0) return -1;
            v = (v << 4) | (uint32_t)d;
        }
        return (v > 0 && v <= 0x10FFFFu && (v < 0xD800u || v > 0xDFFFu)) ? (int)v : -1;
    }
    // Nombres cirílicos estándar de la Adobe Glyph List: afii10017..afii10097.
    if (len == 9 && memcmp(nombre, "afii", 4) == 0) {
        int num = 0;
        int ok = 1;
        for (int i = 4; i < 9; i++) {
            if (nombre[i] < '0' || nombre[i] > '9') {
                ok = 0;
                break;
            }
            num = num * 10 + (nombre[i] - '0');
        }
        if (ok) {
            if (num >= 10017 && num <= 10022) return 0x0410 + (num - 10017);
            if (num == 10023) return 0x0401;
            if (num >= 10024 && num <= 10049) return 0x0416 + (num - 10024);
            if (num >= 10065 && num <= 10070) return 0x0430 + (num - 10065);
            if (num == 10071) return 0x0451;
            if (num >= 10072 && num <= 10097) return 0x0436 + (num - 10072);
        }
    }
    return -1;
}

static int cff_t1_gid_por_nombre(const Fuente *f, const char *nombre) {
    return f->tipo == TIPO_TYPE1 ? t1_gid_nombre(f, nombre, 0) : cff_gid_por_nombre(f, nombre);
}

// Mapea Unicode -> GID (> 0) en fuentes CFF no-CID o Type 1 reutilizando
// StandardEncoding, agl_tabla y nombres uniXXXX / uXXXXX.
static int cff_t1_gid_por_unicode(const Fuente *f, int u) {
    if (!f || u <= 0 || (f->tipo == TIPO_CFF && f->cff.es_cid)) return 0;
    if (u >= 0x20 && u <= 0x7E) {
        const char *nm = (u == 0x27) ? "quotesingle" : (u == 0x60) ? "grave" : t1_standard[u];
        if (nm) {
            int g = cff_t1_gid_por_nombre(f, nm);
            if (g > 0) return g;
        }
    }
    if (u <= 0xFFFF) {
        size_t na = sizeof agl_tabla / sizeof agl_tabla[0];
        for (size_t i = 0; i < na; i++) {
            if (agl_tabla[i].uni == (uint16_t)u) {
                int g = cff_t1_gid_por_nombre(f, agl_tabla[i].nombre);
                if (g > 0) return g;
            }
        }
        if (u == 0x00A0) {
            int g = cff_t1_gid_por_nombre(f, "space");
            if (g > 0) return g;
        } else if (u == 0x00AD) {
            int g = cff_t1_gid_por_nombre(f, "hyphen");
            if (g > 0) return g;
        }
        // Nombres cirílicos AGL (afii10017..afii10097).
        int afii = 0;
        if (u >= 0x0410 && u <= 0x0415) afii = 10017 + (u - 0x0410);
        else if (u == 0x0401) afii = 10023;
        else if (u >= 0x0416 && u <= 0x042F) afii = 10024 + (u - 0x0416);
        else if (u >= 0x0430 && u <= 0x0435) afii = 10065 + (u - 0x0430);
        else if (u == 0x0451) afii = 10071;
        else if (u >= 0x0436 && u <= 0x044F) afii = 10072 + (u - 0x0436);
        if (afii > 0) {
            char abuf[16];
            snprintf(abuf, sizeof abuf, "afii%05d", afii);
            int g = cff_t1_gid_por_nombre(f, abuf);
            if (g > 0) return g;
        }
        char buf[16];
        snprintf(buf, sizeof buf, "uni%04X", (unsigned)u);
        int g = cff_t1_gid_por_nombre(f, buf);
        if (g > 0) return g;
    } else if (u <= 0x10FFFF) {
        char buf[16];
        snprintf(buf, sizeof buf, "u%X", (unsigned)u);
        int g = cff_t1_gid_por_nombre(f, buf);
        if (g > 0) return g;
    }
    return 0;
}

// ------------------------------------------------------------------ API

static Fuente *fuente_ttf_estilo(const uint8_t *datos, size_t n, int cara, int estilo_buscado) {
    if (!datos || n < 12) return NULL;
    Fuente *f = (Fuente *)calloc(1, sizeof *f);
    if (!f) return NULL;
    f->datos = datos;
    f->n = n;
    f->tipo = TIPO_TTF;
    if (ttf_carga_tablas(f, cara, estilo_buscado) != 0 || ttf_prepara(f) != 0) {
        fuente_libre(f);
        return NULL;
    }
    return f;
}

Fuente *fuente_ttf(const uint8_t *datos, size_t n) {
    return fuente_ttf_estilo(datos, n, 0, -1);
}

Fuente *fuente_ttf_cara(const uint8_t *datos, size_t n, int cara) {
    if (cara < 0) return NULL;
    return fuente_ttf_estilo(datos, n, cara, -1);
}

void fuente_establecer_simbolica(Fuente *f, int es_simbolica) {
    if (!f) return;
    int nuevo = es_simbolica ? 1 : 0;
    if (f->simbolica == nuevo) return;
    f->simbolica = nuevo;
    for (unsigned k = 0; k < CACHE_ENTRADAS; k++) cache_expulsa(f, k);
}

int fuente_glifo_por_cod_simbolico(Fuente *f, int codigo) {
    if (!f || codigo < 0) return 0;
    if (f->tipo == TIPO_TYPE1) {
        if (codigo < 256 && f->t1.enc[codigo]) {
            int g = t1_gid_nombre(f, f->t1.enc[codigo], 0);
            if (g > 0) return g;
        }
        return 0;
    }
    if (f->tipo == TIPO_CFF) {
        if (codigo < 256 && f->cff.tiene_enc && f->cff.enc_gid[codigo] > 0)
            return (int)f->cff.enc_gid[codigo];
        return 0;
    }
    if (f->tipo != TIPO_TTF) return 0;
    if (f->cmap_sym) return ttf_glifo_simbolico(f, codigo);
    if (f->cmap0 && codigo < 256) {
        int gid = f->cmap0[6 + codigo];
        if (gid > 0 && gid < f->num_glifos) return gid;
    }
    if (f->cmap6) {
        uint16_t first = u16(f->cmap6 + 6);
        uint16_t count = u16(f->cmap6 + 8);
        if (codigo >= first && codigo < first + count) {
            int gid = u16(f->cmap6 + 10 + (size_t)(codigo - first) * 2);
            if (gid > 0 && gid < f->num_glifos) return gid;
        }
    }
    return ttf_glifo_por_unicode(f, codigo);
}

Fuente *fuente_cff(const uint8_t *datos, size_t n) {
    if (!datos || n < 4 || n > UINT32_MAX) return NULL;
    Fuente *f = (Fuente *)calloc(1, sizeof *f);
    if (!f) return NULL;
    f->datos = datos;
    f->n = n;
    f->tipo = TIPO_CFF;
    TablaTTF t = {0, 0, (uint32_t)n};
    if (cff_prepara(f, &t) != 0) {
        fuente_libre(f);
        return NULL;
    }
    f->num_glifos = (int)f->cff.ncharstrings;
    if (f->num_glifos <= 0) {
        fuente_libre(f);
        return NULL;
    }
    return f;
}

Fuente *fuente_type1(const uint8_t *datos, size_t n) {
    if (!datos || n < 8) return NULL;
    // Algunos PDF incrustan CFF puro bajo /FontFile (p. ej. issue5751).
    if (datos[0] == 1 && (datos[1] == 0 || datos[1] == 1) && datos[2] == 4) {
        Fuente *cf = fuente_cff(datos, n);
        if (cf) return cf;
    }
    Fuente *f = (Fuente *)calloc(1, sizeof *f);
    if (!f) return NULL;
    f->datos = datos;
    f->n = n;
    f->tipo = TIPO_TYPE1;
    if (t1_prepara(f, datos, n) != 0) {
        fuente_libre(f);
        return NULL;
    }
    return f;
}

Fuente *fuente_estandar14(const char *nombre_base) {
    Fuente *f = (Fuente *)calloc(1, sizeof *f);
    if (!f) return NULL;
    f->tipo = TIPO_ESTANDAR14;
    f->upem = 1000;
    f->familia = FAM_HELVETICA;
    if (nombre_base) {
        if (strstr(nombre_base, "Times")) f->familia = FAM_TIMES;
        else if (strstr(nombre_base, "Courier")) f->familia = FAM_COURIER;
        else if (strstr(nombre_base, "Symbol")) f->familia = FAM_SYMBOL;
        else if (strstr(nombre_base, "Zapf") || strstr(nombre_base, "Dingbats")) f->familia = FAM_ZAPF;
        if (strstr(nombre_base, "Bold")) f->estilo |= 1;
        if (strstr(nombre_base, "Italic") || strstr(nombre_base, "Oblique")) f->estilo |= 2;
    }
    metricas_estandar(f->familia, &f->ascendente, &f->descendente, &f->interlineado);
    carga_sustituta(f);
    return f;
}

int fuente_estilo_sustituta(const Fuente *f) {
    if (!f || f->tipo != TIPO_ESTANDAR14 || !f->sustituta) return 0;
    return f->estilo_sustituta;
}

void fuente_libre(Fuente *f) {
    if (!f) return;
    suelta_sustituta(f);
    glifo_libre(&f->trabajo);
    glifo_libre(&f->glyf_cache_ruta);
    free(f->ttf_banderas);
    free(f->ttf_puntos);
    free(f->ttf_curva);
    for (int k = 0; k < CACHE_ENTRADAS; k++) glifo_libre(&f->cache[k].ruta);
    free(f->cff.sid);
    free(f->cff.fds);
    free(f->cff.fd_select);
    free(f->post.idx);
    free(f->post.custom_off);
    for (int k = 0; k < 256; k++) free(f->t1.enc[k]);
    free(f->t1.glifos);
    free(f->t1.subrs);
    free(f->t1.subrs_n);
    free(f->t1.mem);
    free(f);
}

double fuente_avance(Fuente *f, int unicode) {
    if (!f) return 0;
    if (f->tipo == TIPO_TTF) {
        int gid = ttf_glifo_por_unicode(f, unicode);
        if (gid <= 0) return 0;
        return f->upem > 0 ? (double)ttf_avance_gid(f, gid) / f->upem : 0;
    }
    if (f->tipo == TIPO_CFF || f->tipo == TIPO_TYPE1) {
        int gid = cff_t1_gid_por_unicode(f, unicode);
        if (gid <= 0 && f->tipo == TIPO_CFF && unicode >= 0 && unicode < 256 &&
            f->cff.tiene_enc && f->cff.enc_gid[unicode] > 0)
            gid = (int)f->cff.enc_gid[unicode];
        if (gid <= 0 && f->tipo == TIPO_TYPE1 && unicode >= 0 && unicode < 256 &&
            f->t1.enc[unicode])
            gid = t1_gid_nombre(f, f->t1.enc[unicode], 0);
        if (gid <= 0) return 0;
        return fuente_avance_gid(f, gid);
    }
    int ancho = ancho_estandar(f->familia, unicode);
    if (ancho >= 0) return ancho / 1000.0;
    if (f->sustituta) {
        if (f->familia == FAM_SYMBOL && !f->sustituta->cmap_sym &&
            unicode >= 0x20 && unicode <= 0xFE && tabla_symbol[unicode]) {
            double av = fuente_avance(f->sustituta, (int)tabla_symbol[unicode]);
            if (av > 0) return av;
        }
        return fuente_avance(f->sustituta, unicode);
    }
    return 0;
}

double fuente_ascendente(Fuente *f) {
    return (f && f->upem > 0) ? (double)f->ascendente / f->upem : 0;
}

double fuente_descendente(Fuente *f) {
    return (f && f->upem > 0) ? (double)f->descendente / f->upem : 0;
}

double fuente_interlineado(Fuente *f) {
    return (f && f->upem > 0) ? (double)f->interlineado / f->upem : 0;
}

static int caja_glifo_estandar(Fuente *f, int unicode, RutaGlifo *r) {
    double ancho = fuente_avance(f, unicode);
    if (!(ancho > 0)) ancho = 0.5;
    double y0 = fuente_descendente(f);
    double y1 = fuente_ascendente(f);
    if (!(y1 > y0)) {
        y0 = -0.2;
        y1 = 0.7;
    }
    double margen = ancho / 10;
    if (margen > 0.05) margen = 0.05;
    Punto a = {margen, y0};
    Punto b = {ancho - margen, y0};
    Punto c = {ancho - margen, y1};
    Punto d = {margen, y1};
    if (glifo_mover(r, a) != 0 || glifo_linea(r, b) != 0 || glifo_linea(r, c) != 0 ||
        glifo_linea(r, d) != 0 || glifo_cerrar(r) != 0)
        return -1;
    return 0;
}

static void glifo_aplica_fm(RutaGlifo *salida, const double fm[6]) {
    for (size_t k = 0; k < salida->n; k++) {
        GlifoSegmento *s = &salida->segmentos[k];
        if (s->tipo == GLIFO_CERRAR) continue;
        double x = s->destino.x, y = s->destino.y;
        s->destino.x = fm[0] * x + fm[2] * y + fm[4];
        s->destino.y = fm[1] * x + fm[3] * y + fm[5];
        if (s->tipo == GLIFO_CURVA) {
            double c1x = s->c1.x, c1y = s->c1.y;
            s->c1.x = fm[0] * c1x + fm[2] * c1y + fm[4];
            s->c1.y = fm[1] * c1x + fm[3] * c1y + fm[5];
            double c2x = s->c2.x, c2y = s->c2.y;
            s->c2.x = fm[0] * c2x + fm[2] * c2y + fm[4];
            s->c2.y = fm[1] * c2x + fm[3] * c2y + fm[5];
        }
    }
}

// Carga el contorno en `salida` desde salida->n == 0 sin reiniciar la ruta: si
// ya tenía memoria, se reutiliza. `salida` debe estar inicializada.
static int glifo_carga(Fuente *f, int unicode, RutaGlifo *salida, Rect *caja) {
    salida->n = 0;
    if (caja) *caja = rect_vacio();
    if (f->tipo == TIPO_TTF) {
        int gid = ttf_glifo_por_unicode(f, unicode);
        if (gid <= 0) return 0;
        int res;
        if (f->glyf) {
            int componentes = GLIFO_COMPONENTES_MAX;
            res = ttf_contorno(f, gid, salida, 0, &componentes);
        } else {
            res = cff_contorno(f, gid, salida);
        }
        if (res != 0) return -1;
        if (f->upem > 0) {
            double e = 1.0 / f->upem;
            for (size_t k = 0; k < salida->n; k++) {
                GlifoSegmento *s = &salida->segmentos[k];
                s->destino.x *= e;
                s->destino.y *= e;
                s->c1.x *= e;
                s->c1.y *= e;
                s->c2.x *= e;
                s->c2.y *= e;
            }
        }
    } else if (f->tipo == TIPO_CFF || f->tipo == TIPO_TYPE1) {
        int gid = cff_t1_gid_por_unicode(f, unicode);
        if (gid <= 0 && f->tipo == TIPO_CFF && unicode >= 0 && unicode < 256 &&
            f->cff.tiene_enc && f->cff.enc_gid[unicode] > 0)
            gid = (int)f->cff.enc_gid[unicode];
        if (gid <= 0 && f->tipo == TIPO_TYPE1 && unicode >= 0 && unicode < 256 &&
            f->t1.enc[unicode])
            gid = t1_gid_nombre(f, f->t1.enc[unicode], 0);
        if (gid <= 0) return 0;
        int res = f->tipo == TIPO_TYPE1 ? t1_contorno(f, gid, salida)
                                        : cff_contorno(f, gid, salida);
        if (res != 0) return -1;
        double fm[6];
        if (f->tipo == TIPO_CFF) {
            cff_gid_fm(f, gid, fm);
        } else {
            memcpy(fm, f->t1.fm, sizeof fm);
        }
        glifo_aplica_fm(salida, fm);
    } else {
        if (f->sustituta) {
            int dibujado = 0;
            if (f->familia == FAM_SYMBOL && !f->sustituta->cmap_sym &&
                unicode >= 0x20 && unicode <= 0xFE && tabla_symbol[unicode]) {
                dibujado = glifo_carga(f->sustituta, (int)tabla_symbol[unicode], salida, NULL);
                if (dibujado < 0) return -1;
            }
            if (dibujado == 0) {
                dibujado = glifo_carga(f->sustituta, unicode, salida, NULL);
                if (dibujado < 0) return -1;
                if (dibujado == 0) return 0;
            }
        } else {
            if (unicode <= 0x20 || unicode == 0x7F) return 0;
            salida->n = 0;
            if (caja_glifo_estandar(f, unicode, salida) != 0) return -1;
        }
    }
    if (caja) *caja = glifo_caja(salida);
    return salida->n > 0 ? 1 : 0;
}

int fuente_glifo(Fuente *f, int unicode, RutaGlifo *salida, Rect *caja) {
    if (!f || !salida) return 0;
    glifo_inicia(salida);
    return glifo_carga(f, unicode, salida, caja);
}

static void glifo_normaliza(RutaGlifo *salida, int upem) {
    if (upem <= 0) return;
    double e = 1.0 / upem;
    for (size_t k = 0; k < salida->n; k++) {
        GlifoSegmento *s = &salida->segmentos[k];
        s->destino.x *= e;
        s->destino.y *= e;
        s->c1.x *= e;
        s->c1.y *= e;
        s->c2.x *= e;
        s->c2.y *= e;
    }
}

int fuente_gid_canonico(Fuente *f, int gid) {
    if (!f || f->tipo != TIPO_TTF || !f->glyf || !f->loca || gid <= 0 ||
        gid >= f->num_glifos)
        return gid;
    uint32_t o1 = ttf_loca(f, gid);
    uint32_t o2 = ttf_loca(f, gid + 1);
    if (o2 <= o1 || (size_t)o2 > (size_t)(f->glyf_fin - f->glyf)) return gid;
    uint32_t slot =
        ((o1 * UINT32_C(2654435761)) ^ (o2 * UINT32_C(2246822519))) & 63u;
    if (f->loca_canon[slot].o2 > f->loca_canon[slot].o1 &&
        f->loca_canon[slot].o1 == o1 && f->loca_canon[slot].o2 == o2)
        return f->loca_canon[slot].gid;
    f->loca_canon[slot].o1 = o1;
    f->loca_canon[slot].o2 = o2;
    f->loca_canon[slot].gid = gid;
    return gid;
}

static int fuente_glifo_gid_interno(Fuente *f, int gid, RutaGlifo *salida, Rect *caja,
                                    int permitir_notdef) {
    if (!f || !salida) return 0;
    glifo_inicia(salida);
    if (caja) *caja = rect_vacio();
    int min_gid = permitir_notdef ? 0 : 1;
    if (gid < min_gid || gid >= f->num_glifos) return 0;
    uint32_t o1 = 0, o2 = 0;
    int tiene_loca = 0;
    if (f->tipo == TIPO_TTF && f->glyf && f->loca) {
        o1 = ttf_loca(f, gid);
        o2 = ttf_loca(f, gid + 1);
        if (o2 > o1 && (size_t)o2 <= (size_t)(f->glyf_fin - f->glyf)) {
            tiene_loca = 1;
            if (f->glyf_cache_ok && f->glyf_cache_o1 == o1 && f->glyf_cache_o2 == o2) {
                if (copia_ruta(&f->glyf_cache_ruta, salida) != 0) return -1;
                if (caja) *caja = f->glyf_cache_caja;
                return salida->n > 0 ? 1 : 0;
            }
        }
    }
    int res;
    if (f->tipo == TIPO_TTF && f->glyf) {
        int componentes = GLIFO_COMPONENTES_MAX;
        res = ttf_contorno(f, gid, salida, 0, &componentes);
    } else if (f->tipo == TIPO_TYPE1) {
        res = t1_contorno(f, gid, salida);
    } else if (f->tipo == TIPO_CFF || (f->tipo == TIPO_TTF && f->cff.ncharstrings > 0)) {
        res = cff_contorno(f, gid, salida);
    } else {
        return 0;
    }
    if (res != 0) return -1;
    if (f->tipo == TIPO_CFF) {
        double fm[6];
        cff_gid_fm(f, gid, fm);
        glifo_aplica_fm(salida, fm);
    } else if (f->tipo == TIPO_TYPE1) {
        glifo_aplica_fm(salida, f->t1.fm);
    } else {
        glifo_normaliza(salida, f->upem);
    }
    Rect caja_local = rect_vacio();
    if (caja || (tiene_loca && salida->n >= 32)) caja_local = glifo_caja(salida);
    if (caja) *caja = caja_local;
    if (tiene_loca && salida->n >= 32) {
        glifo_libre(&f->glyf_cache_ruta);
        f->glyf_cache_ok = 0;
        if (copia_ruta(salida, &f->glyf_cache_ruta) == 0) {
            f->glyf_cache_o1 = o1;
            f->glyf_cache_o2 = o2;
            f->glyf_cache_caja = caja_local;
            f->glyf_cache_ok = 1;
        } else {
            glifo_libre(&f->glyf_cache_ruta);
        }
    }
    return salida->n > 0 ? 1 : 0;
}

int fuente_glifo_gid(Fuente *f, int gid, RutaGlifo *salida, Rect *caja) {
    return fuente_glifo_gid_interno(f, gid, salida, caja, 0);
}

double fuente_avance_gid(Fuente *f, int gid) {
    if (!f) return 0;
    if (f->tipo == TIPO_TTF && f->hmtx && f->upem > 0)
        return (double)ttf_avance_gid(f, gid) / (double)f->upem;
    if (f->tipo == TIPO_CFF)
        return cff_ancho_gid(f, gid) * cff_gid_escala(f, gid);
    if (f->tipo == TIPO_TYPE1) {
        double ax = fabs(f->t1.fm[0]);
        if (isfinite(ax) && ax >= 1e-6 && ax <= 1.0) return t1_ancho_gid(f, gid) * ax;
        return f->upem > 0 ? t1_ancho_gid(f, gid) / (double)f->upem : 0;
    }
    (void)gid;
    return 1.0;
}

int fuente_es_cff_cid(const Fuente *f) {
    return (f && (f->tipo == TIPO_CFF || f->tipo == TIPO_TTF) && f->cff.es_cid) ? 1 : 0;
}

int fuente_glifo_cid(Fuente *f, int cid, RutaGlifo *salida, Rect *caja) {
    if (!f || !salida) return 0;
    if (!fuente_es_cff_cid(f)) {
        glifo_inicia(salida);
        if (caja) *caja = rect_vacio();
        return 0;
    }
    int gid = cff_gid_por_cid(f, cid);
    if (gid < 0) {
        glifo_inicia(salida);
        if (caja) *caja = rect_vacio();
        return 0;
    }
    return fuente_glifo_gid_interno(f, gid, salida, caja, 1);
}

double fuente_avance_cid(Fuente *f, int cid) {
    if (!fuente_es_cff_cid(f)) return 0;
    int gid = cff_gid_por_cid(f, cid);
    if (gid < 0) return 0;
    return fuente_avance_gid(f, gid);
}

// Parsea nombres Adobe de GID/CID numéricos: "g<4 hex>", "g<digits>",
// "gid<digits>", "CID+<digits>" y "G<1..4 hex digits>" (Cairo/Skia/Word).
static int parse_gid_numerico(const char *nombre, int *es_cid_out) {
    if (!nombre) return 0;
    const char *p = NULL;
    int es_cid = 0;
    if ((nombre[0] == 'G' || nombre[0] == 'g') && nombre[1] != '\0') {
        p = nombre + 1;
        size_t len = strlen(p);
        int es_hex = (nombre[0] == 'G' && len >= 1 && len <= 4) ||
                     (nombre[0] == 'g' && len == 4);
        if (es_hex) {
            uint32_t val = 0;
            int ok = 1;
            for (size_t i = 0; i < len; i++) {
                char ch = p[i];
                uint32_t d;
                if (ch >= '0' && ch <= '9') d = (uint32_t)(ch - '0');
                else if (ch >= 'A' && ch <= 'F') d = (uint32_t)(ch - 'A' + 10);
                else if (ch >= 'a' && ch <= 'f') d = (uint32_t)(ch - 'a' + 10);
                else { ok = 0; break; }
                val = (val << 4) | d;
            }
            if (ok) {
                if (val == 0) return 0;
                if (es_cid_out) *es_cid_out = 0;
                return (int)val;
            }
            if (nombre[0] == 'G') return 0;
        } else if (nombre[0] == 'G') {
            return 0;
        }
    }
    if (nombre[0] == 'g' && nombre[1] >= '0' && nombre[1] <= '9') {
        p = nombre + 1;
    } else if (strncmp(nombre, "gid", 3) == 0 && nombre[3] >= '0' && nombre[3] <= '9') {
        p = nombre + 3;
    } else if (strncmp(nombre, "CID+", 4) == 0 && nombre[4] >= '0' && nombre[4] <= '9') {
        p = nombre + 4;
        es_cid = 1;
    } else {
        return 0;
    }
    uint64_t val = 0;
    while (*p) {
        if (*p < '0' || *p > '9') return 0;
        if (val > 214748364u) return 0;
        val = val * 10u + (uint64_t)(*p - '0');
        p++;
    }
    if (val == 0 || val > (uint64_t)INT32_MAX) return 0;
    if (es_cid_out) *es_cid_out = es_cid;
    return (int)val;
}

int fuente_glifo_nombre(Fuente *f, const char *nombre, RutaGlifo *salida, Rect *caja) {
    if (!f || !nombre) return 0;
    int gid = 0;
    if (f->tipo == TIPO_TYPE1) {
        gid = t1_gid_nombre(f, nombre, 0);
    } else if (f->tipo == TIPO_TTF && (f->post.idx || f->post.es_v1)) {
        gid = ttf_post_nombre_gid(f, nombre);
    } else {
        gid = cff_gid_por_nombre(f, nombre);
    }
    if (gid > 0) return fuente_glifo_gid(f, gid, salida, caja);
    int es_cid_nom = 0;
    int num_id = parse_gid_numerico(nombre, &es_cid_nom);
    if (num_id > 0) {
        if (es_cid_nom && fuente_es_cff_cid(f))
            return fuente_glifo_cid(f, num_id, salida, caja);
        if ((f->tipo == TIPO_TTF || f->tipo == TIPO_CFF) && num_id < f->num_glifos)
            return fuente_glifo_gid(f, num_id, salida, caja);
    }
    if (f->tipo == TIPO_TTF || f->tipo == TIPO_ESTANDAR14 ||
        f->tipo == TIPO_TYPE1 || f->tipo == TIPO_CFF) {
        int u = nombre_glifo_a_unicode(nombre);
        if (u > 0) {
            if (f->tipo == TIPO_TTF) {
                int gid_u = ttf_glifo_por_unicode_ex(f, u, 0);
                if (gid_u > 0) return fuente_glifo_gid(f, gid_u, salida, caja);
            } else {
                return fuente_glifo(f, u, salida, caja);
            }
        }
    }
    if (salida) glifo_inicia(salida);
    if (caja) *caja = rect_vacio();
    return 0;
}

int fuente_glifo_tam(Fuente *f, int unicode, double tam, RutaGlifo *salida, Rect *caja) {
    if (!f || !salida) return 0;
    if (!(tam > 0)) tam = 1;
    long redondeado = lround(tam * 64.0);
    uint64_t clave = ((uint64_t)(uint32_t)unicode << 32) | (uint32_t)redondeado;
    EntradaCache *e = cache_busca(f, clave);
    if (e) {
        if (copia_ruta(&e->ruta, salida) != 0) return -1;
        if (caja) *caja = e->caja;
        return e->ruta.n > 0 ? 1 : 0;
    }
    int res = glifo_carga(f, unicode, &f->trabajo, NULL);
    glifo_inicia(salida);
    Rect c = rect_vacio();
    if (res > 0) {
        if (aplanar(&f->trabajo, tam, tam / 500.0, salida) != 0) return -1;
        c = glifo_caja(salida);
    }

    unsigned entrada = f->siguiente;
    f->siguiente = (f->siguiente + 1) % CACHE_ENTRADAS;
    cache_expulsa(f, entrada);
    EntradaCache *nueva = &f->cache[entrada];
    uint32_t hueco = cache_hueco(f, clave);
    if (copia_ruta(salida, &nueva->ruta) == 0) {
        nueva->clave = clave;
        nueva->caja = c;
        nueva->usada = 1;
        f->indice[hueco] = (int16_t)(entrada + 1);
    }
    if (caja) *caja = c;
    return res > 0 ? 1 : res;
}

double fuente_area_tinta(Fuente *f, int unicode, double tam) {
    RutaGlifo r;
    int res = fuente_glifo_tam(f, unicode, tam, &r, NULL);
    if (res <= 0) return 0;
    double area = 0, x0 = 0, y0 = 0, xa = 0, ya = 0;
    int abierto = 0;
    for (size_t k = 0; k < r.n; k++) {
        const GlifoSegmento *s = &r.segmentos[k];
        switch (s->tipo) {
            case GLIFO_MOVER:
                if (abierto) area += x0 * ya - y0 * xa;
                x0 = xa = s->destino.x;
                y0 = ya = s->destino.y;
                abierto = 1;
                break;
            case GLIFO_LINEA:
                if (abierto) area += xa * s->destino.y - ya * s->destino.x;
                xa = s->destino.x;
                ya = s->destino.y;
                break;
            case GLIFO_CERRAR:
                if (abierto) {
                    area += xa * y0 - ya * x0;
                    xa = x0;
                    ya = y0;
                    abierto = 0;
                }
                break;
            case GLIFO_CURVA:
                // el aplanado no deja curvas
                break;
        }
    }
    if (abierto) area += xa * y0 - ya * x0;
    glifo_libre(&r);
    return fabs(area) / 2;
}

// ------------------------------------------------------------------ AFM Standard 14

enum {
    STD14_HELV = 0,
    STD14_HELV_B = 1,
    STD14_HELV_O = 2,
    STD14_HELV_BO = 3,
    STD14_TIMES_R = 4,
    STD14_TIMES_B = 5,
    STD14_TIMES_I = 6,
    STD14_TIMES_BI = 7,
    STD14_COURIER = 8,
    STD14_COURIER_B = 9,
    STD14_COURIER_O = 10,
    STD14_COURIER_BO = 11,
    STD14_SYMBOL = 12,
    STD14_ZAPF = 13,
};

// Anchos exactos Adobe AFM (1000 u/em) en orden WinAnsi (0..255).
static const uint16_t STD14_W_HELV[256] = {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    278, 278, 355, 556, 556, 889, 667, 191, 333, 333, 389, 584, 278, 333, 278, 278,
    556, 556, 556, 556, 556, 556, 556, 556, 556, 556, 278, 278, 584, 584, 584, 556,
   1015, 667, 667, 722, 722, 667, 611, 778, 722, 278, 500, 667, 556, 833, 722, 778,
    667, 778, 722, 667, 611, 722, 667, 944, 667, 667, 611, 278, 278, 278, 469, 556,
    333, 556, 556, 500, 556, 556, 278, 556, 556, 222, 222, 500, 222, 833, 556, 556,
    556, 556, 333, 500, 278, 556, 500, 722, 500, 500, 500, 334, 260, 334, 584,   0,
    556,   0, 222, 556, 333,1000, 556, 556, 333,1000, 667, 333,1000,   0, 611,   0,
      0, 222, 222, 333, 333, 350, 556,1000, 333,1000, 500, 333, 944,   0, 500, 667,
    278, 333, 556, 556, 556, 556, 260, 556, 333, 737, 370, 556, 584, 333, 737, 333,
    400, 584, 333, 333, 333, 556, 537, 278, 333, 333, 365, 556, 834, 834, 834, 611,
    667, 667, 667, 667, 667, 667,1000, 722, 667, 667, 667, 667, 278, 278, 278, 278,
    722, 722, 778, 778, 778, 778, 778, 584, 778, 722, 722, 722, 722, 667, 667, 611,
    556, 556, 556, 556, 556, 556, 889, 500, 556, 556, 556, 556, 278, 278, 278, 278,
    556, 556, 556, 556, 556, 556, 556, 584, 611, 556, 556, 556, 556, 500, 556, 500,
};

static const uint16_t STD14_W_HELV_B[256] = {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    278, 333, 474, 556, 556, 889, 722, 238, 333, 333, 389, 584, 278, 333, 278, 278,
    556, 556, 556, 556, 556, 556, 556, 556, 556, 556, 333, 333, 584, 584, 584, 611,
    975, 722, 722, 722, 722, 667, 611, 778, 722, 278, 556, 722, 611, 833, 722, 778,
    667, 778, 722, 667, 611, 722, 667, 944, 667, 667, 611, 333, 278, 333, 584, 556,
    333, 556, 611, 556, 611, 556, 333, 611, 611, 278, 278, 556, 278, 889, 611, 611,
    611, 611, 389, 556, 333, 611, 556, 778, 556, 556, 500, 389, 280, 389, 584,   0,
    556,   0, 278, 556, 500,1000, 556, 556, 333,1000, 667, 333,1000,   0, 611,   0,
      0, 278, 278, 500, 500, 350, 556,1000, 333,1000, 556, 333, 944,   0, 500, 667,
    278, 333, 556, 556, 556, 556, 280, 556, 333, 737, 370, 556, 584, 333, 737, 333,
    400, 584, 333, 333, 333, 611, 556, 278, 333, 333, 365, 556, 834, 834, 834, 611,
    722, 722, 722, 722, 722, 722,1000, 722, 667, 667, 667, 667, 278, 278, 278, 278,
    722, 722, 778, 778, 778, 778, 778, 584, 778, 722, 722, 722, 722, 667, 667, 611,
    556, 556, 556, 556, 556, 556, 889, 556, 556, 556, 556, 556, 278, 278, 278, 278,
    611, 611, 611, 611, 611, 611, 611, 584, 611, 611, 611, 611, 611, 556, 611, 556,
};

static const uint16_t STD14_W_TIMES_R[256] = {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    250, 333, 408, 500, 500, 833, 778, 180, 333, 333, 500, 564, 250, 333, 250, 278,
    500, 500, 500, 500, 500, 500, 500, 500, 500, 500, 278, 278, 564, 564, 564, 444,
    921, 722, 667, 667, 722, 611, 556, 722, 722, 333, 389, 722, 611, 889, 722, 722,
    556, 722, 667, 556, 611, 722, 722, 944, 722, 722, 611, 333, 278, 333, 469, 500,
    333, 444, 500, 444, 500, 444, 333, 500, 500, 278, 278, 500, 278, 778, 500, 500,
    500, 500, 333, 389, 278, 500, 500, 722, 500, 500, 444, 480, 200, 480, 541,   0,
    500,   0, 333, 500, 444,1000, 500, 500, 333,1000, 556, 333, 889,   0, 611,   0,
      0, 333, 333, 444, 444, 350, 500,1000, 333, 980, 389, 333, 722,   0, 444, 722,
    250, 333, 500, 500, 500, 500, 200, 500, 333, 760, 276, 500, 564, 333, 760, 333,
    400, 564, 300, 300, 333, 500, 453, 250, 333, 300, 310, 500, 750, 750, 750, 444,
    722, 722, 722, 722, 722, 722, 889, 667, 611, 611, 611, 611, 333, 333, 333, 333,
    722, 722, 722, 722, 722, 722, 722, 564, 722, 722, 722, 722, 722, 722, 556, 500,
    444, 444, 444, 444, 444, 444, 667, 444, 444, 444, 444, 444, 278, 278, 278, 278,
    500, 500, 500, 500, 500, 500, 500, 564, 500, 500, 500, 500, 500, 500, 500, 500,
};

static const uint16_t STD14_W_TIMES_B[256] = {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    250, 333, 555, 500, 500,1000, 833, 278, 333, 333, 500, 570, 250, 333, 250, 278,
    500, 500, 500, 500, 500, 500, 500, 500, 500, 500, 333, 333, 570, 570, 570, 500,
    930, 722, 667, 722, 722, 667, 611, 778, 778, 389, 500, 778, 667, 944, 722, 778,
    611, 778, 722, 556, 667, 722, 722,1000, 722, 722, 667, 333, 278, 333, 581, 500,
    333, 500, 556, 444, 556, 444, 333, 500, 556, 278, 333, 556, 278, 833, 556, 500,
    556, 556, 444, 389, 333, 556, 500, 722, 500, 500, 444, 394, 220, 394, 520,   0,
    500,   0, 333, 500, 500,1000, 500, 500, 333,1000, 556, 333,1000,   0, 667,   0,
      0, 333, 333, 500, 500, 350, 500,1000, 333,1000, 389, 333, 722,   0, 444, 722,
    250, 333, 500, 500, 500, 500, 220, 500, 333, 747, 300, 500, 570, 333, 747, 333,
    400, 570, 300, 300, 333, 556, 540, 250, 333, 300, 330, 500, 750, 750, 750, 500,
    722, 722, 722, 722, 722, 722,1000, 722, 667, 667, 667, 667, 389, 389, 389, 389,
    722, 722, 778, 778, 778, 778, 778, 570, 778, 722, 722, 722, 722, 722, 611, 556,
    500, 500, 500, 500, 500, 500, 722, 444, 444, 444, 444, 444, 278, 278, 278, 278,
    500, 556, 500, 500, 500, 500, 500, 570, 500, 556, 556, 556, 556, 500, 556, 500,
};

static const uint16_t STD14_W_TIMES_I[256] = {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    250, 333, 420, 500, 500, 833, 778, 214, 333, 333, 500, 675, 250, 333, 250, 278,
    500, 500, 500, 500, 500, 500, 500, 500, 500, 500, 333, 333, 675, 675, 675, 500,
    920, 611, 611, 667, 722, 611, 611, 722, 722, 333, 444, 667, 556, 833, 667, 722,
    611, 722, 611, 500, 556, 722, 611, 833, 611, 556, 556, 389, 278, 389, 422, 500,
    333, 500, 500, 444, 500, 444, 278, 500, 500, 278, 278, 444, 278, 722, 500, 500,
    500, 500, 389, 389, 278, 500, 444, 667, 444, 444, 389, 400, 275, 400, 541,   0,
    500,   0, 333, 500, 556, 889, 500, 500, 333,1000, 500, 333, 944,   0, 556,   0,
      0, 333, 333, 556, 556, 350, 500, 889, 333, 980, 389, 333, 667,   0, 389, 556,
    250, 389, 500, 500, 500, 500, 275, 500, 333, 760, 276, 500, 675, 333, 760, 333,
    400, 675, 300, 300, 333, 500, 523, 250, 333, 300, 310, 500, 750, 750, 750, 500,
    611, 611, 611, 611, 611, 611, 889, 667, 611, 611, 611, 611, 333, 333, 333, 333,
    722, 667, 722, 722, 722, 722, 722, 675, 722, 722, 722, 722, 722, 556, 611, 500,
    500, 500, 500, 500, 500, 500, 667, 444, 444, 444, 444, 444, 278, 278, 278, 278,
    500, 500, 500, 500, 500, 500, 500, 675, 500, 500, 500, 500, 500, 444, 500, 444,
};

static const uint16_t STD14_W_TIMES_BI[256] = {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    250, 389, 555, 500, 500, 833, 778, 278, 333, 333, 500, 570, 250, 333, 250, 278,
    500, 500, 500, 500, 500, 500, 500, 500, 500, 500, 333, 333, 570, 570, 570, 500,
    832, 667, 667, 667, 722, 667, 667, 722, 778, 389, 500, 667, 611, 889, 722, 722,
    611, 722, 667, 556, 611, 722, 667, 889, 667, 611, 611, 333, 278, 333, 570, 500,
    333, 500, 500, 444, 500, 444, 333, 500, 556, 278, 278, 500, 278, 778, 556, 500,
    500, 500, 389, 389, 278, 556, 444, 667, 500, 444, 389, 348, 220, 348, 570,   0,
    500,   0, 333, 500, 500,1000, 500, 500, 333,1000, 556, 333, 944,   0, 611,   0,
      0, 333, 333, 500, 500, 350, 500,1000, 333,1000, 389, 333, 722,   0, 389, 611,
    250, 389, 500, 500, 500, 500, 220, 500, 333, 747, 266, 500, 606, 333, 747, 333,
    400, 570, 300, 300, 333, 576, 500, 250, 333, 300, 300, 500, 750, 750, 750, 500,
    667, 667, 667, 667, 667, 667, 944, 667, 667, 667, 667, 667, 389, 389, 389, 389,
    722, 722, 722, 722, 722, 722, 722, 570, 722, 722, 722, 722, 722, 611, 611, 500,
    500, 500, 500, 500, 500, 500, 722, 444, 444, 444, 444, 444, 278, 278, 278, 278,
    500, 556, 500, 500, 500, 500, 500, 570, 500, 556, 556, 556, 556, 444, 500, 444,
};

static const uint16_t STD14_W_SYMBOL[256] = {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    250, 333, 713, 500, 549, 833, 778, 439, 333, 333, 500, 549, 250, 549, 250, 278,
    500, 500, 500, 500, 500, 500, 500, 500, 500, 500, 278, 278, 549, 549, 549, 444,
    549, 722, 667, 722, 612, 611, 763, 603, 722, 333, 631, 722, 686, 889, 722, 722,
    768, 741, 556, 592, 611, 690, 439, 768, 645, 795, 611, 333, 863, 333, 658, 500,
    500, 631, 549, 549, 494, 439, 521, 411, 603, 329, 603, 549, 549, 576, 521, 549,
    549, 521, 549, 603, 439, 576, 713, 686, 493, 686, 494, 480, 200, 480, 549,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    750, 620, 247, 549, 167, 713, 500, 753, 753, 753, 753,1042, 987, 603, 987, 603,
    400, 549, 411, 549, 549, 713, 494, 460, 549, 549, 549, 549,1000, 603,1000, 658,
    823, 686, 795, 987, 768, 768, 823, 768, 768, 713, 713, 713, 713, 713, 713, 713,
    768, 713, 790, 790, 890, 823, 549, 250, 713, 603, 603,1042, 987, 603, 987, 603,
    494, 329, 790, 790, 786, 713, 384, 384, 384, 384, 384, 384, 494, 494, 494, 494,
      0, 329, 274, 686, 686, 686, 384, 384, 384, 384, 384, 384, 494, 494, 494,   0,
};

static const uint16_t STD14_W_ZAPF[256] = {
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
    278, 974, 961, 974, 980, 719, 789, 790, 791, 690, 960, 939, 549, 855, 911, 933,
    911, 945, 974, 755, 846, 762, 761, 571, 677, 763, 760, 759, 754, 494, 552, 537,
    577, 692, 786, 788, 788, 790, 793, 794, 816, 823, 789, 841, 823, 833, 816, 831,
    923, 744, 723, 749, 790, 792, 695, 776, 768, 792, 759, 707, 708, 682, 701, 826,
    815, 789, 789, 707, 687, 696, 689, 786, 787, 713, 791, 785, 791, 873, 761, 762,
    762, 759, 759, 892, 892, 788, 784, 438, 138, 277, 415, 392, 392, 668, 668,   0,
    390, 390, 317, 317, 276, 276, 509, 509, 410, 410, 234, 234, 334, 334,   0,   0,
      0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,   0,
      0, 732, 544, 544, 910, 667, 760, 760, 776, 595, 694, 626, 788, 788, 788, 788,
    788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788,
    788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788, 788,
    788, 788, 788, 788, 894, 838,1016, 458, 748, 924, 748, 918, 927, 928, 928, 834,
    873, 828, 924, 924, 917, 930, 931, 463, 883, 836, 836, 867, 867, 696, 696, 874,
      0, 874, 760, 946, 771, 865, 771, 888, 967, 888, 831, 873, 927, 970, 918,   0,
};

static int std14_contiene_ci(const char *s, const char *sub) {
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

int fuente_std14_indice(const char *base_font) {
    if (!base_font) return -1;
    const char *p = strchr(base_font, '+');
    const char *s = p ? p + 1 : base_font;
    if (std14_contiene_ci(s, "symbol")) return STD14_SYMBOL;
    if (std14_contiene_ci(s, "zapfdingbats") || std14_contiene_ci(s, "dingbats"))
        return STD14_ZAPF;
    int bold = std14_contiene_ci(s, "bold") || std14_contiene_ci(s, "black") ||
               std14_contiene_ci(s, "heavy") || std14_contiene_ci(s, "demi");
    int ital = std14_contiene_ci(s, "italic") || std14_contiene_ci(s, "oblique") ||
               std14_contiene_ci(s, "slant");
    if (std14_contiene_ci(s, "courier")) {
        if (bold && ital) return STD14_COURIER_BO;
        if (bold) return STD14_COURIER_B;
        if (ital) return STD14_COURIER_O;
        return STD14_COURIER;
    }
    if (std14_contiene_ci(s, "times")) {
        if (bold && ital) return STD14_TIMES_BI;
        if (bold) return STD14_TIMES_B;
        if (ital) return STD14_TIMES_I;
        return STD14_TIMES_R;
    }
    if (std14_contiene_ci(s, "helvetica") || std14_contiene_ci(s, "arial")) {
        if (bold && ital) return STD14_HELV_BO;
        if (bold) return STD14_HELV_B;
        if (ital) return STD14_HELV_O;
        return STD14_HELV;
    }
    return -1;
}

static int unicode_a_winansi_cod(int u) {
    if (u >= 0x20 && u <= 0x7E) return u;
    if (u >= 0xA0 && u <= 0xFF) return u;
    switch (u) {
        case 0x20AC: return 0x80;
        case 0x201A: return 0x82;
        case 0x0192: return 0x83;
        case 0x201E: return 0x84;
        case 0x2026: return 0x85;
        case 0x2020: return 0x86;
        case 0x2021: return 0x87;
        case 0x02C6: return 0x88;
        case 0x2030: return 0x89;
        case 0x0160: return 0x8A;
        case 0x2039: return 0x8B;
        case 0x0152: return 0x8C;
        case 0x017D: return 0x8E;
        case 0x2018: return 0x91;
        case 0x2019: return 0x92;
        case 0x201C: return 0x93;
        case 0x201D: return 0x94;
        case 0x2022: return 0x95;
        case 0x2013: return 0x96;
        case 0x2014: return 0x97;
        case 0x02DC: return 0x98;
        case 0x2122: return 0x99;
        case 0x0161: return 0x9A;
        case 0x203A: return 0x9B;
        case 0x0153: return 0x9C;
        case 0x017E: return 0x9E;
        case 0x0178: return 0x9F;
        default: return -1;
    }
}

double fuente_std14_ancho(int std14_idx, int codigo, int unicode) {
    if (std14_idx < 0) return -1.0;
    if (std14_idx >= STD14_COURIER && std14_idx <= STD14_COURIER_BO)
        return (codigo >= 32 || unicode >= 32) ? 0.6 : -1.0;
    if (std14_idx == STD14_SYMBOL) {
        if (codigo >= 0 && codigo < 256 && STD14_W_SYMBOL[codigo] > 0)
            return (double)STD14_W_SYMBOL[codigo] / 1000.0;
        return -1.0;
    }
    if (std14_idx == STD14_ZAPF) {
        if (codigo >= 0 && codigo < 256 && STD14_W_ZAPF[codigo] > 0)
            return (double)STD14_W_ZAPF[codigo] / 1000.0;
        return -1.0;
    }
    const uint16_t *tab = NULL;
    switch (std14_idx) {
        case STD14_HELV:
        case STD14_HELV_O:    tab = STD14_W_HELV; break;
        case STD14_HELV_B:
        case STD14_HELV_BO:   tab = STD14_W_HELV_B; break;
        case STD14_TIMES_R:   tab = STD14_W_TIMES_R; break;
        case STD14_TIMES_B:   tab = STD14_W_TIMES_B; break;
        case STD14_TIMES_I:   tab = STD14_W_TIMES_I; break;
        case STD14_TIMES_BI:  tab = STD14_W_TIMES_BI; break;
        default: return -1.0;
    }
    // Ligaduras fi (U+FB01) y fl (U+FB02) no están en WinAnsiEncoding: usar
    // anchos exactos AFM de Adobe antes de caer a tab[codigo].
    if (unicode == 0xFB01 || unicode == 0xFB02) {
        switch (std14_idx) {
            case STD14_HELV:
            case STD14_HELV_O:   return 0.500;
            case STD14_HELV_B:
            case STD14_HELV_BO:  return 0.611;
            case STD14_TIMES_R:
            case STD14_TIMES_B:
            case STD14_TIMES_BI: return 0.556;
            case STD14_TIMES_I:  return 0.500;
            default: break;
        }
    }
    int wa = unicode_a_winansi_cod(unicode);
    if (wa >= 0 && tab[wa] > 0) return (double)tab[wa] / 1000.0;
    if (codigo >= 0 && codigo < 256 && tab[codigo] > 0)
        return (double)tab[codigo] / 1000.0;
    return -1.0;
}

// ------------------------------------------------------------------ pruebas

#ifdef ANACLETO_PRUEBAS

static void pon_u16(uint8_t *p, unsigned v) {
    p[0] = (uint8_t)(v >> 8);
    p[1] = (uint8_t)v;
}

size_t fuente_prueba_segmentos_max(void) {
    return GLIFO_SEGMENTOS_MAX;
}

long fuente_prueba_operaciones_max(void) {
    return T2_OPERACIONES_MAX;
}

int fuente_prueba_aplanar(Punto p0, Punto c1, Punto c2, Punto p3, double tol, RutaGlifo *r) {
    if (!r) return -1;
    glifo_inicia(r);
    if (aplanar_curva(r, p0, c1, c2, p3, tol, 0) != 0) {
        glifo_libre(r);
        return -1;
    }
    return (int)r->n;
}

int fuente_prueba_t2(const uint8_t *datos, size_t n) {
    if (!datos) return -1;
    RutaGlifo r;
    glifo_inicia(&r);
    T2 t;
    memset(&t, 0, sizeof t);
    t.r = &r;  // sin fuente: `datos` no debe llevar callsubr ni callgsubr
    int res = t2_ejecuta(&t, datos, datos + n);
    glifo_libre(&r);
    return res;
}

int fuente_prueba_compuesto(int niveles, int hijos, int puntos, size_t *segmentos) {
    if (segmentos) *segmentos = 0;
    if (niveles < 1 || niveles > 32 || hijos < 1 || hijos > 100 || puntos < 0 || puntos > 100)
        return -1;
    int nglifos = niveles + 2;
    size_t compuesto = 10 + (size_t)hijos * 6;  // cabecera + banderas, gid y 2 argumentos
    size_t simple = puntos >= 3 ? 14 + (size_t)puntos * 5 : 0;
    if (simple & 1) simple++;  // loca corta: desplazamientos pares
    size_t total = (size_t)niveles * compuesto + simple;
    if (total / 2 > 0xFFFF) return -1;
    uint8_t *glyf = (uint8_t *)calloc(1, total);
    uint8_t *loca = (uint8_t *)calloc((size_t)nglifos + 1, 2);
    if (!glyf || !loca) {
        free(glyf);
        free(loca);
        return -1;
    }
    size_t pos = 0;
    for (int k = 1; k <= niveles; k++) {
        uint8_t *g = glyf + pos;
        pon_u16(g, 0xFFFF);  // ncontornos = -1: compuesto
        for (int j = 0; j < hijos; j++) {
            uint8_t *c = g + 10 + (size_t)j * 6;
            pon_u16(c, j + 1 < hijos ? 0x0020 : 0);  // más componentes
            pon_u16(c + 2, (unsigned)(k + 1));       // gid referenciado
            pon_u16(c + 4, 0);                        // dx, dy
        }
        pos += compuesto;
    }
    if (simple > 0) {
        uint8_t *g = glyf + pos;
        pon_u16(g, 1);  // un contorno
        pon_u16(g + 10, (unsigned)(puntos - 1));
        for (int q = 0; q < puntos; q++) g[14 + q] = 0x01;  // en curva, deltas de 16 bits (cero)
    }
    pon_u16(loca, 0);
    pon_u16(loca + 2, 0);  // glifo 0 vacío: el 1 empieza en 0
    for (int k = 2; k <= niveles + 1; k++)
        pon_u16(loca + (size_t)k * 2, (unsigned)((size_t)(k - 1) * compuesto / 2));
    pon_u16(loca + (size_t)nglifos * 2, (unsigned)(total / 2));

    Fuente *f = (Fuente *)calloc(1, sizeof *f);
    if (!f) {
        free(glyf);
        free(loca);
        return -1;
    }
    f->upem = 1000;
    f->num_glifos = nglifos;
    f->loca = loca;
    f->glyf = glyf;
    f->glyf_fin = glyf + total;
    RutaGlifo r;
    glifo_inicia(&r);
    int componentes = GLIFO_COMPONENTES_MAX;
    int res = ttf_contorno(f, 1, &r, 0, &componentes);
    if (segmentos) *segmentos = r.n;
    glifo_libre(&r);
    fuente_libre(f);
    free(glyf);
    free(loca);
    return res;
}

#endif  // ANACLETO_PRUEBAS

