// Patrones de mosaico anidados: recorrido de celdas, recorte por /BBox y color
// medio recursivo para las celdas menores que un píxel.
//
// Ataca `babel`: 42 niveles de patrones de mosaico, 10×10 celdas por nivel y dos
// variantes por nivel. Recorrer las 10^84 celdas no es viable; lo que sostiene el
// caso es el recorte rápido a la región pedida, el corte cuando el periodo de la
// celda mide menos que un píxel (la región se rellena con el color medio), la
// memoria de colores medios por patrón y escala y el presupuesto de celdas por
// pintado, que acota el trabajo total aunque cada nivel cambie la matriz.
#include "patron.h"

#define PATRON_MAX_PROFUNDIDAD 4096
#define PATRON_CACHE_MINIMA 256
#define PATRON_CACHE_MAXIMA (1u << 20)
// Debajo de 0,6 px de periodo la celda ya no se distingue de su promedio: se
// rellena la región con el color medio en vez de recorrer el mosaico. El umbral
// viene de medir/referencia.py (ver CREDITOS.md).
#define PATRON_UMBRAL_CELDA 0.6
// Tope de seguridad: una región absurda no puede colgar el lector recorriendo
// celdas. Por encima se usa el color medio, que a esa densidad es lo correcto.
#define PATRON_MAX_CELDAS 67108864.0  // 2^26
// Presupuesto de celdas de un pintado completo. Se comparte entre todos los
// niveles anidados y solo se recarga al empezar uno nuevo: con matrices que
// cambian un poco en cada nivel (escala ×0,99) el corte de ciclos no dispara,
// pero el trabajo total sí queda acotado. Al agotarse, la región que no cabe se
// resume con su color medio (o se abandona si no hay callback de color).
#define PATRON_PRESUPUESTO_CELDAS 16777216.0  // 2^24

// ------------------------------------------------------------------ estructuras

typedef struct {
    char *nombre;          // copia propia del nombre del recurso
    const Patron *patron;  // prestado: puede compartirse entre patrones
    double peso;           // fracción de área de la celda que cubre
} HijoPatron;

struct Patron {
    Rect bbox;
    double xstep, ystep;
    Matriz matriz;  // /Matrix: de espacio del patrón a espacio de usuario
    const uint8_t *contenido;
    size_t longitud;
    const void *recursos;
    Color fondo;
    HijoPatron *hijos;
    size_t nhijos, cap_hijos;
};

typedef struct {
    const Patron *p;
    Matriz m;
} MarcoPintura;

// Marco de la pila del color medio. `padre` enlaza con el marco que lo empujó:
// los hermanos que quedan debajo en la pila no son ancestros y no cuentan como
// ciclo.
typedef struct {
    const Patron *p;
    uint64_t clave;
    double peso_padre;
    double suma[4];  // contribución de los hijos ya resueltos, ponderada
    double pesos;    // suma de pesos de esos hijos
    size_t padre;
    size_t siguiente;  // próximo hijo por expandir
    int fase;          // 0: recién empujado, aún sin mirar; 1: expandiendo
} MarcoMedia;

typedef struct {
    const Patron *p;
    uint64_t clave;
    Color color;
    unsigned char usado;
} EntradaMedia;

struct PintorPatron {
    int max_profundidad;
    int profundidad;
    double presupuesto;        // celdas que quedan en el pintado en curso
    double presupuesto_total;  // con el que empieza cada pintado
    MarcoPintura *pila;
    MarcoMedia *pila_media;
    PintaColor cb_color;
    void *ctx_color;
    EntradaMedia *cache;
    size_t cap_cache, n_cache;
    size_t aciertos, fallos;
};

// ------------------------------------------------------------------ geometría

static int rect_con_area(Rect r) {
    return r.x0 < r.x1 && r.y0 < r.y1;
}

