// Fuentes y glifos de Anacleto: TrueType/OpenType incrustadas, las 14 fuentes
// estándar de PDF y las codificaciones Latinas.
//
// Ataca al abismo: 1,4 M de rótulos en Helvetica sin incrustar. El ancho sale de
// una tabla de 1000 unidades por em y el dibujo de una única fuente sustituida
// del sistema, compartida entre las Fuente equivalentes; la única memoria por
// glifo es la caché acotada de contornos aplanados, indexada por una tabla hash
// abierta. El resto de monstruos no lleva texto: aquí no se trabaja por píxel.
//
// Lo que no hace, y por qué: fuentes Type1 (FontFile), CFF CID-keyed con
// FDArray/FDSelect, acentos por seac y variaciones de fuente (CFF2). Son casos
// que ningún monstruo de la arena usa; se documentan en vez de ocultarse.

#include "fuente.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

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
} Cff;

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

enum { TIPO_TTF = 1, TIPO_ESTANDAR14 };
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
    const uint8_t *cmap12, *cmap12_fin;

    Cff cff;

    // 14 estándar
    int familia;
    int estilo;  // 0 normal, 1 negrita, 2 cursiva, 3 ambas
    Fuente *sustituta;
    uint8_t *datos_sustituta;  // solo si no hubo hueco para compartirla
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

static int ttf_carga_tablas(Fuente *f) {
    if (f->n < 12) return -1;
    uint32_t base = 0;
    if (f->n >= 16 && memcmp(f->datos, "ttcf", 4) == 0) {
        uint32_t ncaras = u32(f->datos + 8);
        if (ncaras == 0) return -1;
        base = u32(f->datos + 12);
        if ((size_t)base + 12 > f->n) return -1;
    }
    f->base = base;
    uint32_t version = u32(f->datos + base);
    if (version != 0x00010000u && version != 0x74727565u && version != 0x4F54544Fu) return -1;
    int ntablas = u16(f->datos + base + 4);
    if (ntablas <= 0 || ntablas > TTF_MAX_TABLAS) return -1;
    if ((size_t)base + 12 + (size_t)ntablas * 16 > f->n) return -1;
    f->ntablas = ntablas;
    for (int k = 0; k < ntablas; k++) {
        const uint8_t *p = f->datos + base + 12 + (size_t)k * 16;
        f->tablas[k].etiqueta = u32(p);
        f->tablas[k].offset = u32(p + 8);
        f->tablas[k].largo = u32(p + 12);
        if ((size_t)f->tablas[k].offset > f->n ||
            (size_t)f->tablas[k].largo > f->n - f->tablas[k].offset)
            return -1;
    }
    return 0;
}

static int cff_prepara(Fuente *f, const TablaTTF *tabla);  // más abajo

static int ttf_cmap_prepara(Fuente *f) {
    const TablaTTF *t = ttf_tabla(f, "cmap");
    if (!t || t->largo < 4) return -1;
    const uint8_t *c = f->datos + t->offset;
    const uint8_t *fin = c + t->largo;
    int nrec = u16(c + 2);
    if ((size_t)(fin - c) < 4 + (size_t)nrec * 8) return -1;
    int mejor4 = -1, mejor12 = -1;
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
            int puntos = 50;
            if (pid == 3 && eid == 1) puntos += 20;
            else if (pid == 0) puntos += 10;
            else if (pid == 1 && eid == 0) puntos += 5;
            if (puntos > mejor4) {
                mejor4 = puntos;
                f->cmap4 = sub;
                f->cmap4_fin = sub + largo;
            }
        }
    }
    return (f->cmap4 || f->cmap12) ? 0 : -1;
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
    if (!hmtx || f->num_hmetrics <= 0 || (size_t)f->num_hmetrics * 4 > hmtx->largo)
        return -1;
    f->hmtx = f->datos + hmtx->offset;

    const TablaTTF *loca = ttf_tabla(f, "loca");
    const TablaTTF *glyf = ttf_tabla(f, "glyf");
    if (loca && glyf) {
        size_t necesario = (size_t)(f->num_glifos + 1) * (f->loca_larga ? 4 : 2);
        if (loca->largo < necesario || glyf->largo == 0) return -1;
        f->loca = f->datos + loca->offset;
        f->glyf = f->datos + glyf->offset;
        f->glyf_fin = f->glyf + glyf->largo;
    } else {
        const TablaTTF *cff = ttf_tabla(f, "CFF ");
        if (!cff) return -1;  // sin contornos: no sirve
        if (cff_prepara(f, cff) != 0) return -1;
    }
    return ttf_cmap_prepara(f);
}