// Caja envolvente en dispositivo de una caja transformada.
static Rect bbox_transformada(Rect r, Matriz m) {
    const Punto esquinas[4] = {{r.x0, r.y0}, {r.x1, r.y0}, {r.x0, r.y1}, {r.x1, r.y1}};
    Rect s = rect_vacio();
    for (int k = 0; k < 4; k++) {
        Punto q = matriz_aplica(m, esquinas[k]);
        s = rect_union(s, (Rect){q.x, q.y, q.x, q.y});
    }
    return s;
}

static int matriz_inversa(Matriz m, Matriz *r) {
    double det = m.a * m.d - m.b * m.c;
    if (!isfinite(det) || fabs(det) < 1e-300) return 0;
    double inv = 1.0 / det;
    *r = (Matriz){m.d * inv, -m.b * inv, -m.c * inv, m.a * inv,
                  (m.c * m.f - m.d * m.e) * inv,
                  (m.b * m.e - m.a * m.f) * inv};
    return 1;
}

static int matriz_igual(Matriz a, Matriz b) {
    const double va[6] = {a.a, a.b, a.c, a.d, a.e, a.f};
    const double vb[6] = {b.a, b.b, b.c, b.d, b.e, b.f};
    for (int k = 0; k < 6; k++) {
        double escala = fabs(va[k]) + fabs(vb[k]) + 1.0;
        if (fabs(va[k] - vb[k]) > 1e-9 * escala) return 0;
    }
    return 1;
}

static float satura(double v) {
    return (float)(v < 0.0 ? 0.0 : v > 1.0 ? 1.0 : v);
}

// ------------------------------------------------------------------ construcción

Patron *patron_nuevo(void) {
    Patron *p = a_calloc(1, sizeof *p);
    if (!p) return NULL;
    p->bbox = (Rect){0.0, 0.0, 1.0, 1.0};
    p->xstep = 1.0;
    p->ystep = 1.0;
    p->matriz = matriz_identidad();
    return p;  // fondo transparente
}

void patron_libre(Patron *p) {
    if (!p) return;
    for (size_t k = 0; k < p->nhijos; k++) free(p->hijos[k].nombre);
    free(p->hijos);
    free(p);
}

void patron_bbox(Patron *p, Rect bbox) {
    if (p) p->bbox = bbox;
}

void patron_paso(Patron *p, double xstep, double ystep) {
    if (p) {
        p->xstep = xstep;
        p->ystep = ystep;
    }
}

void patron_matriz(Patron *p, Matriz m) {
    if (p) p->matriz = m;
}

void patron_contenido(Patron *p, const uint8_t *datos, size_t longitud) {
    if (p) {
        p->contenido = datos;
        p->longitud = longitud;
    }
}

void patron_recursos(Patron *p, const void *recursos) {
    if (p) p->recursos = recursos;
}

void patron_fondo(Patron *p, Color c) {
    if (p) p->fondo = c;
}

int patron_hijo(Patron *p, const char *nombre, const Patron *hijo, double peso) {
    if (!p || !nombre) return -1;
    for (size_t k = 0; k < p->nhijos; k++) {
        if (strcmp(p->hijos[k].nombre, nombre) == 0) {
            p->hijos[k].patron = hijo;
            p->hijos[k].peso = peso;
            return 0;
        }
    }
    if (p->nhijos == p->cap_hijos) {
        size_t nueva = p->cap_hijos ? p->cap_hijos * 2 : 4;
        HijoPatron *h = a_realloc(p->hijos, nueva * sizeof *h);
        if (!h) return -1;
        p->hijos = h;
        p->cap_hijos = nueva;
    }
    size_t n = strlen(nombre) + 1;
    char *copia = a_malloc(n);
    if (!copia) return -1;
    memcpy(copia, nombre, n);
    p->hijos[p->nhijos++] = (HijoPatron){copia, hijo, peso};
    return 0;
}

const Patron *patron_buscar_hijo(const Patron *p, const char *nombre) {
    if (!p || !nombre) return NULL;
    for (size_t k = 0; k < p->nhijos; k++) {
        if (strcmp(p->hijos[k].nombre, nombre) == 0) return p->hijos[k].patron;
    }
    return NULL;
}

// ------------------------------------------------------------------ consulta

Rect patron_bbox_de(const Patron *p) {
    return p ? p->bbox : (Rect){0.0, 0.0, 0.0, 0.0};
}

double patron_xstep_de(const Patron *p) {
    return p ? p->xstep : 0.0;
}

double patron_ystep_de(const Patron *p) {
    return p ? p->ystep : 0.0;
}

Matriz patron_matriz_de(const Patron *p) {
    return p ? p->matriz : matriz_identidad();
}

const uint8_t *patron_contenido_de(const Patron *p, size_t *longitud) {
    if (longitud) *longitud = p ? p->longitud : 0;
    return p ? p->contenido : NULL;
}

const void *patron_recursos_de(const Patron *p) {
    return p ? p->recursos : NULL;
}

Color patron_fondo_de(const Patron *p) {
    return p ? p->fondo : (Color){0.0f, 0.0f, 0.0f, 0.0f};
}

size_t patron_num_hijos(const Patron *p) {
    return p ? p->nhijos : 0;
}

const Patron *patron_hijo_en(const Patron *p, size_t i, const char **nombre, double *peso) {
    if (!p || i >= p->nhijos) return NULL;
    if (nombre) *nombre = p->hijos[i].nombre;
    if (peso) *peso = p->hijos[i].peso;
    return p->hijos[i].patron;
}

// ------------------------------------------------------------------ caché de colores medios

static uint64_t mezcla64(uint64_t x) {
    x ^= x >> 30;
    x *= 0xbf58476d1ce4e5b9ull;
    x ^= x >> 27;
    x *= 0x94d049bb133111ebull;
    x ^= x >> 31;
    return x;
}

static uint64_t bits_double(double v) {
    uint64_t u;
    memcpy(&u, &v, sizeof u);
    return u;
}

// Clave de la caché: patrón y parte lineal cuantizada de la matriz. La traslación
// no entra: el color medio de una celda (fondo + hijos ponderados) no depende de
// dónde se pinte, y así todas las celdas de un patrón a la misma escala comparten
// entrada. Se guardan los bits exactos porque las matrices de un mismo nivel se
// componen con la misma secuencia de operaciones y coinciden bit a bit.
static uint64_t clave_media(const Patron *p, Matriz m) {
    const uint64_t v[4] = {bits_double(m.a), bits_double(m.b), bits_double(m.c),
                          bits_double(m.d)};
    uint64_t h = 0xcbf29ce484222325ull ^ (uint64_t)(uintptr_t)p;
    for (int k = 0; k < 4; k++) {
        h ^= v[k];
        h *= 0x100000001b3ull;
    }
    return mezcla64(h);
}

static size_t cache_posicion(uint64_t clave, const Patron *p, size_t cap) {
    return (size_t)(mezcla64(clave ^ (uint64_t)(uintptr_t)p)) & (cap - 1);
}

static int cache_busca(PintorPatron *pp, const Patron *p, uint64_t clave, Color *c) {
    size_t pos = cache_posicion(clave, p, pp->cap_cache);
    for (size_t k = 0; k < pp->cap_cache; k++) {
        const EntradaMedia *e = &pp->cache[pos];
        if (!e->usado) return 0;
        if (e->p == p && e->clave == clave) {
            *c = e->color;
            return 1;
        }
        pos = (pos + 1) & (pp->cap_cache - 1);
    }
    return 0;
}