static uint32_t ttf_loca(const Fuente *f, int gid) {
    if (!f->loca || gid < 0 || gid > f->num_glifos) return 0;
    if (f->loca_larga) return u32(f->loca + (size_t)gid * 4);
    return (uint32_t)u16(f->loca + (size_t)gid * 2) * 2;
}

static int ttf_glifo_por_unicode(const Fuente *f, int u) {
    if (u < 0) return 0;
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
                uint32_t r = gid + ((uint32_t)u - ini);
                return r < (uint32_t)f->num_glifos ? (int)r : 0;
            }
        }
    }
    if (f->cmap4 && u <= 0xFFFF) {
        const uint8_t *s = f->cmap4;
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
            if (pos + 2 > (size_t)(f->cmap4_fin - s)) return 0;
            gid = u16(s + pos);
            if (gid != 0) gid = (gid + d) & 0xFFFF;
        }
        return (gid > 0 && gid < f->num_glifos) ? gid : 0;
    }
    return 0;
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
} CffDict;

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

static void cff_dict(const uint8_t *p, const uint8_t *fin, CffDict *d) {
    double pila[48];
    int n = 0;
    while (p < fin) {
        int b = *p++;
        if (b <= 21) {
            switch (b) {
                case 12:  // operador de dos bytes: todos se ignoran aquí
                    if (p >= fin) return;
                    p++;
                    break;
                case 17:  // CharStrings
                    if (n >= 1) d->charstrings = (uint32_t)pila[n - 1];
                    break;
                case 18:  // Private [tamaño desplazamiento]
                    if (n >= 2) {
                        d->privado_tam = (uint32_t)pila[n - 2];
                        d->privado_off = (uint32_t)pila[n - 1];
                    }
                    break;
                case 19:  // Subrs (dentro del DICT privado)
                    if (n >= 1) d->subrs_locales = (uint32_t)pila[n - 1];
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
            // número real: se descarta (solo aparece en valores que aquí no se usan)
            int listo = 0;
            while (p < fin && !listo) {
                int byte = *p++;
                if ((byte >> 4) == 15 || (byte & 15) == 15) listo = 1;
            }
            if (n < 48) pila[n++] = 0;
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
    (void)cff_index(&p, fin, &datos, &offs, &tam);  // String INDEX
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

    if (d.privado_tam > 0) {
        if ((uint64_t)d.privado_off + d.privado_tam > (uint64_t)(fin - c)) return -1;
        const uint8_t *priv = c + d.privado_off;
        CffDict pd;
        memset(&pd, 0, sizeof pd);
        cff_dict(priv, priv + d.privado_tam, &pd);
        if (pd.subrs_locales > 0) {
            if ((uint64_t)d.privado_off + pd.subrs_locales >= (uint64_t)(fin - c)) return -1;
            p = priv + pd.subrs_locales;
            f->cff.nsubrs =
                cff_index(&p, fin, &f->cff.subrs, &f->cff.subrs_off, &f->cff.subrs_tam);
        }
    }
    return 0;
}

// ------------------------------------------------------------------ charstrings tipo 2

typedef struct {
    Fuente *f;
    RutaGlifo *r;
    double pila[48];
    int n;
    Punto actual;
    int ancho_visto;  // el primer operando de ancho ya se descartó
    int nhints;
    int prof;
    long operaciones;  // bytecodes ejecutados, subrutinas incluidas
} T2;

static int t2_linea(T2 *t, double dx, double dy) {
    t->actual.x += dx;
    t->actual.y += dy;
    return glifo_linea(t->r, t->actual);
}

static int t2_curva(T2 *t, double dx1, double dy1, double dx2, double dy2, double dx3,
                    double dy3) {
    Punto c1 = {t->actual.x + dx1, t->actual.y + dy1};
    Punto c2 = {c1.x + dx2, c1.y + dy2};
    Punto p = {c2.x + dx3, c2.y + dy3};
    if (glifo_curva(t->r, c1, c2, p) != 0) return -1;
    t->actual = p;
    return 0;
}

static int t2_mover(T2 *t) {
    if (t->r->n > 0) {
        GlifoTipo ultimo = t->r->segmentos[t->r->n - 1].tipo;
        if (ultimo != GLIFO_MOVER && ultimo != GLIFO_CERRAR)
            if (glifo_cerrar(t->r) != 0) return -1;
    }
    return glifo_mover(t->r, t->actual);
}

// Descarta el ancho si está presente: es el primer operando cuando sobran
// argumentos para el operador.
static void t2_ancho(T2 *t, int esperados) {
    if (t->ancho_visto) return;
    if (t->n > esperados) {
        memmove(t->pila, t->pila + (t->n - esperados),
                (size_t)esperados * sizeof t->pila[0]);
        t->n = esperados;
    }
    t->ancho_visto = 1;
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
                if (!t->ancho_visto) {
                    if (t->n & 1) {
                        memmove(t->pila, t->pila + 1,
                                (size_t)(t->n - 1) * sizeof t->pila[0]);
                        t->n--;
                    }
                    t->ancho_visto = 1;
                }
                t->nhints += t->n / 2;
                t->n = 0;
                break;
            case 19:  // hintmask
            case 20:  // cntrmask
                if (!t->ancho_visto) {
                    if (t->n & 1) {
                        memmove(t->pila, t->pila + 1,
                                (size_t)(t->n - 1) * sizeof t->pila[0]);
                        t->n--;
                    }
                    t->ancho_visto = 1;
                }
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
                if (t->n >= 2) {
                    t->actual.x += t->pila[t->n - 2];
                    t->actual.y += t->pila[t->n - 1];
                }
                t->n = 0;
                if (t2_mover(t) != 0) return -1;
                break;
            case 22:  // hmoveto
                t2_ancho(t, 1);
                if (t->n >= 1) t->actual.x += t->pila[t->n - 1];
                t->n = 0;
                if (t2_mover(t) != 0) return -1;
                break;
            case 4:  // vmoveto
                t2_ancho(t, 1);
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
                    datos = t->f->cff.subrs;
                    offs = t->f->cff.subrs_off;
                    tam = t->f->cff.subrs_tam;
                    cuenta = t->f->cff.nsubrs;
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
                break;
            }
            case 11:  // return
                return 0;
            case 14:  // endchar
                if (!t->ancho_visto) {
                    if (t->n == 1 || t->n == 5) {
                        memmove(t->pila, t->pila + 1,
                                (size_t)(t->n - 1) * sizeof t->pila[0]);
                        t->n--;
                    }
                    t->ancho_visto = 1;
                }
                t->n = 0;
                if (t->r->n > 0 && t->r->segmentos[t->r->n - 1].tipo != GLIFO_CERRAR)
                    if (glifo_cerrar(t->r) != 0) return -1;
                return 0;
            case 12: {  // escape
                if (p >= fin) return -1;
                int b2 = *p++;
                switch (b2) {
                    case 34:  // hflex
                        if (t->n >= 7) {
                            const double *a = t->pila;
                            if (t2_curva(t, a[0], 0, a[1], a[2], a[3], 0) != 0 ||
                                t2_curva(t, a[4], 0, a[5], -a[2], a[6], 0) != 0)
                                return -1;
                        }
                        t->n = 0;
                        break;
                    case 35:  // flex
                        if (t->n >= 13) {
                            const double *a = t->pila;
                            if (t2_curva(t, a[0], a[1], a[2], a[3], a[4], a[5]) != 0 ||
                                t2_curva(t, a[6], a[7], a[8], a[9], a[10], a[11]) != 0)
                                return -1;
                        }
                        t->n = 0;
                        break;
                    case 36:  // hflex1
                        if (t->n >= 9) {
                            const double *a = t->pila;
                            if (t2_curva(t, a[0], a[1], a[2], a[3], a[4], 0) != 0 ||
                                t2_curva(t, a[5], 0, a[6], a[7], a[8],
                                         -(a[1] + a[3] + a[7])) != 0)
                                return -1;
                        }
                        t->n = 0;
                        break;
                    case 37: {  // flex1
                        if (t->n >= 11) {
                            const double *a = t->pila;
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
    t.r = r;
    return t2_ejecuta(&t, p, fin);
}

// ------------------------------------------------------------------ 14 estándar

static uint8_t *leer_fichero(const char *ruta, size_t *n) {
    FILE *f = fopen(ruta, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long tam = ftell(f);
    if (tam <= 0 || tam > 512L * 1024 * 1024) {
        fclose(f);
        return NULL;
    }
    if (fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *datos = (uint8_t *)malloc((size_t)tam);
    if (!datos) {
        fclose(f);
        return NULL;
    }
    if (fread(datos, 1, (size_t)tam, f) != (size_t)tam) {
        free(datos);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *n = (size_t)tam;
    return datos;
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
    int usos;
    Fuente *fuente;
    uint8_t *datos;
};

#define SUSTITUTAS_COMPARTIDAS 20  // 5 familias × 4 estilos

static SustitutaCompartida sustitutas[SUSTITUTAS_COMPARTIDAS];

// Intenta cargar una fuente del sistema para poder dibujar los glifos. Es
// best-effort: sin ella todo sigue funcionando con cajas del ancho correcto.
static void carga_sustituta(Fuente *f) {
    for (int k = 0; k < SUSTITUTAS_COMPARTIDAS; k++) {
        SustitutaCompartida *c = &sustitutas[k];
        if (c->usos > 0 && c->familia == f->familia && c->estilo == f->estilo) {
            c->usos++;
            f->sustituta = c->fuente;
            f->compartida = c;
            return;
        }
    }
    const char *candidatas[8];
    int k = 0;
    const char *mac = sustituta_mac(f->familia, f->estilo);
    if (mac) candidatas[k++] = mac;
    switch (f->familia) {
        case FAM_HELVETICA:
            candidatas[k++] = "/System/Library/Fonts/Helvetica.ttc";
            candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationSans-Regular.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/freefont/FreeSans.ttf";
            break;
        case FAM_TIMES:
            candidatas[k++] = "/System/Library/Fonts/Times.ttc";
            candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationSerif-Regular.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSerif.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/freefont/FreeSerif.ttf";
            break;
        case FAM_COURIER:
            candidatas[k++] = "/System/Library/Fonts/Courier.ttc";
            candidatas[k++] = "/usr/share/fonts/truetype/liberation/LiberationMono-Regular.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf";
            candidatas[k++] = "/usr/share/fonts/truetype/freefont/FreeMono.ttf";
            break;
        case FAM_SYMBOL:
            candidatas[k++] = "/System/Library/Fonts/Symbol.ttf";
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
        uint8_t *datos = leer_fichero(candidatas[i], &n);
        if (!datos) continue;
        Fuente *s = fuente_ttf(datos, n);
        if (!s) {
            free(datos);
            continue;
        }
        f->sustituta = s;
        for (int h = 0; h < SUSTITUTAS_COMPARTIDAS; h++) {
            SustitutaCompartida *c = &sustitutas[h];
            if (c->usos > 0) continue;
            c->familia = f->familia;
            c->estilo = f->estilo;
            c->usos = 1;
            c->fuente = s;
            c->datos = datos;
            f->compartida = c;
            return;
        }
        f->datos_sustituta = datos;  // sin hueco (no debería pasar): en privado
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
            free(c->datos);
            c->fuente = NULL;
            c->datos = NULL;
            c->familia = -1;
            c->estilo = -1;
        }
        return;
    }
    if (f->sustituta) fuente_libre(f->sustituta);
    f->sustituta = NULL;
    free(f->datos_sustituta);
    f->datos_sustituta = NULL;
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

int codificacion_a_unicode(const char *nombre, int codigo) {
    if (!nombre || codigo < 0 || codigo > 255) return -1;
    const uint16_t *tabla = NULL;
    if (strcmp(nombre, "WinAnsiEncoding") == 0) tabla = tabla_winansi;
    else if (strcmp(nombre, "MacRomanEncoding") == 0) tabla = tabla_macroman;
    else if (strcmp(nombre, "StandardEncoding") == 0) tabla = tabla_standard;
    else return -1;
    return tabla[codigo] ? tabla[codigo] : -1;
}

// ------------------------------------------------------------------ API

Fuente *fuente_ttf(const uint8_t *datos, size_t n) {
    if (!datos || n < 12) return NULL;
    Fuente *f = (Fuente *)calloc(1, sizeof *f);
    if (!f) return NULL;
    f->datos = datos;
    f->n = n;
    f->tipo = TIPO_TTF;
    if (ttf_carga_tablas(f) != 0 || ttf_prepara(f) != 0) {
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

void fuente_libre(Fuente *f) {
    if (!f) return;
    suelta_sustituta(f);
    glifo_libre(&f->trabajo);
    free(f->ttf_banderas);
    free(f->ttf_puntos);
    free(f->ttf_curva);
    for (int k = 0; k < CACHE_ENTRADAS; k++) glifo_libre(&f->cache[k].ruta);
    free(f);
}

double fuente_avance(Fuente *f, int unicode) {
    if (!f) return 0;
    if (f->tipo == TIPO_TTF) {
        int gid = ttf_glifo_por_unicode(f, unicode);
        if (gid <= 0) return 0;
        return f->upem > 0 ? (double)ttf_avance_gid(f, gid) / f->upem : 0;
    }
    int ancho = ancho_estandar(f->familia, unicode);
    if (ancho >= 0) return ancho / 1000.0;
    if (f->sustituta) return fuente_avance(f->sustituta, unicode);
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
    } else {
        int dibujado = f->sustituta ? glifo_carga(f->sustituta, unicode, salida, NULL) : 0;
        if (dibujado < 0) return -1;
        if (dibujado == 0) {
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