static void cache_guarda(PintorPatron *pp, const Patron *p, uint64_t clave, Color c) {
    // Si la clave ya está (valor provisional de un ciclo), se actualiza en vez de
    // duplicar: el valor definitivo debe sustituir al provisional.
    size_t pos = cache_posicion(clave, p, pp->cap_cache);
    while (pp->cache[pos].usado) {
        if (pp->cache[pos].p == p && pp->cache[pos].clave == clave) {
            pp->cache[pos].color = c;
            return;
        }
        pos = (pos + 1) & (pp->cap_cache - 1);
    }
    if ((pp->n_cache + 1) * 10 >= pp->cap_cache * 7) {
        // Caché acotada: al llegar al tope se deja de crecer, no se pierde nada.
        if (pp->cap_cache >= PATRON_CACHE_MAXIMA) return;
        size_t cap = pp->cap_cache * 2;
        EntradaMedia *nueva = a_calloc(cap, sizeof *nueva);
        if (!nueva) return;
        for (size_t k = 0; k < pp->cap_cache; k++) {
            const EntradaMedia *e = &pp->cache[k];
            if (!e->usado) continue;
            size_t hueco = cache_posicion(e->clave, e->p, cap);
            while (nueva[hueco].usado) hueco = (hueco + 1) & (cap - 1);
            nueva[hueco] = *e;
        }
        free(pp->cache);
        pp->cache = nueva;
        pp->cap_cache = cap;
        pos = cache_posicion(clave, p, pp->cap_cache);
        while (pp->cache[pos].usado) pos = (pos + 1) & (pp->cap_cache - 1);
    }
    pp->cache[pos] = (EntradaMedia){p, clave, c, 1};
    pp->n_cache++;
}

// ------------------------------------------------------------------ color medio

static void acumula_color(MarcoMedia *f, Color c, double peso) {
    f->suma[0] += peso * (double)c.r;
    f->suma[1] += peso * (double)c.g;
    f->suma[2] += peso * (double)c.b;
    f->suma[3] += peso * (double)c.a;
    f->pesos += peso;
}

// media(p) = fondo·(1−Σw) + Σ wᵢ·media(hijoᵢ), con Σw normalizada si pasa de 1.
static Color cierra_media(const MarcoMedia *f) {
    double peso = f->pesos;
    double suma[4] = {f->suma[0], f->suma[1], f->suma[2], f->suma[3]};
    if (peso > 1.0) {
        double inv = 1.0 / peso;
        for (int k = 0; k < 4; k++) suma[k] *= inv;
        peso = 1.0;
    }
    double resto = 1.0 - peso;
    Color c;
    c.r = satura((double)f->p->fondo.r * resto + suma[0]);
    c.g = satura((double)f->p->fondo.g * resto + suma[1]);
    c.b = satura((double)f->p->fondo.b * resto + suma[2]);
    c.a = satura((double)f->p->fondo.a * resto + suma[3]);
    return c;
}

// Recorrido en profundidad sin recursión: cada marco expande un hijo cada vez
// y se cierra cuando no le quedan; los hijos ya resueltos se acumulan en él.
//
// Causa del fallo: `pila_media` se dimensiona con el límite de anidamiento (un
// marco por nivel), pero antes se empujaban de golpe todos los hijos de cada
// marco. Con dos hijos por nivel, babel necesita 2·42+1 = 85 marcos para 42
// niveles, y el límite por defecto es 64: el recorrido se cortaba a medias y
// devolvía el fondo del patrón en vez de su color medio. Como el mismo número
// es el tope y el tamaño de la reserva, no hay margen para un marco de más:
// cualquier desajuste entre ambos sería una escritura fuera de la pila. Con un
// hijo cada vez, la pila nunca pasa de la profundidad lógica del anidamiento.
static Color media_recursiva(PintorPatron *pp, const Patron *raiz, Matriz m) {
    Color resultado = raiz->fondo;
    MarcoMedia *pila = pp->pila_media;
    size_t n = 0;
    pila[n++] = (MarcoMedia){raiz, clave_media(raiz, m), 1.0, {0, 0, 0, 0}, 0.0,
                            SIZE_MAX, 0, 0};
    while (n > 0) {
        MarcoMedia *f = &pila[n - 1];
        if (f->fase == 0) {
            Color c = {0.0f, 0.0f, 0.0f, 0.0f};
            if (cache_busca(pp, f->p, f->clave, &c)) {
                pp->aciertos++;
                n--;
                if (f->padre != SIZE_MAX) acumula_color(&pila[f->padre], c, f->peso_padre);
                else resultado = c;
                continue;
            }
            int corta = n >= (size_t)pp->max_profundidad;
            for (size_t k = f->padre; k != SIZE_MAX && !corta; k = pila[k].padre) {
                if (pila[k].p == f->p && pila[k].clave == f->clave) corta = 1;
            }
            if (corta) {  // ciclo o límite: se toma el fondo del patrón
                c = f->p->fondo;
                cache_guarda(pp, f->p, f->clave, c);
                pp->fallos++;
                n--;
                if (f->padre != SIZE_MAX) acumula_color(&pila[f->padre], c, f->peso_padre);
                else resultado = c;
                continue;
            }
            f->fase = 1;
        }
        const HijoPatron *h = NULL;
        while (f->siguiente < f->p->nhijos) {
            const HijoPatron *cand = &f->p->hijos[f->siguiente++];
            if (cand->patron && cand->peso > 0.0) {
                h = cand;
                break;
            }
        }
        if (h) {
            if (n >= (size_t)pp->max_profundidad) {
                acumula_color(f, h->patron->fondo, h->peso);
                continue;
            }
            size_t padre = n - 1;
            pila[n++] = (MarcoMedia){h->patron, clave_media(h->patron, m), h->peso,
                                    {0, 0, 0, 0}, 0.0, padre, 0, 0};
            continue;
        }
        Color c = cierra_media(f);
        cache_guarda(pp, f->p, f->clave, c);
        pp->fallos++;
        n--;
        if (f->padre != SIZE_MAX) acumula_color(&pila[f->padre], c, f->peso_padre);
        else resultado = c;
    }
    return resultado;
}

// ------------------------------------------------------------------ pintor

PintorPatron *pintor_patron_nuevo(int max_profundidad) {
    if (max_profundidad < 1) max_profundidad = 64;
    if (max_profundidad > PATRON_MAX_PROFUNDIDAD) max_profundidad = PATRON_MAX_PROFUNDIDAD;
    PintorPatron *pp = a_calloc(1, sizeof *pp);
    if (!pp) return NULL;
    pp->max_profundidad = max_profundidad;
    pp->presupuesto_total = PATRON_PRESUPUESTO_CELDAS;
    pp->presupuesto = pp->presupuesto_total;
    pp->cap_cache = PATRON_CACHE_MINIMA;
    pp->pila = a_calloc((size_t)max_profundidad, sizeof *pp->pila);
    pp->pila_media = a_calloc((size_t)max_profundidad, sizeof *pp->pila_media);
    pp->cache = a_calloc(pp->cap_cache, sizeof *pp->cache);
    if (!pp->pila || !pp->pila_media || !pp->cache) {
        pintor_patron_libre(pp);
        return NULL;
    }
    return pp;
}

void pintor_patron_libre(PintorPatron *pp) {
    if (!pp) return;
    free(pp->pila);
    free(pp->pila_media);
    free(pp->cache);
    free(pp);
}

void pintor_patron_color(PintorPatron *pp, PintaColor cb, void *ctx) {
    if (!pp) return;
    pp->cb_color = cb;
    pp->ctx_color = ctx;
}

void pintor_patron_presupuesto(PintorPatron *pp, double celdas) {
    if (!pp) return;
    if (!(celdas > 0.0) || !isfinite(celdas)) celdas = PATRON_PRESUPUESTO_CELDAS;
    pp->presupuesto_total = celdas;
    // Nunca se recarga a mitad de un pintado: el anidamiento gasta del mismo.
    if (pp->profundidad == 0) pp->presupuesto = celdas;
}

void pintor_patron_limpiar(PintorPatron *pp) {
    if (!pp) return;
    memset(pp->cache, 0, pp->cap_cache * sizeof *pp->cache);
    pp->n_cache = 0;
    pp->aciertos = 0;
    pp->fallos = 0;
    pp->presupuesto = pp->presupuesto_total;
}

void pintor_patron_estadisticas(const PintorPatron *pp, size_t *aciertos, size_t *fallos) {
    if (aciertos) *aciertos = pp ? pp->aciertos : 0;
    if (fallos) *fallos = pp ? pp->fallos : 0;
}

// Longitud en dispositivo del periodo de la celda. Si el paso es nulo se mide la
// /BBox, que es lo único que queda.
static double lado_celda(const Patron *p, Matriz m) {
    double lx = fabs(p->xstep) * hypot(m.a, m.b);
    double ly = fabs(p->ystep) * hypot(m.c, m.d);
    double lado = fmax(lx, ly);
    if (!(lado > 0.0)) {
        Rect b = bbox_transformada(p->bbox, m);
        lado = fmax(b.x1 - b.x0, b.y1 - b.y0);
    }
    return lado;
}

static void rellena_media(PintorPatron *pp, const Patron *p, Matriz m, Rect region) {
    Color c = media_recursiva(pp, p, m);
    pp->cb_color(pp->ctx_color, c, region);
}

Color patron_color_medio(PintorPatron *pp, const Patron *p, Matriz m) {
    if (!pp || !p) return (Color){0.0f, 0.0f, 0.0f, 0.0f};
    return media_recursiva(pp, p, m);
}

void patron_pintar(PintorPatron *pp, const Patron *p, Matriz m, Rect region,
                   PintaCelda cb, void *ctx) {
    if (!pp || !p || !cb || !rect_con_area(region) || !rect_con_area(p->bbox)) return;
    if (pp->profundidad >= pp->max_profundidad) return;

    // Un pintado nuevo (nada en la pila) recarga el presupuesto; el anidamiento
    // no: los niveles hijos gastan del mismo.
    if (pp->profundidad == 0) pp->presupuesto = pp->presupuesto_total;

    Matriz me = matriz_mul(m, p->matriz);
    Matriz inv;
    if (!matriz_inversa(me, &inv)) return;

    // Ciclo: el mismo patrón con la misma matriz ya está en la pila.
    for (int k = 0; k < pp->profundidad; k++) {
        if (pp->pila[k].p == p && matriz_igual(pp->pila[k].m, me)) return;
    }

    pp->pila[pp->profundidad++] = (MarcoPintura){p, me};

    double umbral = (p->nhijos > 0 && p->contenido) ? 3.5 : PATRON_UMBRAL_CELDA;
    if (lado_celda(p, me) < umbral) {
        // Celda demasiado pequeña (o con subpatrones subpíxel): resumen por color medio.
        if (pp->cb_color) rellena_media(pp, p, me, region);
        pp->profundidad--;
        return;
    }

    // Región pedida en espacio del patrón (caja envolvente: sobra, nunca falta).
    Rect rp = bbox_transformada(region, inv);
    double bx0 = fmin(p->bbox.x0, p->bbox.x1);
    double bx1 = fmax(p->bbox.x0, p->bbox.x1);
    double by0 = fmin(p->bbox.y0, p->bbox.y1);
    double by1 = fmax(p->bbox.y0, p->bbox.y1);
    double sx = fabs(p->xstep), sy = fabs(p->ystep);
    // Celdas solapadas (ISO 32000-1 §8.7.3.1): conservar la /BBox completa
    // cuando es algo mayor que el paso para no recortar lo que desborda en las
    // celdas vecinas; solo acotar si es absurdamente mayor (mosaico_inmenso).
    if (sx > 1e-12 && bx1 - bx0 > 8.0 * sx) bx1 = bx0 + 8.0 * sx;
    if (sy > 1e-12 && by1 - by0 > 8.0 * sy) by1 = by0 + 8.0 * sy;

    double imin_d, imax_d, jmin_d, jmax_d;
    if (sx > 1e-12) {
        imin_d = ceil((rp.x0 - bx1) / sx);
        imax_d = floor((rp.x1 - bx0) / sx);
    } else {
        imin_d = 0.0;
        imax_d = 0.0;
    }
    if (sy > 1e-12) {
        jmin_d = ceil((rp.y0 - by1) / sy);
        jmax_d = floor((rp.y1 - by0) / sy);
    } else {
        jmin_d = 0.0;
        jmax_d = 0.0;
    }
    if (!(imin_d <= imax_d) || !(jmin_d <= jmax_d)) {
        pp->profundidad--;
        return;
    }

    const double nceldas = (imax_d - imin_d + 1.0) * (jmax_d - jmin_d + 1.0);
    if (!(nceldas <= PATRON_MAX_CELDAS)) {
        if (pp->cb_color) rellena_media(pp, p, me, region);
        pp->profundidad--;
        return;
    }
    // Presupuesto del pintado: si esta llamada no cabe entera, se resume la
    // región con el color medio en vez de pintar solo una parte; sin callback
    // de color se abandona.
    if (!(nceldas <= pp->presupuesto)) {
        if (pp->cb_color) rellena_media(pp, p, me, region);
        pp->profundidad--;
        return;
    }
    pp->presupuesto -= nceldas;

    const double LIMITE = 4611686018427387904.0;  // 2^62: deja sitio a i+1
    // El cast de double a int64_t solo está definido dentro de rango. Se acotan
    // los dos extremos de cada intervalo (no solo el que mira el bucle): con un
    // zoom absurdo, un extremo sin acotar se convierte en un índice indefinido
    // que el bucle interpretaría como gigante.
    if (imin_d < -LIMITE) imin_d = -LIMITE;
    if (imin_d > LIMITE) imin_d = LIMITE;
    if (imax_d < -LIMITE) imax_d = -LIMITE;
    if (imax_d > LIMITE) imax_d = LIMITE;
    if (jmin_d < -LIMITE) jmin_d = -LIMITE;
    if (jmin_d > LIMITE) jmin_d = LIMITE;
    if (jmax_d < -LIMITE) jmax_d = -LIMITE;
    if (jmax_d > LIMITE) jmax_d = LIMITE;
    if (!(imin_d <= imax_d) || !(jmin_d <= jmax_d)) {  // el recorte dejó el rango al revés
        pp->profundidad--;
        return;
    }
    const int64_t imin = (int64_t)imin_d, imax = (int64_t)imax_d;
    const int64_t jmin = (int64_t)jmin_d, jmax = (int64_t)jmax_d;

    // La caja de la celda (0,0) sirve para todas: las demás son traslaciones.
    const Rect celda0 = bbox_transformada((Rect){bx0, by0, bx1, by1}, me);
    for (int64_t j = jmin; j <= jmax; j++) {
        const double ty = (double)j * sy;
        const double ox = me.c * ty;
        const double oy = me.d * ty;
        for (int64_t i = imin; i <= imax; i++) {
            const double tx = (double)i * sx;
            // fma: una sola redondeo por coordenada, que en anidamientos hondos
            // (zoom de 10^20) conserva mejor la parte fina.
            const double dx = fma(me.a, tx, ox);
            const double dy = fma(me.b, tx, oy);
            const Rect bc = {celda0.x0 + dx, celda0.y0 + dy,
                             celda0.x1 + dx, celda0.y1 + dy};
            const Rect rc = rect_interseca(region, bc);
            if (!rect_con_area(rc)) continue;
            Matriz mc = me;
            mc.e += dx;
            mc.f += dy;
            cb(ctx, p, mc, rc);
        }
    }
    pp->profundidad--;
}
