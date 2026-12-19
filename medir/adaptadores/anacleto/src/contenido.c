// contenido.c: tokenizador e intérprete de flujos de contenido de página.
//
// Es el módulo que recorre los flujos de los nueve monstruos. No rasteriza:
// traduce cada operador a una llamada del Dispositivo con la geometría ya en
// coordenadas de página y el clip acumulado. Los Form XObjects se anidan con
// una pila explícita, sin recursión: el fractal llega a doce niveles y abre
// grupos de transparencia en cada uno.
//
// La memoria se reparte en tres arenas de bloques: una persistente (valores,
// nombres, cadenas y la pila de recortes), otra de recortes que se rebobina en
// cada Q y otra temporal para el contorno de los recortes de texto. El camino en
// curso usa un búfer reutilizable que crece con a_realloc y se conserva entre
// pintados (un abismo con millones de caminos no crece). Así un fractal que
// encadena millones de recortes idénticos no crece: el recorte de un Form se
// libera al salir de él.
// Los nombres cortos se interman para que repetirlos no gaste memoria, y los
// flujos de Form ya decodificados se cachean por objeto.

#include "contenido.h"

#include <math.h>
#include <string.h>

#include "fuente.h"

// ------------------------------------------------------------------ arena

typedef struct BloqueArena {
    struct BloqueArena *siguiente;
    size_t capacidad, usado;
} BloqueArena;

typedef struct {
    BloqueArena *primero;
} Arena;

// Cabecera redondeada a 16 bytes: los datos quedan alineados para double.
#define ARENA_CABECERA ((sizeof(BloqueArena) + 15u) & ~(size_t)15u)
#define ARENA_BLOQUE ((size_t)1 << 20)

static unsigned char *bloque_datos(BloqueArena *b) {
    return (unsigned char *)b + ARENA_CABECERA;
}

static void *arena_toma(Arena *a, size_t n) {
    n = (n + 15u) & ~(size_t)15u;
    if (n == 0) n = 16;
    BloqueArena *b = a->primero;
    if (!b || b->capacidad - b->usado < n) {
        size_t cap = n > ARENA_BLOQUE ? n : ARENA_BLOQUE;
        b = (BloqueArena *)malloc(ARENA_CABECERA + cap);
        if (!b) return NULL;
        b->siguiente = a->primero;
        b->capacidad = cap;
        b->usado = 0;
        a->primero = b;
    }
    void *p = bloque_datos(b) + b->usado;
    b->usado += n;
    return p;
}

static void arena_suelta(Arena *a) {
    while (a->primero) {
        BloqueArena *b = a->primero;
        a->primero = b->siguiente;
        free(b);
    }
}

typedef struct {
    BloqueArena *bloque;
    size_t usado;
} MarcaArena;

static MarcaArena arena_marca(const Arena *a) {
    MarcaArena m;
    m.bloque = a->primero;
    m.usado = a->primero ? a->primero->usado : 0;
    return m;
}

static void arena_rebobina(Arena *a, MarcaArena m) {
    while (a->primero && a->primero != m.bloque) {
        BloqueArena *b = a->primero;
        a->primero = b->siguiente;
        free(b);
    }
    if (a->primero) a->primero->usado = m.usado;
}

// ------------------------------------------------------------------ caché de flujos
//
// El mismo Form XObject se ejecuta millones de veces (el fractal): decodificar
// su flujo en cada Do sería repetir el mismo trabajo. La caché guarda lo ya
// decodificado por PdfObj y es dueña de esos datos hasta termina.

typedef struct {
    const PdfObj *objeto;
    uint8_t *datos;
    size_t n;
} FlujoCacheado;

typedef struct {
    FlujoCacheado *tabla;
    size_t capacidad, usadas, bytes;
} CacheFlujos;

// Tope de la caché: un Form enorme o muchísimos Forms distintos no deben
// convertir la caché en una fuga. Al llegar al tope se deja de cachear y el
// flujo lo libera el marco al cerrarse.
#define CACHE_BYTES_MAX ((size_t)256 << 20)

static size_t hash_objeto(const PdfObj *o) {
    uintptr_t x = (uintptr_t)o;
    x >>= 3;  // los punteros vienen alineados: los bits bajos no distinguen
    x *= (uintptr_t)2654435761u;
    x ^= x >> 16;
    return (size_t)x;
}

static int cache_busca(const CacheFlujos *c, const PdfObj *o, const uint8_t **datos,
                       size_t *n) {
    if (!c->capacidad) return 0;
    size_t i = hash_objeto(o) & (c->capacidad - 1);
    while (c->tabla[i].objeto) {
        if (c->tabla[i].objeto == o) {
            *datos = c->tabla[i].datos;
            *n = c->tabla[i].n;
            return 1;
        }
        i = (i + 1) & (c->capacidad - 1);
    }
    return 0;
}

// Devuelve 1 si la caché se queda con `datos`; 0 si quien llama sigue siendo su
// dueño (falló el crecimiento o ya había una entrada para ese objeto).
static int cache_guarda(CacheFlujos *c, const PdfObj *o, uint8_t *datos, size_t n) {
    if (n > CACHE_BYTES_MAX - c->bytes) return 0;
    if (c->usadas * 4 >= c->capacidad * 3) {
        size_t ncap = c->capacidad ? c->capacidad * 2 : 64;
        FlujoCacheado *nt = (FlujoCacheado *)calloc(ncap, sizeof *nt);
        if (!nt) return 0;
        for (size_t i = 0; i < c->capacidad; i++) {
            if (!c->tabla[i].objeto) continue;
            size_t j = hash_objeto(c->tabla[i].objeto) & (ncap - 1);
            while (nt[j].objeto) j = (j + 1) & (ncap - 1);
            nt[j] = c->tabla[i];
        }
        free(c->tabla);
        c->tabla = nt;
        c->capacidad = ncap;
    }
    size_t i = hash_objeto(o) & (c->capacidad - 1);
    while (c->tabla[i].objeto) {
        if (c->tabla[i].objeto == o) return 0;
        i = (i + 1) & (c->capacidad - 1);
    }
    c->tabla[i].objeto = o;
    c->tabla[i].datos = datos;
    c->tabla[i].n = n;
    c->usadas++;
    c->bytes += n;
    return 1;
}

static void cache_suelta(CacheFlujos *c) {
    for (size_t i = 0; i < c->capacidad; i++) free(c->tabla[i].datos);
    free(c->tabla);
    c->tabla = NULL;
    c->capacidad = c->usadas = c->bytes = 0;
}

// ------------------------------------------------------------------ valores

typedef enum {
    V_NULO = 0,
    V_BOOL,
    V_NUM,
    V_NOMBRE,
    V_CADENA,
    V_ARRAY,
    V_DICT,
    V_MARCA_ARRAY,
    V_MARCA_DICT,
} ValorTipo;

typedef struct Valor Valor;

typedef struct {
    const char *clave;
    size_t clave_n;
    Valor *valor;
} EntradaDict;

struct Valor {
    ValorTipo tipo;
    union {
        double num;
        int boolean;
        struct {
            Valor *v;
            int n;
        } lista;
        struct {
            EntradaDict *e;
            int n;
        } dicc;
        struct {
            const unsigned char *p;
            size_t n;
        } texto;
    } u;
};

// ------------------------------------------------------------------ léxico

typedef enum {
    T_FIN = 0,
    T_NUM,
    T_NOMBRE,
    T_CADENA,
    T_ARRAY_INI,
    T_ARRAY_FIN,
    T_DICT_INI,
    T_DICT_FIN,
    T_OPERADOR,
    T_BOOL,
    T_NULO,
} TokenTipo;

typedef struct {
    TokenTipo tipo;
    double num;
    int boolean;
    const unsigned char *texto;
    size_t n;
    uint32_t clave;  // operador empaquetado, hasta 3 bytes
} Token;

typedef struct {
    const unsigned char *p;
    size_t n;
} NombreInterno;

typedef struct {
    NombreInterno *tabla;
    size_t capacidad, usados;
} TablaNombres;

typedef struct {
    const unsigned char *datos;
    size_t n, pos;
    Arena *arena;
    TablaNombres *nombres;
    // El marco libera su flujo al cerrarse (Form no cacheado): las cadenas no
    // pueden apuntar dentro de él y se copian a la arena.
    int datos_libres;
} Lexico;

// Blancos del PDF (ISO 32000 7.2.2): NUL, TAB, LF, FF, CR y espacio.
static const uint8_t ES_ESPACIO[256] = {
    [0] = 1, [9] = 1, [10] = 1, [12] = 1, [13] = 1, [32] = 1,
};

static int es_espacio(unsigned char c) {
    return ES_ESPACIO[c];
}

static int es_delimitador(unsigned char c) {
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' ||
           c == '{' || c == '}' || c == '/' || c == '%';
}

static void salta_blancos(Lexico *l) {
    const unsigned char *datos = l->datos;
    size_t n = l->n, pos = l->pos;
    while (pos < n) {
        unsigned char c = datos[pos];
        if (ES_ESPACIO[c]) {
            pos++;
            continue;
        }
        if (c == '%') {
            while (pos < n && datos[pos] != '\n' && datos[pos] != '\r') pos++;
            continue;
        }
        break;
    }
    l->pos = pos;
}

static int hex_valor(unsigned char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

typedef struct {
    unsigned char *p;
    size_t n, cap;
    Arena *arena;
} Buf;

static int buf_pon(Buf *b, unsigned char c) {
    if (b->n == b->cap) {
        size_t ncap = b->cap ? b->cap * 2 : 32;
        unsigned char *np = (unsigned char *)arena_toma(b->arena, ncap);
        if (!np) return 0;
        if (b->n) memcpy(np, b->p, b->n);
        b->p = np;
        b->cap = ncap;
    }
    b->p[b->n++] = c;
    return 1;
}

// Deja sitio para un cero final sin contarlo en la longitud.
static int buf_termina(Buf *b) {
    if (!buf_pon(b, 0)) return 0;
    b->n--;
    return 1;
}

static uint32_t hash_bytes(const unsigned char *p, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) {
        h ^= p[i];
        h *= 16777619u;
    }
    return h;
}

static const unsigned char *interna_nombre(TablaNombres *t, const unsigned char *p, size_t n) {
    if (!t) return p;
    if (t->usados * 4 >= t->capacidad * 3) {
        size_t ncap = t->capacidad ? t->capacidad * 2 : 256;
        NombreInterno *nt = (NombreInterno *)calloc(ncap, sizeof(NombreInterno));
        if (!nt) return p;
        for (size_t i = 0; i < t->capacidad; i++) {
            if (!t->tabla[i].p) continue;
            size_t j = hash_bytes(t->tabla[i].p, t->tabla[i].n) & (ncap - 1);
            while (nt[j].p) j = (j + 1) & (ncap - 1);
            nt[j] = t->tabla[i];
        }
        free(t->tabla);
        t->tabla = nt;
        t->capacidad = ncap;
    }
    size_t j = hash_bytes(p, n) & (t->capacidad - 1);
    while (t->tabla[j].p) {
        if (t->tabla[j].n == n && memcmp(t->tabla[j].p, p, n) == 0)
            return t->tabla[j].p;
        j = (j + 1) & (t->capacidad - 1);
    }
    t->tabla[j].p = p;
    t->tabla[j].n = n;
    t->usados++;
    return p;
}

static int lee_cadena_literal(Lexico *l, Token *t) {
    // Caso común sin copia: sin escapes, paréntesis anidados ni CR, la cadena
    // es un tramo del propio flujo. Los consumidores de T_CADENA/V_CADENA solo
    // la leen (con su longitud, nunca como cadena terminada en cero) y el
    // flujo vive más que su uso, salvo en un marco que lo libera al cerrarse:
    // ahí se copia a la arena como siempre.
    if (!l->datos_libres) {
        size_t inicio = l->pos + 1;  // tras '('
        size_t p = inicio;
        while (p < l->n) {
            unsigned char c = l->datos[p];
            if (c == ')' || c == '(' || c == '\\' || c == '\r') break;
            p++;
        }
        if (p < l->n && l->datos[p] == ')') {
            t->tipo = T_CADENA;
            t->texto = l->datos + inicio;
            t->n = p - inicio;
            l->pos = p + 1;
            return 1;
        }
    }
    Buf b = {NULL, 0, 0, l->arena};
    int nivel = 1;
    l->pos++;  // '('
    while (l->pos < l->n) {
        unsigned char c = l->datos[l->pos++];
        if (c == '\\') {
            if (l->pos >= l->n) break;
            unsigned char e = l->datos[l->pos++];
            switch (e) {
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case '(': case ')': case '\\': c = e; break;
            case '\r':
                if (l->pos < l->n && l->datos[l->pos] == '\n') l->pos++;
                continue;
            case '\n':
                continue;
            default:
                if (e >= '0' && e <= '7') {
                    int v = e - '0';
                    for (int k = 0; k < 2 && l->pos < l->n; k++) {
                        unsigned char d = l->datos[l->pos];
                        if (d < '0' || d > '7') break;
                        v = v * 8 + (d - '0');
                        l->pos++;
                    }
                    c = (unsigned char)v;
                } else {
                    c = e;
                }
                break;
            }
        } else if (c == '(') {
            nivel++;
        } else if (c == ')') {
            if (--nivel == 0) break;
        }
        if (!buf_pon(&b, c)) return -1;
    }
    if (!buf_termina(&b)) return -1;
    t->tipo = T_CADENA;
    t->texto = b.p;
    t->n = b.n;
    return 1;
}

static int lee_cadena_hex(Lexico *l, Token *t) {
    Buf b = {NULL, 0, 0, l->arena};
    int alto = -1;
    l->pos++;  // '<'
    while (l->pos < l->n && l->datos[l->pos] != '>') {
        int v = hex_valor(l->datos[l->pos++]);
        if (v < 0) continue;
        if (alto < 0) {
            alto = v;
        } else {
            if (!buf_pon(&b, (unsigned char)((alto << 4) | v))) return -1;
            alto = -1;
        }
    }
    if (l->pos < l->n) l->pos++;  // '>'
    if (alto >= 0 && !buf_pon(&b, (unsigned char)(alto << 4))) return -1;
    if (!buf_termina(&b)) return -1;
    t->tipo = T_CADENA;
    t->texto = b.p;
    t->n = b.n;
    return 1;
}

static int lee_nombre(Lexico *l, Token *t) {
    Buf b = {NULL, 0, 0, l->arena};
    l->pos++;  // '/'
    while (l->pos < l->n) {
        unsigned char c = l->datos[l->pos];
        if (es_espacio(c) || es_delimitador(c)) break;
        l->pos++;
        if (c == '#' && l->pos + 1 < l->n) {
            int h1 = hex_valor(l->datos[l->pos]);
            int h2 = hex_valor(l->datos[l->pos + 1]);
            if (h1 >= 0 && h2 >= 0) {
                c = (unsigned char)((h1 << 4) | h2);
                l->pos += 2;
            }
        }
        if (!buf_pon(&b, c)) return -1;
    }
    if (!buf_termina(&b)) return -1;
    t->tipo = T_NOMBRE;
    t->texto = interna_nombre(l->nombres, b.p, b.n);
    t->n = b.n;
    return 1;
}

// Potencias de diez de la fase rápida decimal del léxico. bucle_rapido las
// reutiliza para dar exactamente el mismo valor que lee_numero().
static const double POT10[10] = {1.0, 1e1, 1e2, 1e3, 1e4,
                                 1e5, 1e6, 1e7, 1e8, 1e9};

static int lee_numero(Lexico *l, Token *t) {
    static const double POW10[16] = {
        1.0, 1e1, 1e2, 1e3, 1e4, 1e5, 1e6, 1e7,
        1e8, 1e9, 1e10, 1e11, 1e12, 1e13, 1e14, 1e15
    };
    const unsigned char *datos = l->datos;
    size_t len = l->n, ini = l->pos, pos = ini;
    int neg = 0;
    if (pos < len) {
        if (datos[pos] == '-') { neg = 1; pos++; }
        else if (datos[pos] == '+') { pos++; }
    }
    uint64_t mant = 0;
    int digitos = 0, frac = 0, en_frac = 0, exacto = 1;
    // Fase rápida: enteros de hasta 15 dígitos, la forma común de los operandos.
    while (pos < len && digitos < 15) {
        unsigned d = datos[pos] - '0';
        if (d > 9) break;
        mant = mant * 10u + d;
        digitos++;
        pos++;
    }
    // Fase rápida decimal: [-]ddd.dddd sin exponente ni segundo punto, la forma
    // de los operandos fraccionarios (0.265, 14400.5). Solo si el número acaba
    // justo ahí (blanco, delimitador o fin del flujo) y caben sus dígitos en
    // uint64_t. Evita el bucle general y strtod.
    if (pos < len && datos[pos] == '.' && digitos < 15) {
        size_t p = pos + 1;
        uint64_t m = mant;
        int frac_f = 0;
        while (p < len && frac_f < 9 && digitos + frac_f < 18) {
            unsigned d = datos[p] - '0';
            if (d > 9) break;
            m = m * 10u + d;
            frac_f++;
            p++;
        }
        if (frac_f > 0 &&
            (p >= len || ES_ESPACIO[datos[p]] || es_delimitador(datos[p]))) {
            l->pos = p;
            t->tipo = T_NUM;
            double v = (double)m / POT10[frac_f];
            t->num = neg ? -v : v;
            return 1;
        }
    }
    while (pos < len) {
        unsigned char c = datos[pos];
        if (c >= '0' && c <= '9') {
            if (digitos < 15) {
                mant = mant * 10u + (uint64_t)(c - '0');
                digitos++;
                if (en_frac) frac++;
            } else {
                exacto = 0;
            }
            pos++;
        } else if (c == '.' && !en_frac) {
            en_frac = 1;
            pos++;
        } else if (c == '.' || c == '+' || c == '-') {
            exacto = 0;
            pos++;
        } else {
            break;
        }
    }
    l->pos = pos;
    t->tipo = T_NUM;
    if (exacto && digitos > 0 && frac <= 15) {
        double v = (double)mant;
        if (frac > 0) v /= POW10[frac];
        t->num = neg ? -v : v;
        return 1;
    }
    char buf[64];
    size_t n = pos - ini;
    if (n >= sizeof buf) n = sizeof buf - 1;
    memcpy(buf, datos + ini, n);
    buf[n] = 0;
    t->num = strtod(buf, NULL);
    return 1;
}

static int lee_operador(Lexico *l, Token *t) {
    size_t ini = l->pos;
    uint32_t clave = 0;
    int k = 0;
    while (l->pos < l->n) {
        unsigned char c = l->datos[l->pos];
        if (es_espacio(c) || es_delimitador(c)) break;
        if (k < 3) clave |= (uint32_t)c << (8 * k);
        k++;
        l->pos++;
    }
    size_t n = l->pos - ini;
    const unsigned char *p = l->datos + ini;
    if (n == 4 && memcmp(p, "true", 4) == 0) {
        t->tipo = T_BOOL;
        t->boolean = 1;
        return 1;
    }
    if (n == 5 && memcmp(p, "false", 5) == 0) {
        t->tipo = T_BOOL;
        t->boolean = 0;
        return 1;
    }
    if (n == 4 && memcmp(p, "null", 4) == 0) {
        t->tipo = T_NULO;
        return 1;
    }
    t->tipo = T_OPERADOR;
    t->clave = clave;
    return 1;
}

static int lexico_siguiente(Lexico *l, Token *t) {
    for (;;) {
        salta_blancos(l);
        if (l->pos >= l->n) {
            t->tipo = T_FIN;
            return 0;
        }
        unsigned char c = l->datos[l->pos];
        switch (c) {
        case '(':
            return lee_cadena_literal(l, t);
        case '<':
            if (l->pos + 1 < l->n && l->datos[l->pos + 1] == '<') {
                l->pos += 2;
                t->tipo = T_DICT_INI;
                return 1;
            }
            return lee_cadena_hex(l, t);
        case '>':
            if (l->pos + 1 < l->n && l->datos[l->pos + 1] == '>') {
                l->pos += 2;
                t->tipo = T_DICT_FIN;
                return 1;
            }
            l->pos++;
            continue;
        case '[':
            l->pos++;
            t->tipo = T_ARRAY_INI;
            return 1;
        case ']':
            l->pos++;
            t->tipo = T_ARRAY_FIN;
            return 1;
        case '/':
            return lee_nombre(l, t);
        case ')':
        case '{':
        case '}':
            l->pos++;
            continue;
        default:
            if ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.')
                return lee_numero(l, t);
            return lee_operador(l, t);
        }
    }
}

// ------------------------------------------------------------------ color

typedef enum {
    ESP_GRIS = 0,
    ESP_RGB,
    ESP_CMYK,
    ESP_INDEXADO,
    ESP_OTRO,
} EspTipo;

typedef struct {
    EspTipo tipo;
    int componentes;  // componentes de entrada
    int patron;       // espacio /Pattern (comp_base: componentes de la base de
                      // un patrón no coloreado, 0 en el coloreado)
    // Espacio indexado, o base de un patrón no coloreado (aplanada igual):
    EspTipo tipo_base;
    int comp_base;
    const unsigned char *paleta;
    size_t n_paleta;
    int hival;
} Espacio;

static double acota01(double v) {
    return v < 0 ? 0 : (v > 1 ? 1 : v);
}

// Acota un número del PDF a [minimo, maximo] antes de convertirlo a int: en
// C11 el cast de un double fuera de ese rango (o NaN) es indefinido. Un valor
// por debajo del mínimo, o NaN, cae en el mínimo.
static int entero_acotado(double v, int minimo, int maximo) {
    if (!(v >= minimo)) return minimo;
    if (v > maximo) return maximo;
    return (int)v;
}

static Color color_gris(double v) {
    float g = (float)acota01(v);
    return (Color){g, g, g, 1};
}

static Color color_rgb(double r, double g, double b) {
    return (Color){(float)acota01(r), (float)acota01(g), (float)acota01(b), 1};
}

static Color color_cmyk(double c, double m, double y, double k) {
    double kk = acota01(k);
    return (Color){(float)((1 - acota01(c)) * (1 - kk)),
                   (float)((1 - acota01(m)) * (1 - kk)),
                   (float)((1 - acota01(y)) * (1 - kk)), 1};
}

static Color color_de(const Espacio *e, const double *comp, int n) {
    Color c = {0, 0, 0, 1};
    double v[4] = {0, 0, 0, 0};
    for (int i = 0; i < n && i < 4; i++) v[i] = comp[i];
    switch (e->tipo) {
    case ESP_GRIS: {
        float g = (float)acota01(v[0]);
        c.r = c.g = c.b = g;
        break;
    }
    case ESP_RGB:
        c.r = (float)acota01(v[0]);
        c.g = (float)acota01(v[1]);
        c.b = (float)acota01(v[2]);
        break;
    case ESP_CMYK: {
        double k = acota01(v[3]);
        c.r = (float)((1 - acota01(v[0])) * (1 - k));
        c.g = (float)((1 - acota01(v[1])) * (1 - k));
        c.b = (float)((1 - acota01(v[2])) * (1 - k));
        break;
    }
    case ESP_INDEXADO: {
        // El componente llega de un operando del flujo: se acota en double
        // antes del cast (fuera de rango sería indefinido) y se exige que
        // trunque dentro de [0, hival], el rango de la paleta.
        if (!(v[0] >= 0) || !(v[0] < (double)e->hival + 1.0)) break;
        int idx = (int)v[0];
        if (e->paleta && e->comp_base > 0 &&
            (size_t)(idx + 1) * (size_t)e->comp_base <= e->n_paleta) {
            double pc[4] = {0, 0, 0, 0};
            size_t off = (size_t)idx * (size_t)e->comp_base;
            for (int i = 0; i < e->comp_base && i < 4; i++)
                pc[i] = e->paleta[off + (size_t)i] / 255.0;
            Espacio base;
            memset(&base, 0, sizeof base);
            base.tipo = e->tipo_base;
            base.componentes = e->comp_base;
            return color_de(&base, pc, e->comp_base);
        }
        break;
    }
    case ESP_OTRO:
    default:
        if (e->componentes >= 3) {
            c.r = (float)acota01(v[0]);
            c.g = (float)acota01(v[1]);
            c.b = (float)acota01(v[2]);
        } else {
            float s = (float)acota01(v[0]);
            c.r = c.g = c.b = s;
        }
        break;
    }
    return c;
}

// ------------------------------------------------------------------ fuentes de texto
//
// El recorte de texto (Tr 4-7) necesita el contorno de los glifos y, con él,
// una Fuente cargada. Se guarda por objeto de fuente hasta el final de la
// ejecución, como en el dispositivo; si el recurso falta, se usa el nombre con
// las métricas de una fuente estándar 14 (Helvetica si no se reconoce).

typedef struct {
    const PdfObj *objeto;  // NULL: la clave es `nombre`
    char nombre[64];
    Fuente *fuente;
    uint8_t *datos;  // fuente incrustada: se libera tras su Fuente
} FuenteTexto;

// ------------------------------------------------------------------ estado

typedef struct {
    Matriz ctm;
    Color relleno, trazo;
    Espacio esp_relleno, esp_trazo;
    // Patrón de relleno vigente (scn con espacio /Pattern), ya resuelto.
    const PdfObj *patron_r;
    Color color_base_r;  // color base de un patrón no coloreado
    int hay_patron_r;
    int sin_color_r;
    double grosor, inglete, fase;
    double guion[16];
    int n_guion;
    int extremo, union_;
    double opacidad_r, opacidad_t;
    const PdfObj *smask;
    int smask_lum;
    // CTM congelada al instalar la /SMask (ISO 32000-1 11.6.5.2): q/Q la
    // guardan y restauran con el resto de Estado.
    Matriz smask_ctm;
    // /BM vigente (NULL si nunca se fijó). Apunta a los bytes del nombre en el
    // documento, válidos hasta pdf_cerrar.
    const char *fusion;
    Matriz tm, tlm;
    double tam_fuente;
    char fuente[64];
    const PdfObj *fuente_obj;
    double interletra, interpalabra, escala_h, subida, leading;
    int modo_render;
    size_t n_recortes;
    Rect caja_clip;
    MarcaArena marca_clip;
    // W pendiente de aplicar al próximo pintado; es estado gráfico, así que
    // q/Q lo guardan y lo restauran como el resto.
    int hay_w, regla_w;
} Estado;

typedef struct {
    Lexico lex;
    const PdfObj *recursos;
    int cierra_q;
    int cierra_grupo;
    int n_estado_base;
    int n_pila_base;
    int profundo;
    int datos_libres;  // el flujo de este marco lo libera cierra_marco
} Marco;

typedef struct {
    PdfDoc *doc;
    const Dispositivo *disp;
    void *ctx;
    Arena arena;
    Arena arena_clip;
    CacheFlujos cache;
    TablaNombres nombres;

    FuenteTexto *fuentes;
    int n_fuentes, cap_fuentes;
    Arena arena_texto;
    // Caché de anchos de la última fuente simple: 256 códigos ya resueltos.
    const PdfObj *cache_ancho_obj;
    double cache_ancho[256];
    int cache_ancho_valido;
    // Caché de 1 entrada de la fuente fijada con Tf: el mismo /F1 se repite en
    // millones de rótulos, y resolverlo recorre los recursos cada vez.
    // `cache_tf_rec` acota la entrada a un marco (sus recursos no cambian).
    const PdfObj *cache_tf_rec;
    // El nombre llega internado: comparar el puntero basta para acertar y
    // `cache_tf_len` evita el strlen al copiarlo en cada hit.
    const unsigned char *cache_tf_ptr;
    size_t cache_tf_len;
    char cache_tf_nombre[64];
    const PdfObj *cache_tf_obj;
    int cache_tf_type0;
    // Caché directa de 8 entradas de XObjects ya resueltos: el fractal repite
    // los mismos /Do millones de veces y recurso() recorre /Resources cada vez.
    // La clave es (recursos del marco, nombre internado): ambos estables.
    const PdfObj *cache_xo_rec[8];
    const unsigned char *cache_xo_ptr[8];
    const PdfObj *cache_xo_obj[8];

    Estado estado;
    Estado *pila_estado;
    int n_estado, cap_estado;

    Valor *pila;
    int n_pila, cap_pila;

    RutaContenido camino;
    Punto actual, inicio;
    // Búfer reutilizable del camino en curso: crece con a_realloc y se conserva
    // entre pintados para no reservar de nuevo en cada path.
    Segmento *camino_buf;
    size_t camino_cap;

    Recorte *recortes;
    size_t n_recortes, cap_recortes;
    Rect caja_clip;

    Marco *marcos;
    int n_marcos, cap_marcos;

    int64_t operaciones, limite_operaciones;
    int profundidad_maxima;

    const PdfObj *mascara_actual;
    int cerrando;

    AEstado error;
} Interprete;

// Claves de operador: hasta tres bytes empaquetados.
#define CLAVE1(a) ((uint32_t)(unsigned char)(a))
#define CLAVE2(a, b) (CLAVE1(a) | ((uint32_t)(unsigned char)(b) << 8))
#define CLAVE3(a, b, c) (CLAVE2(a, b) | ((uint32_t)(unsigned char)(c) << 16))

// ------------------------------------------------------------------ auxiliares

static const PdfObj *resuelve(Interprete *it, const PdfObj *o) {
    if (!o) return NULL;
    return it->doc ? pdf_resolver(it->doc, o) : o;
}

static const PdfObj *dict_get(const PdfObj *o, const char *clave) {
    if (!o) return NULL;
    PdfTipo t = pdf_tipo(o);
    if (t != PDF_DICT && t != PDF_STREAM) return NULL;
    return pdf_dict_get(o, clave);
}

static const PdfObj *dget(Interprete *it, const PdfObj *o, const char *clave) {
    o = resuelve(it, o);
    return resuelve(it, dict_get(o, clave));
}

static const char *nombre_de(const PdfObj *o) {
    return (o && pdf_tipo(o) == PDF_NOMBRE) ? pdf_nombre(o) : NULL;
}

static double num_de(const PdfObj *o, double defecto) {
    return (o && pdf_tipo(o) == PDF_NUM) ? pdf_num(o, defecto) : defecto;
}

static int bool_de(const PdfObj *o, int defecto) {
    return (o && pdf_tipo(o) == PDF_BOOL) ? pdf_bool(o, defecto) : defecto;
}

static Matriz matriz_de(const PdfObj *o) {
    Matriz m = matriz_identidad();
    if (o && pdf_tipo(o) == PDF_ARRAY && pdf_array_len(o) >= 6) {
        double v[6];
        for (int i = 0; i < 6; i++) {
            const PdfObj *x = pdf_array_get(o, i);
            v[i] = x && pdf_tipo(x) == PDF_NUM ? pdf_num(x, 0) : 0;
        }
        m = (Matriz){v[0], v[1], v[2], v[3], v[4], v[5]};
    }
    return m;
}

static int rect_de(const PdfObj *o, Rect *r) {
    if (!o || pdf_tipo(o) != PDF_ARRAY || pdf_array_len(o) < 4) return 0;
    double v[4];
    for (int i = 0; i < 4; i++) {
        const PdfObj *x = pdf_array_get(o, i);
        if (!x || pdf_tipo(x) != PDF_NUM) return 0;
        v[i] = pdf_num(x, 0);
    }
    r->x0 = fmin(v[0], v[2]);
    r->x1 = fmax(v[0], v[2]);
    r->y0 = fmin(v[1], v[3]);
    r->y1 = fmax(v[1], v[3]);
    return 1;
}

static Rect rect_transforma(Matriz m, Rect r) {
    Rect salida = rect_vacio();
    for (int i = 0; i < 4; i++) {
        Punto p = matriz_aplica(m, (Punto){((i & 1) ? r.x1 : r.x0), ((i & 2) ? r.y1 : r.y0)});
        salida = rect_union(salida, (Rect){p.x, p.y, p.x, p.y});
    }
    return salida;
}

static const PdfObj *recurso(Interprete *it, const char *categoria, const char *nombre) {
    if (it->n_marcos <= 0) return NULL;
    const PdfObj *rec = it->marcos[it->n_marcos - 1].recursos;
    return dget(it, dget(it, rec, categoria), nombre);
}

// ------------------------------------------------------------------ pila

static Valor *pila_reserva(Interprete *it) {
    if (it->n_pila == it->cap_pila) {
        int ncap = it->cap_pila ? it->cap_pila * 2 : 64;
        if (ncap > 65536) {
            it->error = A_ERR_LIMITE;
            return NULL;
        }
        Valor *nv = (Valor *)arena_toma(&it->arena, (size_t)ncap * sizeof(Valor));
        if (!nv) {
            it->error = A_ERR_MEMORIA;
            return NULL;
        }
        if (it->n_pila)
            memcpy(nv, it->pila, (size_t)it->n_pila * sizeof(Valor));
        it->pila = nv;
        it->cap_pila = ncap;
    }
    return &it->pila[it->n_pila++];
}

static const Valor *valor_op(Interprete *it, int k) {
    if (k < 1 || it->n_pila < k) return NULL;
    return &it->pila[it->n_pila - k];
}

static double num_op(Interprete *it, int k) {
    const Valor *v = valor_op(it, k);
    return v && v->tipo == V_NUM ? v->u.num : 0;
}

// Operando numérico k desde el tope cuando quien llama ya comprobó que hay al
// menos k valores: el caso común V_NUM se lee sin pasar por valor_op.
static inline double num_operando(Interprete *it, int k) {
    const Valor *v = &it->pila[it->n_pila - k];
    return v->tipo == V_NUM ? v->u.num : num_op(it, k);
}

static inline void empuja_num(Interprete *it, double v) {
    Valor *x = pila_reserva(it);
    if (!x) return;
    x->tipo = V_NUM;
    x->u.num = v;
}

static void empuja_bool(Interprete *it, int v) {
    Valor *x = pila_reserva(it);
    if (!x) return;
    x->tipo = V_BOOL;
    x->u.boolean = v;
}

static void empuja_nulo(Interprete *it) {
    Valor *x = pila_reserva(it);
    if (!x) return;
    x->tipo = V_NULO;
}

static void empuja_marca(Interprete *it, ValorTipo tipo) {
    Valor *x = pila_reserva(it);
    if (!x) return;
    x->tipo = tipo;
}

static void empuja_texto(Interprete *it, ValorTipo tipo, const unsigned char *p, size_t n) {
    Valor *x = pila_reserva(it);
    if (!x) return;
    x->tipo = tipo;
    x->u.texto.p = p;
    x->u.texto.n = n;
}

static void cierra_array(Interprete *it) {
    int i = it->n_pila - 1;
    while (i >= 0 && it->pila[i].tipo != V_MARCA_ARRAY) i--;
    if (i < 0) return;
    int k = it->n_pila - i - 1;
    Valor *elem = NULL;
    if (k > 0) {
        elem = (Valor *)arena_toma(&it->arena, (size_t)k * sizeof(Valor));
        if (!elem) {
            it->error = A_ERR_MEMORIA;
            return;
        }
        memcpy(elem, &it->pila[i + 1], (size_t)k * sizeof(Valor));
    }
    it->n_pila = i;
    Valor *v = pila_reserva(it);
    if (!v) return;
    v->tipo = V_ARRAY;
    v->u.lista.v = elem;
    v->u.lista.n = k;
}

static void cierra_dict(Interprete *it) {
    int i = it->n_pila - 1;
    while (i >= 0 && it->pila[i].tipo != V_MARCA_DICT) i--;
    if (i < 0) return;
    int k = (it->n_pila - i - 1) / 2;
    EntradaDict *ent = NULL;
    if (k > 0) {
        ent = (EntradaDict *)arena_toma(&it->arena, (size_t)k * sizeof(EntradaDict));
        if (!ent) {
            it->error = A_ERR_MEMORIA;
            return;
        }
        for (int q = 0; q < k; q++) {
            const Valor *clave = &it->pila[i + 1 + q * 2];
            const Valor *valor = &it->pila[i + 2 + q * 2];
            Valor *copia = (Valor *)arena_toma(&it->arena, sizeof(Valor));
            if (!copia) {
                it->error = A_ERR_MEMORIA;
                return;
            }
            *copia = *valor;
            ent[q].clave = clave->tipo == V_NOMBRE ? (const char *)clave->u.texto.p : "";
            ent[q].clave_n = clave->tipo == V_NOMBRE ? clave->u.texto.n : 0;
            ent[q].valor = copia;
        }
    }
    it->n_pila = i;
    Valor *v = pila_reserva(it);
    if (!v) return;
    v->tipo = V_DICT;
    v->u.dicc.e = ent;
    v->u.dicc.n = k;
}

// ------------------------------------------------------------------ espacios de color

static void analiza_nombre(const char *n, Espacio *e) {
    memset(e, 0, sizeof *e);
    e->tipo = ESP_OTRO;
    e->componentes = 1;
    if (!n) {
        e->tipo = ESP_GRIS;
        return;
    }
    if (!strcmp(n, "DeviceGray") || !strcmp(n, "CalGray") || !strcmp(n, "G")) {
        e->tipo = ESP_GRIS;
    } else if (!strcmp(n, "DeviceRGB") || !strcmp(n, "CalRGB") || !strcmp(n, "RGB")) {
        e->tipo = ESP_RGB;
        e->componentes = 3;
    } else if (!strcmp(n, "DeviceCMYK") || !strcmp(n, "CMYK")) {
        e->tipo = ESP_CMYK;
        e->componentes = 4;
    } else if (!strcmp(n, "Pattern")) {
        e->patron = 1;
        e->componentes = 0;
    }
}

// Aplana en `e` el espacio base de un patrón no coloreado [/Pattern base],
// en los mismos campos que usa un indexado.
static void espacio_base_patron(Espacio *e, const Espacio *base) {
    e->tipo_base = base->tipo;
    e->comp_base = base->componentes;
    e->paleta = base->paleta;
    e->n_paleta = base->n_paleta;
    e->hival = base->hival;
}

static void analiza_espacio_obj(Interprete *it, const PdfObj *cs, Espacio *e, int prof) {
    memset(e, 0, sizeof *e);
    e->tipo = ESP_OTRO;
    e->componentes = 1;
    if (!cs || prof > 8) return;
    cs = resuelve(it, cs);
    if (pdf_tipo(cs) == PDF_NOMBRE) {
        analiza_nombre(pdf_nombre(cs), e);
        return;
    }
    if (pdf_tipo(cs) != PDF_ARRAY) return;
    int n = pdf_array_len(cs);
    if (n < 1) return;
    const PdfObj *f0 = resuelve(it, pdf_array_get(cs, 0));
    if (!f0 || pdf_tipo(f0) != PDF_NOMBRE) return;
    const char *f = pdf_nombre(f0);
    if (!strcmp(f, "ICCBased")) {
        int nc = 3;
        const PdfObj *perfil = n > 1 ? resuelve(it, pdf_array_get(cs, 1)) : NULL;
        if (perfil) {
            const PdfObj *nn = dget(it, perfil, "N");
            if (nn && pdf_tipo(nn) == PDF_NUM) {
                // /N: componentes del perfil ICC (de 1 a 4).
                nc = entero_acotado(pdf_num(nn, 0), 1, 4);
            }
        }
        e->componentes = nc > 0 ? nc : 1;
        if (nc == 1) e->tipo = ESP_GRIS;
        else if (nc == 3) e->tipo = ESP_RGB;
        else if (nc == 4) e->tipo = ESP_CMYK;
        return;
    }
    if (!strcmp(f, "Indexed") || !strcmp(f, "I")) {
        e->tipo = ESP_INDEXADO;
        e->componentes = 1;
        Espacio base;
        analiza_espacio_obj(it, n > 1 ? pdf_array_get(cs, 1) : NULL, &base, prof + 1);
        e->tipo_base = base.tipo;
        e->comp_base = base.componentes > 0 ? base.componentes : 1;
        e->hival = 255;
        if (n > 2) {
            const PdfObj *h = resuelve(it, pdf_array_get(cs, 2));
            if (h && pdf_tipo(h) == PDF_NUM) {
                // hival es un índice de paleta: se acota en double antes de
                // convertirlo (un valor enorme no debe desbordar el int).
                double hv = pdf_num(h, 255);
                if (!(hv >= 0)) hv = 0;
                else if (hv > 255) hv = 255;
                e->hival = (int)hv;
            }
        }
        if (n > 3) {
            const PdfObj *p = resuelve(it, pdf_array_get(cs, 3));
            if (p && pdf_tipo(p) == PDF_CADENA) {
                size_t np = 0;
                const uint8_t *q = pdf_cadena(p, &np);
                e->paleta = q;
                e->n_paleta = np;
            } else if (p && pdf_tipo(p) == PDF_STREAM) {
                size_t np = 0;
                uint8_t *q = pdf_stream(p, &np);
                if (q) {
                    // La paleta debe sobrevivir a Q: se copia a la arena
                    // persistente y se suelta ya el flujo decodificado.
                    unsigned char *copia = (unsigned char *)arena_toma(&it->arena, np);
                    if (copia) {
                        memcpy(copia, q, np);
                        e->paleta = copia;
                        e->n_paleta = np;
                    } else {
                        it->error = A_ERR_MEMORIA;
                    }
                    free(q);
                }
            }
        }
        return;
    }
    if (!strcmp(f, "Separation") || !strcmp(f, "DeviceN")) {
        e->componentes = 1;
        if (!strcmp(f, "DeviceN") && n > 1) {
            const PdfObj *nombres = resuelve(it, pdf_array_get(cs, 1));
            int k = nombres && pdf_tipo(nombres) == PDF_ARRAY ? pdf_array_len(nombres) : 1;
            if (k > 0) e->componentes = k;
        }
        return;
    }
    if (!strcmp(f, "Pattern")) {
        e->patron = 1;
        e->componentes = 0;
        if (n > 1) {
            Espacio base;
            analiza_espacio_obj(it, pdf_array_get(cs, 1), &base, prof + 1);
            espacio_base_patron(e, &base);
        }
        return;
    }
    if (!strcmp(f, "CalRGB")) {
        e->tipo = ESP_RGB;
        e->componentes = 3;
        return;
    }
    if (!strcmp(f, "CalGray")) {
        e->tipo = ESP_GRIS;
        return;
    }
    if (!strcmp(f, "Lab")) {
        e->componentes = 3;
        return;
    }
}

static void analiza_espacio_valor(Interprete *it, const Valor *v, Espacio *e, int prof) {
    memset(e, 0, sizeof *e);
    e->tipo = ESP_OTRO;
    e->componentes = 1;
    if (!v || prof > 8) return;
    if (v->tipo == V_NOMBRE) {
        const PdfObj *cs = recurso(it, "ColorSpace", (const char *)v->u.texto.p);
        if (cs) analiza_espacio_obj(it, cs, e, prof);
        else analiza_nombre((const char *)v->u.texto.p, e);
        return;
    }
    if (v->tipo != V_ARRAY || v->u.lista.n < 1) return;
    const Valor *f = &v->u.lista.v[0];
    if (f->tipo != V_NOMBRE) return;
    const char *n = (const char *)f->u.texto.p;
    if (!strcmp(n, "ICCBased")) {
        int nc = 3;
        if (v->u.lista.n > 1 && v->u.lista.v[1].tipo == V_NUM)
            nc = entero_acotado(v->u.lista.v[1].u.num, 1, 4);
        e->componentes = nc > 0 ? nc : 1;
        if (nc == 1) e->tipo = ESP_GRIS;
        else if (nc == 3) e->tipo = ESP_RGB;
        else if (nc == 4) e->tipo = ESP_CMYK;
        return;
    }
    if (!strcmp(n, "Indexed")) {
        e->tipo = ESP_INDEXADO;
        e->componentes = 1;
        Espacio base;
        analiza_espacio_valor(it, v->u.lista.n > 1 ? &v->u.lista.v[1] : NULL, &base, prof + 1);
        e->tipo_base = base.tipo;
        e->comp_base = base.componentes > 0 ? base.componentes : 1;
        e->hival = 255;
        if (v->u.lista.n > 2 && v->u.lista.v[2].tipo == V_NUM) {
            // hival es un índice de paleta: se acota en double antes de
            // convertirlo (un valor enorme no debe desbordar el int).
            double hv = v->u.lista.v[2].u.num;
            if (!(hv >= 0)) hv = 0;
            else if (hv > 255) hv = 255;
            e->hival = (int)hv;
        }
        if (v->u.lista.n > 3 && v->u.lista.v[3].tipo == V_CADENA) {
            e->paleta = v->u.lista.v[3].u.texto.p;
            e->n_paleta = v->u.lista.v[3].u.texto.n;
        }
        return;
    }
    if (!strcmp(n, "Separation") || !strcmp(n, "DeviceN")) {
        e->componentes = 1;
        if (!strcmp(n, "DeviceN") && v->u.lista.n > 1 && v->u.lista.v[1].tipo == V_ARRAY)
            e->componentes = v->u.lista.v[1].u.lista.n > 0 ? v->u.lista.v[1].u.lista.n : 1;
        return;
    }
    if (!strcmp(n, "Pattern")) {
        e->patron = 1;
        e->componentes = 0;
        if (v->u.lista.n > 1) {
            Espacio base;
            analiza_espacio_valor(it, &v->u.lista.v[1], &base, prof + 1);
            espacio_base_patron(e, &base);
        }
        return;
    }
    if (!strcmp(n, "CalRGB")) {
        e->tipo = ESP_RGB;
        e->componentes = 3;
        return;
    }
    if (!strcmp(n, "CalGray")) {
        e->tipo = ESP_GRIS;
        return;
    }
    if (!strcmp(n, "Lab")) {
        e->componentes = 3;
        return;
    }
    analiza_nombre(n, e);
}

// ------------------------------------------------------------------ recortes

static void clip_registra(Interprete *it, const RutaContenido *r, int regla) {
    if (it->n_recortes == it->cap_recortes) {
        size_t ncap = it->cap_recortes ? it->cap_recortes * 2 : 8;
        Recorte *nuevo = (Recorte *)arena_toma(&it->arena, ncap * sizeof(Recorte));
        if (!nuevo) {
            it->error = A_ERR_MEMORIA;
            return;
        }
        if (it->recortes)
            memcpy(nuevo, it->recortes, it->n_recortes * sizeof(Recorte));
        it->recortes = nuevo;
        it->cap_recortes = ncap;
    }
    it->recortes[it->n_recortes].ruta = r;
    it->recortes[it->n_recortes].regla = regla;
    it->n_recortes++;
    it->caja_clip = rect_interseca(it->caja_clip, r->caja);
}

// Copia la ruta a la arena de recortes (se rebobina al salir del ámbito).
static void clip_apunta(Interprete *it, const RutaContenido *r, int regla) {
    RutaContenido *c = (RutaContenido *)arena_toma(&it->arena_clip, sizeof(RutaContenido));
    if (!c) {
        it->error = A_ERR_MEMORIA;
        return;
    }
    *c = *r;
    if (r->n) {
        Segmento *seg = (Segmento *)arena_toma(&it->arena_clip, r->n * sizeof(Segmento));
        if (!seg) {
            it->error = A_ERR_MEMORIA;
            return;
        }
        memcpy(seg, r->seg, r->n * sizeof(Segmento));
        c->seg = seg;
        c->cap = r->n;
    } else {
        c->seg = NULL;
        c->cap = 0;
    }
    clip_registra(it, c, regla);
}

static Clip clip_actual(const Interprete *it) {
    Clip c;
    c.recortes = it->recortes;
    c.n = it->n_recortes;
    c.caja = it->caja_clip;
    return c;
}

// ------------------------------------------------------------------ camino

// Reserva sitio para `extra` segmentos más y devuelve el primero libre.
// El búfer es único y se conserva entre pintados: crece con a_realloc en vez
// de acumular bloques en una arena (un path enorme duplicaba la memoria en
// cada crecimiento).
static Segmento *camino_reservar_n(Interprete *it, size_t extra) {
    if (extra > SIZE_MAX - it->camino.n) {
        it->error = A_ERR_MEMORIA;
        return NULL;
    }
    size_t necesita = it->camino.n + extra;
    if (necesita > it->camino_cap) {
        size_t ncap = it->camino_cap ? it->camino_cap : 64;
        // Un camino gigante crece 1.5× en vez de 2×: el búfer retenido queda
        // como mucho a 1.5× de lo usado. Con cuidado del overflow.
        while (ncap < necesita) {
            size_t crece;
            if (ncap >= 65536) {
                if (ncap > SIZE_MAX - ncap / 2) break;
                crece = ncap + ncap / 2;
            } else {
                if (ncap > SIZE_MAX / 2) break;
                crece = ncap * 2;
            }
            if (crece > SIZE_MAX / sizeof(Segmento)) break;
            ncap = crece;
        }
        if (ncap < necesita) {
            if (necesita > SIZE_MAX / sizeof(Segmento)) {
                it->error = A_ERR_MEMORIA;
                return NULL;
            }
            ncap = necesita;
        }
        Segmento *nuevo = (Segmento *)a_realloc(it->camino_buf, ncap * sizeof(Segmento));
        if (!nuevo) {
            it->error = A_ERR_MEMORIA;
            return NULL;
        }
        it->camino_buf = nuevo;
        it->camino_cap = ncap;
        it->camino.seg = nuevo;
        it->camino.cap = ncap;
    }
    return it->camino.seg + it->camino.n;
}

static Segmento *camino_reserva(Interprete *it) {
    return camino_reservar_n(it, 1);
}

static void camino_extiende(Interprete *it, Punto p) {
    it->camino.caja = rect_union(it->camino.caja, (Rect){p.x, p.y, p.x, p.y});
}

static void camino_mover(Interprete *it, double x, double y) {
    it->actual = (Punto){x, y};
    it->inicio = it->actual;
    Segmento *s = camino_reserva(it);
    if (!s) return;
    Punto p = matriz_aplica(it->estado.ctm, it->actual);
    s->tipo = SEG_MOVER;
    s->p0 = p;
    s->p1 = p;
    s->p2 = p;
    camino_extiende(it, p);
    it->camino.n++;
}

static void camino_linea(Interprete *it, double x, double y) {
    it->actual = (Punto){x, y};
    Segmento *s = camino_reserva(it);
    if (!s) return;
    Punto p = matriz_aplica(it->estado.ctm, it->actual);
    s->tipo = SEG_LINEA;
    s->p0 = p;
    s->p1 = p;
    s->p2 = p;
    camino_extiende(it, p);
    it->camino.n++;
}

// variante: 0 = c, 1 = v (primer control = punto actual), 2 = y (segundo = fin)
static void camino_curva(Interprete *it, double x1, double y1, double x2, double y2,
                         double x3, double y3, int variante) {
    Punto c1 = {x1, y1};
    Punto c2 = {x2, y2};
    Punto fin = {x3, y3};
    if (variante == 1) c1 = it->actual;
    else if (variante == 2) c2 = fin;
    Segmento *s = camino_reserva(it);
    if (!s) return;
    s->tipo = SEG_CURVA;
    Matriz ctm = it->estado.ctm;
    if (ctm.b == 0.0 && ctm.c == 0.0) {
        // Sin giro ni sesgo: cada punto sale de dos productos.
        s->p0 = (Punto){c1.x * ctm.a + ctm.e, c1.y * ctm.d + ctm.f};
        s->p1 = (Punto){c2.x * ctm.a + ctm.e, c2.y * ctm.d + ctm.f};
        s->p2 = (Punto){fin.x * ctm.a + ctm.e, fin.y * ctm.d + ctm.f};
    } else {
        s->p0 = matriz_aplica(ctm, c1);
        s->p1 = matriz_aplica(ctm, c2);
        s->p2 = matriz_aplica(ctm, fin);
    }
    camino_extiende(it, s->p0);
    camino_extiende(it, s->p1);
    camino_extiende(it, s->p2);
    it->actual = fin;
    it->camino.n++;
}

static void camino_cerrar(Interprete *it) {
    if (it->camino.n == 0) return;
    if (it->camino.seg[it->camino.n - 1].tipo == SEG_CERRAR) {
        it->actual = it->inicio;
        return;
    }
    Segmento *s = camino_reserva(it);
    if (!s) return;
    Punto p = matriz_aplica(it->estado.ctm, it->inicio);
    s->tipo = SEG_CERRAR;
    s->p0 = p;
    s->p1 = p;
    s->p2 = p;
    camino_extiende(it, p);
    it->camino.n++;
    it->actual = it->inicio;
}

static void camino_rect(Interprete *it, double x, double y, double w, double h) {
    it->actual = it->inicio = (Punto){x, y};
    Segmento *s = camino_reservar_n(it, 5);
    if (!s) return;
    Matriz ctm = it->estado.ctm;
    Punto p0 = matriz_aplica(ctm, (Punto){x, y});
    Punto p1, p2, p3;
    int diagonal = ctm.b == 0.0 && ctm.c == 0.0;
    if (diagonal) {
        // Sin giro ni sesgo: las cuatro esquinas salen de dos productos.
        double ax = ctm.a * w, ey = ctm.d * h;
        p1 = (Punto){p0.x + ax, p0.y};
        p2 = (Punto){p0.x + ax, p0.y + ey};
        p3 = (Punto){p0.x, p0.y + ey};
    } else {
        double dx = ctm.a * w, dy = ctm.b * w;
        double ex = ctm.c * h, ey = ctm.d * h;
        p1 = (Punto){p0.x + dx, p0.y + dy};
        p2 = (Punto){p0.x + dx + ex, p0.y + dy + ey};
        p3 = (Punto){p0.x + ex, p0.y + ey};
    }
    s[0] = (Segmento){SEG_MOVER, p0, p0, p0};
    s[1] = (Segmento){SEG_LINEA, p1, p1, p1};
    s[2] = (Segmento){SEG_LINEA, p2, p2, p2};
    s[3] = (Segmento){SEG_LINEA, p3, p3, p3};
    s[4] = (Segmento){SEG_CERRAR, p0, p0, p0};
    Rect caja;
    if (diagonal) {
        caja = (Rect){fmin(p0.x, p2.x), fmin(p0.y, p2.y),
                      fmax(p0.x, p2.x), fmax(p0.y, p2.y)};
    } else {
        caja = (Rect){
            fmin(fmin(p0.x, p1.x), fmin(p2.x, p3.x)),
            fmin(fmin(p0.y, p1.y), fmin(p2.y, p3.y)),
            fmax(fmax(p0.x, p1.x), fmax(p2.x, p3.x)),
            fmax(fmax(p0.y, p1.y), fmax(p2.y, p3.y)),
        };
    }
    it->camino.caja = rect_union(it->camino.caja, caja);
    it->camino.n += 5;
}

// ------------------------------------------------------------------ pintado

static void pinta(Interprete *it, int rellena, int traza, int cierra, int regla) {
    Estado *e = &it->estado;
    if (cierra) camino_cerrar(it);
    Clip clip = clip_actual(it);
    if (it->camino.n > 0) {
        if (rellena && e->hay_patron_r) {
            // Relleno con patrón: no se sustituye por el color plano vigente.
            if (it->disp->rellenar_patron) {
                PatronRelleno pr;
                pr.objeto = e->patron_r;
                pr.matriz =
                    matriz_mul(matriz_de(dget(it, e->patron_r, "Matrix")), e->ctm);
                pr.color_base = e->color_base_r;
                pr.sin_color = e->sin_color_r;
                it->disp->rellenar_patron(it->ctx, &it->camino, regla, &pr, &clip);
            }
        } else if (rellena && it->disp->rellenar)
            it->disp->rellenar(it->ctx, &it->camino, regla, e->relleno, e->opacidad_r,
                               &clip);
        if (traza && it->disp->trazar)
            it->disp->trazar(it->ctx, &it->camino, e->trazo, e->opacidad_t, e->grosor,
                             e->extremo, e->union_, e->inglete,
                             e->n_guion ? e->guion : NULL, e->n_guion, e->fase, &clip);
    }
    if (e->hay_w) {
        e->hay_w = 0;
        if (it->camino.n > 0) {
            clip_apunta(it, &it->camino, e->regla_w);
            if (it->disp->recortar)
                it->disp->recortar(it->ctx, &it->camino, e->regla_w);
        }
    }
    it->camino.n = 0;
    // Un camino gigante ya pintado (y, si hubo clip, copiado a su arena) no
    // debe retener cientos de MB: se devuelve el búfer al sistema. Los caminos
    // normales lo conservan para el siguiente pintado.
    if (it->camino_cap > 262144) {
        free(it->camino_buf);
        it->camino_buf = NULL;
        it->camino_cap = 0;
        it->camino.seg = NULL;
        it->camino.cap = 0;
    } else {
        it->camino.seg = it->camino_buf;
        it->camino.cap = it->camino_cap;
    }
    it->camino.caja = rect_vacio();
    it->actual = it->inicio = (Punto){0, 0};
    // El camino ya no se necesita, pero su búfer se reutiliza en el siguiente:
    // el clip, si lo hubo, guardó su propia copia en la arena de recortes.
}

// ------------------------------------------------------------------ texto

static void copia_nombre(char *dst, size_t cap, const char *src) {
    if (cap == 0) return;
    size_t n = src ? strlen(src) : 0;
    if (n >= cap) n = cap - 1;
    if (n) memcpy(dst, src, n);
    dst[n] = 0;
}

static int fuente_type0(const PdfObj *f) {
    const char *s = nombre_de(dict_get(f, "Subtype"));
    return s && strcmp(s, "Type0") == 0;
}

static double ancho_simple(Interprete *it, const PdfObj *f, unsigned code) {
    // Los 256 anchos de una fuente simple se resuelven una sola vez: mostrar un
    // rótulo consulta /Widths por cada carácter y el mismo objeto se repite.
    if (!it->cache_ancho_valido || it->cache_ancho_obj != f) {
        const PdfObj *first = dget(it, f, "FirstChar");
        const PdfObj *widths = dget(it, f, "Widths");
        const PdfObj *miss = dget(it, f, "MissingWidth");
        double falta = num_de(miss, 0);
        int primero = 0, nw = 0;
        if (widths && pdf_tipo(widths) == PDF_ARRAY && first && pdf_tipo(first) == PDF_NUM) {
            // FirstChar es un código de 8 bits; fuera de [0,255] no hay anchura.
            primero = entero_acotado(pdf_num(first, 0), 0, 255);
            nw = pdf_array_len(widths);
        }
        for (int i = 0; i < 256; i++) {
            double w = 0;
            int idx = i - primero;
            if (nw > 0 && idx >= 0 && idx < nw) {
                const PdfObj *o = resuelve(it, pdf_array_get(widths, idx));
                if (o && pdf_tipo(o) == PDF_NUM) w = pdf_num(o, 0);
            }
            if (w == 0) w = falta;
            if (w == 0) w = 500;
            it->cache_ancho[i] = w;
        }
        it->cache_ancho_obj = f;
        it->cache_ancho_valido = 1;
    }
    return it->cache_ancho[code & 255];
}

static double ancho_type0(Interprete *it, const PdfObj *f, unsigned code) {
    double dw = 1000;
    const PdfObj *desc = dget(it, f, "DescendantFonts");
    const PdfObj *cid = NULL;
    if (desc && pdf_tipo(desc) == PDF_ARRAY)
        cid = resuelve(it, pdf_array_get(desc, 0));
    if (cid) {
        dw = num_de(dget(it, cid, "DW"), 1000);
        const PdfObj *w = dget(it, cid, "W");
        if (w && pdf_tipo(w) == PDF_ARRAY) {
            int n = pdf_array_len(w);
            int i = 0;
            while (i + 1 < n) {
                const PdfObj *a = resuelve(it, pdf_array_get(w, i));
                if (!a || pdf_tipo(a) != PDF_NUM) {
                    i++;
                    continue;
                }
                // Los códigos de una fuente Type0 son de 16 bits.
                int c1 = entero_acotado(pdf_num(a, 0), 0, 65535);
                const PdfObj *b = resuelve(it, pdf_array_get(w, i + 1));
                if (b && pdf_tipo(b) == PDF_ARRAY) {
                    if ((int)code >= c1) {
                        int idx = (int)code - c1;
                        if (idx < pdf_array_len(b)) {
                            const PdfObj *o = resuelve(it, pdf_array_get(b, idx));
                            if (o && pdf_tipo(o) == PDF_NUM) return pdf_num(o, 0);
                        }
                    }
                    i += 2;
                } else if (b && pdf_tipo(b) == PDF_NUM && i + 2 < n) {
                    int c2 = entero_acotado(pdf_num(b, 0), 0, 65535);
                    const PdfObj *c = resuelve(it, pdf_array_get(w, i + 2));
                    if ((int)code >= c1 && (int)code <= c2 && c && pdf_tipo(c) == PDF_NUM)
                        return pdf_num(c, 0);
                    i += 3;
                } else {
                    i += 2;
                }
            }
        }
    }
    return dw;
}

static void traslada_texto(Estado *e, double tx, double ty) {
    Matriz t = {1, 0, 0, 1, tx, ty};
    e->tlm = matriz_mul(t, e->tlm);
    e->tm = e->tlm;
}

// ------------------------------------------------------------------ recorte de texto
//
// Tr 4-7 recortan con el contorno de los glifos. Se acumula en una ruta en
// coordenadas de página (con la misma matriz de texto que el dibujo) y se
// registra en el clip del intérprete, que q/Q guarda y restaura como el de W.
// En Tr 5 y 7 (trazo) se usa el contorno relleno: Recorte solo lleva una regla
// de relleno y el trazador del rasterizador no devuelve geometría, así que el
// contorno trazado no está disponible; la diferencia cabe en medio grosor de
// línea alrededor del contorno.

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

// Fuente del estado de texto, cargada una sola vez por objeto (o por nombre si
// el recurso falta). Devuelve NULL solo si no hay memoria.
static Fuente *fuente_texto(Interprete *it, const Estado *e) {
    const PdfObj *objeto = e->fuente_obj;
    for (int i = 0; i < it->n_fuentes; i++) {
        FuenteTexto *ft = &it->fuentes[i];
        if (ft->objeto != objeto) continue;
        if (!objeto && strcmp(ft->nombre, e->fuente) != 0) continue;
        return ft->fuente;
    }
    Fuente *f = NULL;
    uint8_t *datos = NULL;
    if (objeto) {
        const PdfObj *desc = pdf_dict_get(objeto, "FontDescriptor");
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
            const PdfObj *base = pdf_dict_get(objeto, "BaseFont");
            const char *nombre = base ? pdf_nombre(base) : NULL;
            f = fuente_estandar14(nombre ? nombre : "Helvetica");
        }
    } else {
        f = fuente_estandar14(e->fuente[0] ? e->fuente : "Helvetica");
    }
    if (!f) return NULL;
    if (it->n_fuentes == it->cap_fuentes) {
        int ncap = it->cap_fuentes ? it->cap_fuentes * 2 : 4;
        FuenteTexto *nf = (FuenteTexto *)a_realloc(it->fuentes, (size_t)ncap * sizeof *nf);
        if (!nf) {
            fuente_libre(f);
            free(datos);
            return NULL;
        }
        it->fuentes = nf;
        it->cap_fuentes = ncap;
    }
    FuenteTexto *ft = &it->fuentes[it->n_fuentes++];
    memset(ft, 0, sizeof *ft);
    ft->objeto = objeto;
    if (!objeto) copia_nombre(ft->nombre, sizeof ft->nombre, e->fuente);
    ft->fuente = f;
    ft->datos = datos;
    return f;
}

static void suelta_fuentes_texto(Interprete *it) {
    for (int i = 0; i < it->n_fuentes; i++) {
        fuente_libre(it->fuentes[i].fuente);
        free(it->fuentes[i].datos);
    }
    free(it->fuentes);
    it->fuentes = NULL;
    it->n_fuentes = it->cap_fuentes = 0;
}

static Segmento *contorno_reserva(Interprete *it, RutaContenido *r) {
    if (r->n < r->cap) return &r->seg[r->n];
    size_t ncap = r->cap ? r->cap * 2 : 64;
    Segmento *nuevo = (Segmento *)arena_toma(&it->arena_texto, ncap * sizeof(Segmento));
    if (!nuevo) {
        it->error = A_ERR_MEMORIA;
        return NULL;
    }
    if (r->n) memcpy(nuevo, r->seg, r->n * sizeof(Segmento));
    r->seg = nuevo;
    r->cap = ncap;
    return &r->seg[r->n];
}

static void contorno_anade(Interprete *it, RutaContenido *r, SegTipo tipo, Punto p0,
                           Punto p1, Punto p2) {
    Segmento *s = contorno_reserva(it, r);
    if (!s) return;
    s->tipo = tipo;
    s->p0 = p0;
    s->p1 = p1;
    s->p2 = p2;
    r->n++;
    r->caja = rect_union(r->caja, (Rect){p0.x, p0.y, p0.x, p0.y});
    r->caja = rect_union(r->caja, (Rect){p1.x, p1.y, p1.x, p1.y});
    r->caja = rect_union(r->caja, (Rect){p2.x, p2.y, p2.x, p2.y});
}

// Acumula en `r` los contornos de los glifos de la cadena, ya en espacio de
// página: `m` es la matriz de texto (em -> página) y el avance de cada glifo se
// aplica antes que ella, como al dibujar.
static void contorno_glifos(Interprete *it, Fuente *f, const uint8_t *s, size_t n,
                            int compuesta, const char *codificacion, Matriz m,
                            RutaContenido *r) {
    double avance = 0;
    Punto inicio = {0, 0};
    for (size_t i = 0; i < n && it->error == A_OK;) {
        int codigo, paso;
        if (compuesta && i + 1 < n) {
            codigo = ((int)s[i] << 8) | (int)s[i + 1];
            paso = 2;
        } else {
            codigo = s[i];
            paso = 1;
        }
        int unicode = codigo_unicode(codificacion, codigo);
        RutaGlifo g;
        int res = fuente_glifo(f, unicode, &g, NULL);
        if (res > 0) {
            Matriz gm = matriz_mul((Matriz){1, 0, 0, 1, avance, 0}, m);
            for (size_t k = 0; k < g.n; k++) {
                const GlifoSegmento *gs = &g.segmentos[k];
                if (gs->tipo == GLIFO_MOVER) {
                    inicio = matriz_aplica(gm, gs->destino);
                    contorno_anade(it, r, SEG_MOVER, inicio, inicio, inicio);
                } else if (gs->tipo == GLIFO_LINEA) {
                    Punto p = matriz_aplica(gm, gs->destino);
                    contorno_anade(it, r, SEG_LINEA, p, p, p);
                } else if (gs->tipo == GLIFO_CURVA) {
                    Punto c1 = matriz_aplica(gm, gs->c1);
                    Punto c2 = matriz_aplica(gm, gs->c2);
                    Punto p = matriz_aplica(gm, gs->destino);
                    contorno_anade(it, r, SEG_CURVA, c1, c2, p);
                } else {
                    contorno_anade(it, r, SEG_CERRAR, inicio, inicio, inicio);
                }
                if (it->error != A_OK) break;
            }
        } else if (res < 0) {
            it->error = A_ERR_MEMORIA;
        }
        glifo_libre(&g);
        avance += fuente_avance(f, unicode);
        i += (size_t)paso;
    }
}

static void mostrar(Interprete *it, const unsigned char *s, size_t n) {
    Estado *e = &it->estado;
    if (n == 0) return;
    Matriz esc = {e->tam_fuente * e->escala_h, 0, 0, e->tam_fuente, 0, e->subida};
    // Trm = Tfs · Tm · CTM, en ese orden: el escalado de la fuente se aplica
    // al glifo primero, luego la matriz de texto y por último la CTM.
    // (matriz_mul compone como el producto de filas: el primer operando se
    // aplica antes que el segundo.)
    Matriz matriz = matriz_mul(matriz_mul(esc, e->tm), e->ctm);
    int compuesta = e->fuente_obj == it->cache_tf_obj ? it->cache_tf_type0
                                                      : fuente_type0(e->fuente_obj);
    if (it->disp->texto) {
        Texto t;
        memset(&t, 0, sizeof t);
        t.fuente = e->fuente;
        t.fuente_obj = e->fuente_obj;
        t.tamano = e->tam_fuente;
        t.matriz = matriz;
        t.cadena = s;
        t.n = n;
        t.color = e->relleno;
        t.modo_render = e->modo_render;
        Clip clip = clip_actual(it);
        it->disp->texto(it->ctx, &t, &clip);
    }
    // Tr 4-7: el texto también recorta. Se registra en el clip del intérprete
    // (no en el estado del dispositivo) para que q/Q lo restaure como el de W.
    if (e->modo_render >= 4) {
        Fuente *f = fuente_texto(it, e);
        if (!f) {
            it->error = A_ERR_MEMORIA;
        } else {
            MarcaArena marca = arena_marca(&it->arena_texto);
            RutaContenido ruta;
            memset(&ruta, 0, sizeof ruta);
            ruta.caja = rect_vacio();
            contorno_glifos(it, f, s, n, compuesta, codificacion_de(e->fuente_obj),
                            matriz, &ruta);
            if (ruta.n > 0) {
                clip_apunta(it, &ruta, REGLA_NO_CERO);
                if (it->disp->recortar)
                    it->disp->recortar(it->ctx, &ruta, REGLA_NO_CERO);
            }
            arena_rebobina(&it->arena_texto, marca);
        }
    }
    double em = 0;
    int codigos = 0, espacios = 0;
    if (compuesta) {
        size_t i = 0;
        while (i + 1 < n) {
            unsigned c = ((unsigned)s[i] << 8) | (unsigned)s[i + 1];
            em += ancho_type0(it, e->fuente_obj, c) / 1000.0;
            if (c == 32) espacios++;
            codigos++;
            i += 2;
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            em += ancho_simple(it, e->fuente_obj, s[i]) / 1000.0;
            if (s[i] == 32) espacios++;
            codigos++;
        }
    }
    double tx =
        (em * e->tam_fuente + e->interletra * codigos + e->interpalabra * espacios) *
        e->escala_h;
    e->tm = matriz_mul((Matriz){1, 0, 0, 1, tx, 0}, e->tm);
}

static void mostrar_tj(Interprete *it, const Valor *arr) {
    if (!arr || arr->tipo != V_ARRAY) return;
    for (int i = 0; i < arr->u.lista.n; i++) {
        const Valor *v = &arr->u.lista.v[i];
        if (v->tipo == V_CADENA) {
            mostrar(it, v->u.texto.p, v->u.texto.n);
        } else if (v->tipo == V_NUM) {
            double ajuste = -v->u.num / 1000.0 * it->estado.tam_fuente * it->estado.escala_h;
            it->estado.tm = matriz_mul((Matriz){1, 0, 0, 1, ajuste, 0}, it->estado.tm);
        }
    }
}

// ------------------------------------------------------------------ estado gráfico

static int empuja_estado(Interprete *it) {
    // El clip también es estado gráfico: se guarda aquí para que Q y el cierre
    // de un Form lo restauren junto con la matriz y los colores.
    it->estado.n_recortes = it->n_recortes;
    it->estado.caja_clip = it->caja_clip;
    it->estado.marca_clip = arena_marca(&it->arena_clip);
    if (it->n_estado == it->cap_estado) {
        int ncap = it->cap_estado ? it->cap_estado * 2 : 16;
        if (ncap > 65536) {
            it->error = A_ERR_LIMITE;
            return 0;
        }
        Estado *ne = (Estado *)a_realloc(it->pila_estado, (size_t)ncap * sizeof(Estado));
        if (!ne) {
            it->error = A_ERR_MEMORIA;
            return 0;
        }
        it->pila_estado = ne;
        it->cap_estado = ncap;
    }
    it->pila_estado[it->n_estado++] = it->estado;
    return 1;
}

static void reconciliar_mascara(Interprete *it) {
    if (it->cerrando) {
        if (it->mascara_actual && it->disp->grupo_fin) it->disp->grupo_fin(it->ctx);
        it->mascara_actual = NULL;
        return;
    }
    const PdfObj *deseada = it->estado.smask;
    if (deseada == it->mascara_actual) return;
    if (it->mascara_actual && it->disp->grupo_fin) it->disp->grupo_fin(it->ctx);
    it->mascara_actual = deseada;
    if (deseada && it->disp->grupo_inicio) {
        Grupo g;
        memset(&g, 0, sizeof g);
        g.mascara = deseada;
        g.mascara_luminancia = it->estado.smask_lum;
        g.fusion = it->estado.fusion ? it->estado.fusion : "Normal";
        // El alfa no estriado (/ca) es el que usan rellenos y sombreados; el
        // estriado (/CA) sigue viajando en cada operación de trazo.
        g.alfa = it->estado.opacidad_r;
        g.caja = it->caja_clip;
        g.ctm_local = it->estado.smask_ctm;
        g.hay_bbox_local = 1;
        it->disp->grupo_inicio(it->ctx, &g);
    }
}

// Un sombreado suelto no pasa por reconciliar_mascara (no hay /SMask que abra
// grupo), pero el /BM y el /ca del ExtGState solo llegan al dispositivo por
// grupo_inicio. Si no hay grupo abierto y el estado pinta distinto de lo
// normal, se abre uno alrededor del sombreado. Devuelve si lo abrió.
static int abre_grupo_sombreado(Interprete *it) {
    if (it->mascara_actual) return 0;
    if (!it->disp->grupo_inicio || !it->disp->grupo_fin) return 0;
    const char *fusion = it->estado.fusion;
    int distinta = fusion && strcmp(fusion, "Normal") != 0;
    if (!distinta && it->estado.opacidad_r >= 1) return 0;
    Grupo g;
    memset(&g, 0, sizeof g);
    g.fusion = fusion ? fusion : "Normal";
    g.alfa = it->estado.opacidad_r;
    g.caja = it->caja_clip;
    it->disp->grupo_inicio(it->ctx, &g);
    return 1;
}

static void aplica_extgstate(Interprete *it, const PdfObj *eg) {
    Estado *e = &it->estado;
    const PdfObj *o;
    o = dget(it, eg, "CA");
    if (o && pdf_tipo(o) == PDF_NUM) e->opacidad_t = pdf_num(o, 0);
    o = dget(it, eg, "ca");
    if (o && pdf_tipo(o) == PDF_NUM) e->opacidad_r = pdf_num(o, 0);
    o = dget(it, eg, "LW");
    if (o && pdf_tipo(o) == PDF_NUM) e->grosor = pdf_num(o, 0);
    o = dget(it, eg, "LC");
    if (o && pdf_tipo(o) == PDF_NUM) e->extremo = entero_acotado(pdf_num(o, 0), 0, 2);
    o = dget(it, eg, "LJ");
    if (o && pdf_tipo(o) == PDF_NUM) e->union_ = entero_acotado(pdf_num(o, 0), 0, 2);
    o = dget(it, eg, "ML");
    if (o && pdf_tipo(o) == PDF_NUM) e->inglete = pdf_num(o, 0);
    o = dget(it, eg, "D");
    if (o && pdf_tipo(o) == PDF_ARRAY && pdf_array_len(o) >= 2) {
        const PdfObj *arr = pdf_array_get(o, 0);
        const PdfObj *fase = pdf_array_get(o, 1);
        int k = arr && pdf_tipo(arr) == PDF_ARRAY ? pdf_array_len(arr) : 0;
        if (k > 16) k = 16;
        for (int i = 0; i < k; i++) {
            const PdfObj *x = pdf_array_get(arr, i);
            e->guion[i] = x && pdf_tipo(x) == PDF_NUM ? pdf_num(x, 0) : 0;
        }
        e->n_guion = k;
        e->fase = fase && pdf_tipo(fase) == PDF_NUM ? pdf_num(fase, 0) : 0;
    }
    o = dget(it, eg, "SMask");
    if (o && pdf_tipo(o) == PDF_DICT) {
        // La máscara abre y cierra un grupo propio (ver reconciliar_mascara).
        // El /BM y el /ca del ExtGState llegan al dispositivo en grupo_inicio.
        e->smask = o;
        e->smask_ctm = e->ctm;
        const char *s = nombre_de(dget(it, o, "S"));
        e->smask_lum = !s || strcmp(s, "Alpha") != 0;
    } else if (o && pdf_tipo(o) == PDF_NOMBRE) {
        e->smask = NULL;
        e->smask_lum = 0;
    }
    o = dget(it, eg, "BM");
    if (o) {
        // /BM puede ser un nombre o un array de nombres: vale el primero (los
        // demás son alternativas para modos que el lector no soporte).
        const PdfObj *bm = pdf_tipo(o) == PDF_ARRAY ? pdf_array_get(o, 0) : o;
        const char *nombre = nombre_de(bm);
        if (nombre) e->fusion = nombre;
    }
    o = dget(it, eg, "Font");
    if (o && pdf_tipo(o) == PDF_ARRAY && pdf_array_len(o) >= 2) {
        const PdfObj *f = resuelve(it, pdf_array_get(o, 0));
        const PdfObj *tam = pdf_array_get(o, 1);
        if (f && pdf_tipo(f) == PDF_DICT) {
            e->fuente_obj = f;
            e->fuente[0] = 0;
        }
        if (tam && pdf_tipo(tam) == PDF_NUM) e->tam_fuente = pdf_num(tam, 0);
    }
    reconciliar_mascara(it);
}

static void op_cs(Interprete *it, int trazo) {
    if (it->n_pila < 1) {
        it->n_pila = 0;
        return;
    }
    Espacio esp;
    analiza_espacio_valor(it, valor_op(it, 1), &esp, 0);
    if (trazo) it->estado.esp_trazo = esp;
    else it->estado.esp_relleno = esp;
    it->n_pila--;
}

static void op_color(Interprete *it, int trazo) {
    Estado *e = &it->estado;
    const Espacio *esp = trazo ? &e->esp_trazo : &e->esp_relleno;
    if (esp->patron) {
        // Patrón: el último operando es el nombre. En el no coloreado van
        // delante sus componentes del espacio base (nb). Solo el relleno guarda
        // el patrón: el trazo no tiene operación de patrón y solo consume.
        int nb = esp->comp_base;
        if (it->n_pila < nb + 1) {
            it->n_pila = 0;
            return;
        }
        if (!trazo) {
            const Valor *v = valor_op(it, 1);
            e->patron_r = v && v->tipo == V_NOMBRE
                              ? recurso(it, "Pattern", (const char *)v->u.texto.p)
                              : NULL;
            e->sin_color_r = nb > 0;
            e->color_base_r = (Color){0, 0, 0, 1};
            if (nb > 0) {
                double comp[4] = {0, 0, 0, 0};
                for (int i = 0; i < nb && i < 4; i++) comp[i] = num_op(it, nb + 1 - i);
                Espacio base;
                memset(&base, 0, sizeof base);
                base.tipo = esp->tipo_base;
                base.componentes = esp->comp_base;
                base.paleta = esp->paleta;
                base.n_paleta = esp->n_paleta;
                base.hival = esp->hival;
                e->color_base_r = color_de(&base, comp, nb);
            }
            e->hay_patron_r = 1;
        }
        it->n_pila -= nb + 1;
        return;
    }
    int nc = esp->componentes;
    if (nc <= 0) {
        if (it->n_pila >= 1) it->n_pila--;
        return;
    }
    if (it->n_pila < nc) {
        it->n_pila = 0;
        return;
    }
    double comp[4] = {0, 0, 0, 0};
    for (int i = 0; i < nc && i < 4; i++) comp[i] = num_op(it, nc - i);
    Color c = color_de(esp, comp, nc);
    if (trazo) e->trazo = c;
    else {
        e->relleno = c;
        e->hay_patron_r = 0;
    }
    it->n_pila -= nc;
}

// ------------------------------------------------------------------ marcos

static int empuja_marco(Interprete *it, const uint8_t *datos, size_t n,
                        const PdfObj *recursos, int cierra_q, int cierra_grupo,
                        int n_estado_base, int n_pila_base, int profundo,
                        int datos_libres) {
    if (it->n_marcos == it->cap_marcos) {
        int ncap = it->cap_marcos ? it->cap_marcos * 2 : 8;
        Marco *nm = (Marco *)a_realloc(it->marcos, (size_t)ncap * sizeof(Marco));
        if (!nm) {
            it->error = A_ERR_MEMORIA;
            return 0;
        }
        it->marcos = nm;
        it->cap_marcos = ncap;
    }
    Marco *m = &it->marcos[it->n_marcos++];
    memset(m, 0, sizeof *m);
    m->lex.datos = datos;
    m->lex.n = n;
    m->lex.pos = 0;
    m->lex.arena = &it->arena;
    m->lex.nombres = &it->nombres;
    m->lex.datos_libres = datos_libres;
    m->recursos = recursos;
    m->cierra_q = cierra_q;
    m->cierra_grupo = cierra_grupo;
    m->n_estado_base = n_estado_base;
    m->n_pila_base = n_pila_base;
    m->profundo = profundo;
    m->datos_libres = datos_libres;
    return 1;
}

static void cierra_marco(Interprete *it) {
    Marco *m = &it->marcos[it->n_marcos - 1];
    int cierra_q = m->cierra_q;
    int cierra_grupo = m->cierra_grupo;
    int base = m->n_estado_base;
    int pila = m->n_pila_base;
    if (m->datos_libres) free((void *)m->lex.datos);
    it->n_marcos--;
    if (cierra_q) {
        if (it->n_estado > base) {
            it->estado = it->pila_estado[base];
            it->n_estado = base;
        }
        if (it->n_pila > pila) it->n_pila = pila;
        // Restaura el clip que había al entrar (lo mismo que hace Q).
        it->n_recortes = it->estado.n_recortes;
        it->caja_clip = it->estado.caja_clip;
        arena_rebobina(&it->arena_clip, it->estado.marca_clip);
        reconciliar_mascara(it);
    }
    if (cierra_grupo && it->disp->grupo_fin) it->disp->grupo_fin(it->ctx);
}

// ------------------------------------------------------------------ XObjects

static void hacer_xobject(Interprete *it, const char *nombre) {
    if (it->disp->saltando && it->disp->saltando(it->ctx)) return;
    // Caché directa de 8 entradas: los diccionarios /Resources no cambian
    // durante la vida de Interprete y `nombre` viene internado, así que
    // (recursos del marco, puntero del nombre) identifica el recurso.
    const PdfObj *rec_marco =
        it->n_marcos > 0 ? it->marcos[it->n_marcos - 1].recursos : NULL;
    unsigned h =
        (unsigned)((((uintptr_t)nombre >> 3) ^ ((uintptr_t)rec_marco >> 4)) & 7u);
    const PdfObj *xo;
    if (it->cache_xo_rec[h] == rec_marco && it->cache_xo_ptr[h] != NULL &&
        it->cache_xo_ptr[h] == (const unsigned char *)nombre &&
        it->cache_xo_obj[h] != NULL) {
        xo = it->cache_xo_obj[h];
    } else {
        xo = recurso(it, "XObject", nombre);
        if (xo) {
            it->cache_xo_rec[h] = rec_marco;
            it->cache_xo_ptr[h] = (const unsigned char *)nombre;
            it->cache_xo_obj[h] = xo;
        }
    }
    if (!xo) return;
    const char *sub = nombre_de(dget(it, xo, "Subtype"));
    if (sub && !strcmp(sub, "Image")) {
        if (it->disp->imagen) {
            ImagenPintada im;
            memset(&im, 0, sizeof im);
            im.objeto = xo;
            im.matriz = it->estado.ctm;
            Clip clip = clip_actual(it);
            it->disp->imagen(it->ctx, &im, &clip);
        }
        return;
    }
    if (!sub || strcmp(sub, "Form") != 0) return;  // los PostScript no se dibujan
    int prof = it->marcos[it->n_marcos - 1].profundo + 1;
    if (prof > it->profundidad_maxima) {
        it->error = A_ERR_LIMITE;
        return;
    }
    size_t n = 0;
    const uint8_t *datos = NULL;
    int datos_libres = 0;
    if (!cache_busca(&it->cache, xo, &datos, &n)) {
        uint8_t *d = pdf_stream(xo, &n);
        if (!d) return;
        datos = d;
        // Si la caché lo admite, es dueña del flujo y el marco no lo libera;
        // si no, lo libera cierra_marco al salir del Form.
        datos_libres = !cache_guarda(&it->cache, xo, d, n);
    }

    int n_estado_base = it->n_estado;
    int n_pila_base = it->n_pila;
    if (!empuja_estado(it)) {
        if (datos_libres) free((void *)datos);
        return;
    }
    Estado *e = &it->estado;
    e->ctm = matriz_mul(matriz_de(dget(it, xo, "Matrix")), e->ctm);

    Rect caja = {0, 0, 0, 0};
    int hay_caja = rect_de(dget(it, xo, "BBox"), &caja);
    int form_recortado = 0;
    if (hay_caja) {
        Rect caja_pag = rect_transforma(e->ctm, caja);
        Rect inter = rect_interseca(it->caja_clip, caja_pag);
        if (rect_vacio_p(inter) || inter.x1 <= inter.x0 || inter.y1 <= inter.y0) {
            if (datos_libres) free((void *)datos);
            it->estado = it->pila_estado[n_estado_base];
            it->n_estado = n_estado_base;
            it->n_pila = n_pila_base;
            it->n_recortes = it->estado.n_recortes;
            it->caja_clip = it->estado.caja_clip;
            arena_rebobina(&it->arena_clip, it->estado.marca_clip);
            return;
        }
        double aw = caja_pag.x1 - caja_pag.x0, ah = caja_pag.y1 - caja_pag.y0;
        if (aw > 0 && ah > 0) {
            double iw = inter.x1 - inter.x0, ih = inter.y1 - inter.y0;
            if (iw < aw * 0.90 || ih < ah * 0.90) form_recortado = 1;
        }
        // Si es un Form aislado sin máscara, se dibuja contra su propio /BBox
        // sin recortarlo a la ventana del padre: así una copia parcialmente
        // visible en un borde puede guardarse completa en la caché de texturas,
        // y el dispositivo recorta al componer.
        const PdfObj *grp_pre = dget(it, xo, "Group");
        if (form_recortado && grp_pre && pdf_tipo(grp_pre) == PDF_DICT &&
            bool_de(dget(it, grp_pre, "I"), 0) && !it->estado.smask) {
            it->caja_clip = caja_pag;
            form_recortado = 0;
        }
        RutaContenido ru;
        memset(&ru, 0, sizeof ru);
        ru.caja = rect_vacio();
        // Rectángulo de la caja tal cual (se transforma punto a punto).
        Punto esq[4] = {{caja.x0, caja.y0}, {caja.x1, caja.y0},
                        {caja.x1, caja.y1}, {caja.x0, caja.y1}};
        Segmento segs[5];
        for (int i = 0; i < 5; i++) {
            Punto p = matriz_aplica(e->ctm, esq[i & 3]);
            if (i == 0) segs[i].tipo = SEG_MOVER;
            else if (i == 4) segs[i].tipo = SEG_CERRAR;
            else segs[i].tipo = SEG_LINEA;
            segs[i].p0 = p;
            segs[i].p1 = p;
            segs[i].p2 = p;
            ru.caja = rect_union(ru.caja, (Rect){p.x, p.y, p.x, p.y});
        }
        ru.seg = segs;
        ru.n = 5;
        ru.cap = 5;
        clip_apunta(it, &ru, REGLA_NO_CERO);
        if (it->disp->recortar) it->disp->recortar(it->ctx, &ru, REGLA_NO_CERO);
    }

    int grupo = 0;
    const PdfObj *g = dget(it, xo, "Group");
    if (g && pdf_tipo(g) == PDF_DICT && it->disp->grupo_inicio) {
        const char *st = nombre_de(dget(it, g, "S"));
        if (!st || !strcmp(st, "Transparency")) {
            Grupo gr;
            memset(&gr, 0, sizeof gr);
            const char *bm = nombre_de(dget(it, g, "BM"));
            if (!it->mascara_actual) {
                // Sin grupo de máscara exterior: el /BM y el /ca vigentes son
                // los del grupo (el del Form si no hay estado que los fije).
                gr.fusion = (it->estado.fusion && it->estado.fusion[0])
                                ? it->estado.fusion
                                : (bm ? bm : "Normal");
                gr.alfa = it->estado.opacidad_r;
            } else {
                // reconciliar_mascara() ya abrió un grupo exterior con la
                // máscara que lleva /BM y /ca: no se aplican otra vez aquí.
                gr.fusion = "Normal";
                gr.alfa = 1.0;
            }
            gr.aislado = bool_de(dget(it, g, "I"), 0);
            gr.knockout = bool_de(dget(it, g, "K"), 0);
            gr.mascara = NULL;  // la máscara suave se entrega como grupo propio
            gr.caja = hay_caja ? rect_transforma(e->ctm, caja) : it->caja_clip;
            gr.objeto = xo;
            gr.bbox_local = caja;
            gr.hay_bbox_local = hay_caja;
            gr.ctm_local = e->ctm;
            gr.recortado = form_recortado;
            it->disp->grupo_inicio(it->ctx, &gr);
            grupo = 1;
            // ISO 32000 11.6.4.4: en un grupo de transparencia, /ca, /CA y /BM
            // se aplican al componer el grupo entero, no se multiplican dentro.
            it->estado.opacidad_r = 1.0;
            it->estado.opacidad_t = 1.0;
            it->estado.fusion = "Normal";
            if (it->disp->saltando && it->disp->saltando(it->ctx)) {
                if (datos_libres) free((void *)datos);
                if (it->n_estado > n_estado_base) {
                    it->estado = it->pila_estado[n_estado_base];
                    it->n_estado = n_estado_base;
                }
                if (it->n_pila > n_pila_base) it->n_pila = n_pila_base;
                it->n_recortes = it->estado.n_recortes;
                it->caja_clip = it->estado.caja_clip;
                arena_rebobina(&it->arena_clip, it->estado.marca_clip);
                reconciliar_mascara(it);
                if (it->disp->grupo_fin) it->disp->grupo_fin(it->ctx);
                return;
            }
        }
    }

    const PdfObj *rec = dget(it, xo, "Resources");
    if (!rec) rec = it->marcos[it->n_marcos - 1].recursos;
    if (!empuja_marco(it, datos, n, rec, 1, grupo, n_estado_base, n_pila_base, prof,
                      datos_libres) &&
        datos_libres)
        free((void *)datos);
}

// ------------------------------------------------------------------ imágenes inline

typedef struct {
    char clave[12];
    int es_num;
    double num;
    char nombre[32];
} EntradaInline;

static void consume_valor(Lexico *l, Token *t) {
    if (t->tipo == T_ARRAY_INI) {
        int nivel = 1;
        while (nivel > 0 && lexico_siguiente(l, t) == 1) {
            if (t->tipo == T_ARRAY_INI) nivel++;
            else if (t->tipo == T_ARRAY_FIN) nivel--;
        }
    } else if (t->tipo == T_DICT_INI) {
        int nivel = 1;
        while (nivel > 0 && lexico_siguiente(l, t) == 1) {
            if (t->tipo == T_DICT_INI) nivel++;
            else if (t->tipo == T_DICT_FIN) nivel--;
        }
    }
}

static int imagen_inline(Interprete *it, Lexico *l) {
    EntradaInline ent[24];
    int n = 0;
    Token t;
    for (;;) {
        if (lexico_siguiente(l, &t) != 1) return 0;
        if (t.tipo == T_OPERADOR && t.clave == CLAVE2('I', 'D')) break;
        if (t.tipo == T_NOMBRE) {
            char clave[12];
            size_t cn = t.n < 11 ? t.n : 11;
            memcpy(clave, t.texto, cn);
            clave[cn] = 0;
            if (lexico_siguiente(l, &t) != 1) return 0;
            if (t.tipo == T_OPERADOR && t.clave == CLAVE2('I', 'D')) break;
            if (t.tipo == T_ARRAY_INI || t.tipo == T_DICT_INI) consume_valor(l, &t);
            if (n < 24) {
                memset(&ent[n], 0, sizeof ent[n]);
                memcpy(ent[n].clave, clave, cn + 1);
                if (t.tipo == T_NUM) {
                    ent[n].es_num = 1;
                    ent[n].num = t.num;
                } else if (t.tipo == T_NOMBRE) {
                    size_t nn = t.n < 31 ? t.n : 31;
                    memcpy(ent[n].nombre, t.texto, nn);
                    ent[n].nombre[nn] = 0;
                }
                n++;
            }
        }
    }
    // El espacio en blanco que sigue a ID no es dato.
    if (l->pos < l->n && es_espacio(l->datos[l->pos])) {
        unsigned char c = l->datos[l->pos++];
        if (c == '\r' && l->pos < l->n && l->datos[l->pos] == '\n') l->pos++;
    }
    size_t ini = l->pos;
    size_t fin = l->n;
    for (size_t i = ini + 1; i + 1 < l->n; i++) {
        if (l->datos[i] == 'E' && l->datos[i + 1] == 'I' && es_espacio(l->datos[i - 1]) &&
            (i + 2 >= l->n || es_espacio(l->datos[i + 2]))) {
            fin = i;
            break;
        }
    }
    size_t pos_fin = fin < l->n ? fin + 2 : l->n;
    while (fin > ini && es_espacio(l->datos[fin - 1])) fin--;
    l->pos = pos_fin;

    double ancho = 0, alto = 0, bpc = 8;
    const char *cs = "G";
    const char *filtro = NULL;
    int con_mascara = 0;
    for (int i = 0; i < n; i++) {
        const char *k = ent[i].clave;
        if (!strcmp(k, "W") && ent[i].es_num) ancho = ent[i].num;
        else if (!strcmp(k, "H") && ent[i].es_num) alto = ent[i].num;
        else if (!strcmp(k, "BPC") && ent[i].es_num) bpc = ent[i].num;
        else if (!strcmp(k, "CS")) cs = ent[i].nombre;
        else if (!strcmp(k, "F")) filtro = ent[i].nombre;
        else if (!strcmp(k, "IM") && ent[i].es_num) con_mascara = ent[i].num != 0;
    }
    int comp = 1;
    if (!strcmp(cs, "RGB") || !strcmp(cs, "DeviceRGB")) comp = 3;
    else if (!strcmp(cs, "CMYK") || !strcmp(cs, "DeviceCMYK")) comp = 4;
    if (it->disp->imagen) {
        ImagenPintada im;
        memset(&im, 0, sizeof im);
        im.datos = l->datos + ini;
        im.n_datos = fin - ini;
        // Dimensiones: solo positivas; un valor enorme o no finito se acota
        // antes del cast (que sería indefinido). BPC solo admite 1/2/4/8/16.
        im.ancho = ancho > 0 ? entero_acotado(ancho, 1, INT32_MAX) : 0;
        im.alto = alto > 0 ? entero_acotado(alto, 1, INT32_MAX) : 0;
        im.bpc = 8;
        if (bpc == 1 || bpc == 2 || bpc == 4 || bpc == 8 || bpc == 16) im.bpc = (int)bpc;
        im.componentes = comp;
        im.filtro = filtro;
        im.con_mascara = con_mascara;
        im.matriz = it->estado.ctm;
        Clip clip = clip_actual(it);
        it->disp->imagen(it->ctx, &im, &clip);
    }
    return 1;
}

// ------------------------------------------------------------------ operadores

// q y Q también los usa bucle_rapido(): el estado es un struct por valor
// dentro de Interprete, así que &it->estado no cambia al restaurarlo.
static void op_q(Interprete *it) {
    empuja_estado(it);
}

static void op_Q(Interprete *it) {
    // Suelo: el estado que guardó el Form al entrar. Un Q de más no puede
    // sacar del estado del Form que lo contiene.
    int suelo = it->n_marcos > 0 ? it->marcos[it->n_marcos - 1].n_estado_base : 0;
    if (it->n_estado > suelo) {
        it->n_estado--;
        it->estado = it->pila_estado[it->n_estado];
        it->n_recortes = it->estado.n_recortes;
        it->caja_clip = it->estado.caja_clip;
        arena_rebobina(&it->arena_clip, it->estado.marca_clip);
        reconciliar_mascara(it);
    }
}

static void ejecuta(Interprete *it, const Token *t) {
    Estado *e = &it->estado;
    switch (t->clave) {
    // ------------------------------------------------------------ estado
    case CLAVE1('q'):
        op_q(it);
        break;
    case CLAVE1('Q'):
        op_Q(it);
        break;
    case CLAVE2('c', 'm'):
        if (it->n_pila >= 6) {
            Matriz m = {num_op(it, 6), num_op(it, 5), num_op(it, 4),
                        num_op(it, 3), num_op(it, 2), num_op(it, 1)};
            e->ctm = matriz_mul(m, e->ctm);
            it->n_pila -= 6;
        } else {
            it->n_pila = 0;
        }
        break;
    case CLAVE1('w'):
        if (it->n_pila >= 1) {
            e->grosor = num_op(it, 1);
            it->n_pila--;
        }
        break;
    case CLAVE1('J'):
        if (it->n_pila >= 1) {
            e->extremo = entero_acotado(num_op(it, 1), 0, 2);
            it->n_pila--;
        }
        break;
    case CLAVE1('j'):
        if (it->n_pila >= 1) {
            e->union_ = entero_acotado(num_op(it, 1), 0, 2);
            it->n_pila--;
        }
        break;
    case CLAVE1('M'):
        if (it->n_pila >= 1) {
            e->inglete = num_op(it, 1);
            it->n_pila--;
        }
        break;
    case CLAVE1('d'):
        if (it->n_pila >= 2) {
            const Valor *arr = valor_op(it, 2);
            e->fase = num_op(it, 1);
            e->n_guion = 0;
            if (arr && arr->tipo == V_ARRAY) {
                int k = arr->u.lista.n;
                if (k > 16) k = 16;
                for (int i = 0; i < k; i++)
                    e->guion[i] =
                        arr->u.lista.v[i].tipo == V_NUM ? arr->u.lista.v[i].u.num : 0;
                e->n_guion = k;
            }
            it->n_pila -= 2;
        } else {
            it->n_pila = 0;
        }
        break;
    case CLAVE2('r', 'i'):
    case CLAVE1('i'):
        if (it->n_pila >= 1) it->n_pila--;
        break;
    case CLAVE2('g', 's'):
        if (it->n_pila >= 1) {
            const Valor *v = valor_op(it, 1);
            if (v && v->tipo == V_NOMBRE) {
                const PdfObj *eg = recurso(it, "ExtGState", (const char *)v->u.texto.p);
                if (eg) aplica_extgstate(it, eg);
            }
            it->n_pila--;
        }
        break;

    // ------------------------------------------------------------ color
    case CLAVE1('g'):
        if (it->n_pila >= 1) {
            e->relleno = color_gris(num_op(it, 1));
            e->hay_patron_r = 0;
            it->n_pila--;
        }
        break;
    case CLAVE1('G'):
        if (it->n_pila >= 1) {
            e->trazo = color_gris(num_op(it, 1));
            it->n_pila--;
        }
        break;
    case CLAVE2('r', 'g'):
        if (it->n_pila >= 3) {
            e->relleno = color_rgb(num_op(it, 3), num_op(it, 2), num_op(it, 1));
            e->hay_patron_r = 0;
            it->n_pila -= 3;
        }
        break;
    case CLAVE2('R', 'G'):
        if (it->n_pila >= 3) {
            e->trazo = color_rgb(num_op(it, 3), num_op(it, 2), num_op(it, 1));
            it->n_pila -= 3;
        }
        break;
    case CLAVE1('k'):
        if (it->n_pila >= 4) {
            e->relleno = color_cmyk(num_op(it, 4), num_op(it, 3), num_op(it, 2),
                                    num_op(it, 1));
            e->hay_patron_r = 0;
            it->n_pila -= 4;
        }
        break;
    case CLAVE1('K'):
        if (it->n_pila >= 4) {
            e->trazo = color_cmyk(num_op(it, 4), num_op(it, 3), num_op(it, 2),
                                  num_op(it, 1));
            it->n_pila -= 4;
        }
        break;
    case CLAVE2('c', 's'):
        op_cs(it, 0);
        break;
    case CLAVE2('C', 'S'):
        op_cs(it, 1);
        break;
    case CLAVE2('s', 'c'):
    case CLAVE3('s', 'c', 'n'):
        op_color(it, 0);
        break;
    case CLAVE2('S', 'C'):
    case CLAVE3('S', 'C', 'N'):
        op_color(it, 1);
        break;

    // ------------------------------------------------------------ texto
    case CLAVE2('B', 'T'):
        e->tm = e->tlm = matriz_identidad();
        break;
    case CLAVE2('E', 'T'):
        break;
    case CLAVE2('T', 'f'):
        if (it->n_pila >= 2) {
            const Valor *v = valor_op(it, 2);
            if (v && v->tipo == V_NOMBRE) {
                const unsigned char *nombre = v->u.texto.p;
                const PdfObj *rec = it->n_marcos > 0
                                        ? it->marcos[it->n_marcos - 1].recursos
                                        : NULL;
                // /F1 se repite millones de veces con los mismos recursos y el
                // nombre viene internado: comparar el puntero basta, sin
                // strlen ni strcmp, y cache_tf_len evita el strlen al copiar.
                if (it->cache_tf_rec == rec && it->cache_tf_ptr == nombre) {
                    memcpy(e->fuente, it->cache_tf_nombre, it->cache_tf_len + 1);
                    e->fuente_obj = it->cache_tf_obj;
                } else {
                    size_t nn = strlen((const char *)nombre);
                    copia_nombre(e->fuente, sizeof e->fuente, (const char *)nombre);
                    e->fuente_obj = recurso(it, "Font", (const char *)nombre);
                    if (nn < sizeof it->cache_tf_nombre) {
                        memcpy(it->cache_tf_nombre, nombre, nn + 1);
                        it->cache_tf_rec = rec;
                        it->cache_tf_ptr = nombre;
                        it->cache_tf_len = nn;
                        it->cache_tf_obj = e->fuente_obj;
                        it->cache_tf_type0 = fuente_type0(e->fuente_obj);
                    } else {
                        it->cache_tf_rec = NULL;  // nombre largo: sin caché
                        it->cache_tf_ptr = NULL;
                    }
                }
            }
            e->tam_fuente = num_op(it, 1);
            it->n_pila -= 2;
        }
        break;
    case CLAVE2('T', 'd'):
        if (it->n_pila >= 2) {
            traslada_texto(e, num_op(it, 2), num_op(it, 1));
            it->n_pila -= 2;
        }
        break;
    case CLAVE2('T', 'D'):
        if (it->n_pila >= 2) {
            double ty = num_op(it, 1);
            e->leading = -ty;
            traslada_texto(e, num_op(it, 2), ty);
            it->n_pila -= 2;
        }
        break;
    case CLAVE2('T', 'm'):
        if (it->n_pila >= 6) {
            e->tm = e->tlm = (Matriz){num_op(it, 6), num_op(it, 5), num_op(it, 4),
                                      num_op(it, 3), num_op(it, 2), num_op(it, 1)};
            it->n_pila -= 6;
        }
        break;
    case CLAVE2('T', '*'):
        traslada_texto(e, 0, -e->leading);
        break;
    case CLAVE2('T', 'L'):
        if (it->n_pila >= 1) {
            e->leading = num_op(it, 1);
            it->n_pila--;
        }
        break;
    case CLAVE2('T', 'c'):
        if (it->n_pila >= 1) {
            e->interletra = num_op(it, 1);
            it->n_pila--;
        }
        break;
    case CLAVE2('T', 'w'):
        if (it->n_pila >= 1) {
            e->interpalabra = num_op(it, 1);
            it->n_pila--;
        }
        break;
    case CLAVE2('T', 'z'):
        if (it->n_pila >= 1) {
            e->escala_h = num_op(it, 1) / 100.0;
            it->n_pila--;
        }
        break;
    case CLAVE2('T', 's'):
        if (it->n_pila >= 1) {
            e->subida = num_op(it, 1);
            it->n_pila--;
        }
        break;
    case CLAVE2('T', 'r'):
        if (it->n_pila >= 1) {
            e->modo_render = entero_acotado(num_op(it, 1), 0, 7);
            it->n_pila--;
        }
        break;
    case CLAVE2('T', 'j'):
        if (it->n_pila >= 1) {
            const Valor *v = valor_op(it, 1);
            if (v && v->tipo == V_CADENA) mostrar(it, v->u.texto.p, v->u.texto.n);
            it->n_pila--;
        }
        break;
    case CLAVE2('T', 'J'):
        if (it->n_pila >= 1) {
            mostrar_tj(it, valor_op(it, 1));
            it->n_pila--;
        }
        break;
    case CLAVE1('\''):
        if (it->n_pila >= 1) {
            const Valor *v = valor_op(it, 1);
            traslada_texto(e, 0, -e->leading);
            if (v && v->tipo == V_CADENA) mostrar(it, v->u.texto.p, v->u.texto.n);
            it->n_pila--;
        }
        break;
    case CLAVE1('"'):
        if (it->n_pila >= 3) {
            const Valor *v = valor_op(it, 1);
            e->interpalabra = num_op(it, 3);
            e->interletra = num_op(it, 2);
            traslada_texto(e, 0, -e->leading);
            if (v && v->tipo == V_CADENA) mostrar(it, v->u.texto.p, v->u.texto.n);
            it->n_pila -= 3;
        }
        break;

    // ------------------------------------------------------------ camino
    case CLAVE1('m'):
        if (it->n_pila >= 2) {
            camino_mover(it, num_operando(it, 2), num_operando(it, 1));
            it->n_pila -= 2;
        }
        break;
    case CLAVE1('l'):
        if (it->n_pila >= 2) {
            camino_linea(it, num_operando(it, 2), num_operando(it, 1));
            it->n_pila -= 2;
        }
        break;
    case CLAVE1('c'):
        if (it->n_pila >= 6) {
            camino_curva(it, num_op(it, 6), num_op(it, 5), num_op(it, 4), num_op(it, 3),
                         num_op(it, 2), num_op(it, 1), 0);
            it->n_pila -= 6;
        }
        break;
    case CLAVE1('v'):
        if (it->n_pila >= 4) {
            camino_curva(it, 0, 0, num_op(it, 4), num_op(it, 3), num_op(it, 2),
                         num_op(it, 1), 1);
            it->n_pila -= 4;
        }
        break;
    case CLAVE1('y'):
        if (it->n_pila >= 4) {
            camino_curva(it, num_op(it, 4), num_op(it, 3), 0, 0, num_op(it, 2),
                         num_op(it, 1), 2);
            it->n_pila -= 4;
        }
        break;
    case CLAVE1('h'):
        camino_cerrar(it);
        break;
    case CLAVE2('r', 'e'):
        if (it->n_pila >= 4) {
            camino_rect(it, num_operando(it, 4), num_operando(it, 3),
                        num_operando(it, 2), num_operando(it, 1));
            it->n_pila -= 4;
        }
        break;

    // ------------------------------------------------------------ pintado
    case CLAVE1('f'):
    case CLAVE1('F'):
        pinta(it, 1, 0, 0, REGLA_NO_CERO);
        break;
    case CLAVE2('f', '*'):
        pinta(it, 1, 0, 0, REGLA_PAR);
        break;
    case CLAVE1('S'):
        pinta(it, 0, 1, 0, REGLA_NO_CERO);
        break;
    case CLAVE1('s'):
        pinta(it, 0, 1, 1, REGLA_NO_CERO);
        break;
    case CLAVE1('B'):
        pinta(it, 1, 1, 0, REGLA_NO_CERO);
        break;
    case CLAVE2('B', '*'):
        pinta(it, 1, 1, 0, REGLA_PAR);
        break;
    case CLAVE1('b'):
        pinta(it, 1, 1, 1, REGLA_NO_CERO);
        break;
    case CLAVE2('b', '*'):
        pinta(it, 1, 1, 1, REGLA_PAR);
        break;
    case CLAVE1('n'):
        pinta(it, 0, 0, 0, REGLA_NO_CERO);
        break;
    case CLAVE1('W'):
        e->hay_w = 1;
        e->regla_w = REGLA_NO_CERO;
        break;
    case CLAVE2('W', '*'):
        e->hay_w = 1;
        e->regla_w = REGLA_PAR;
        break;

    // ------------------------------------------------------------ objetos
    case CLAVE2('D', 'o'):
        if (it->n_pila >= 1) {
            const Valor *v = valor_op(it, 1);
            if (v && v->tipo == V_NOMBRE) hacer_xobject(it, (const char *)v->u.texto.p);
            it->n_pila--;
        }
        break;
    case CLAVE2('s', 'h'):
        if (it->n_pila >= 1) {
            const Valor *v = valor_op(it, 1);
            if (v && v->tipo == V_NOMBRE && it->disp->sombreado) {
                const PdfObj *s = recurso(it, "Shading", (const char *)v->u.texto.p);
                if (s) {
                    int grupo = abre_grupo_sombreado(it);
                    Sombreado so;
                    so.objeto = s;
                    so.matriz = e->ctm;
                    Clip clip = clip_actual(it);
                    it->disp->sombreado(it->ctx, &so, &clip);
                    if (grupo) it->disp->grupo_fin(it->ctx);
                }
            }
            it->n_pila--;
        }
        break;

    // ------------------------------------------------------------ varios
    case CLAVE2('M', 'P'):
        if (it->n_pila >= 1) it->n_pila--;
        break;
    case CLAVE2('D', 'P'):
        if (it->n_pila >= 2) it->n_pila -= 2;
        break;
    case CLAVE3('B', 'M', 'C'):
        if (it->n_pila >= 1) it->n_pila--;
        break;
    case CLAVE3('B', 'D', 'C'):
        if (it->n_pila >= 2) it->n_pila -= 2;
        break;
    case CLAVE3('E', 'M', 'C'):
        break;
    case CLAVE2('B', 'X'):
    case CLAVE2('E', 'X'):
        break;
    case CLAVE2('d', '0'):
        if (it->n_pila >= 2) it->n_pila -= 2;
        break;
    case CLAVE2('d', '1'):
        if (it->n_pila >= 6) it->n_pila -= 6;
        break;
    case CLAVE2('E', 'I'):
        break;  // resto de una imagen inline ya consumida
    default:
        it->n_pila = 0;  // operador desconocido: se descartan sus operandos
        break;
    }
}

// ------------------------------------------------------------------ bucle rápido
//
// Los flujos de los monstruos son millones de sentencias "números operador" con
// la pila vacía. bucle_rapido reconoce las más comunes sin tokenizar: lee los
// operandos directamente del flujo y ejecuta el operador, sin empujar Valores
// ni construir Tokens. Lo que no reconoce vuelve a bucle() tal cual: los
// números ya leídos se empujan a la pila y l->pos queda al inicio del token no
// manejado, así que el intérprete general sigue desde ahí con el mismo estado
// y el mismo recuento de operaciones.

static int inicio_numero(unsigned char c) {
    return (c >= '0' && c <= '9') || c == '-' || c == '+' || c == '.';
}

// Lee un número decimal simple en [*pp, len) y lo deja en *out. Es la misma
// gramática y el mismo redondeo que la fase rápida de lee_numero(): signo
// opcional, dígitos enteros (hasta 15), punto opcional con hasta 9 decimales
// (dígitos totales < 18) y terminador blanco, delimitador o fin. Si algo no
// encaja (exponente, segundo punto, demasiados dígitos...), no consume nada y
// devuelve 0: bucle() lo leerá con lee_numero() y hará lo mismo de siempre.
static int numero_rapido(const uint8_t *datos, size_t len, size_t *pp, double *out) {
    size_t pos = *pp;
    int neg = 0;
    if (pos < len) {
        if (datos[pos] == '-') { neg = 1; pos++; }
        else if (datos[pos] == '+') { pos++; }
    }
    uint64_t mant = 0;
    int digitos = 0;
    while (pos < len && digitos < 15) {
        unsigned d = datos[pos] - '0';
        if (d > 9) break;
        mant = mant * 10u + d;
        digitos++;
        pos++;
    }
    if (pos < len && datos[pos] == '.' && digitos < 15) {
        size_t q = pos + 1;
        uint64_t m = mant;
        int frac_f = 0;
        while (q < len && frac_f < 9 && digitos + frac_f < 18) {
            unsigned d = datos[q] - '0';
            if (d > 9) break;
            m = m * 10u + d;
            frac_f++;
            q++;
        }
        if (frac_f > 0 &&
            (q >= len || ES_ESPACIO[datos[q]] || es_delimitador(datos[q]))) {
            double v = (double)m / POT10[frac_f];
            *out = neg ? -v : v;
            *pp = q;
            return 1;
        }
        return 0;
    }
    if (digitos > 0 &&
        (pos >= len || ES_ESPACIO[datos[pos]] || es_delimitador(datos[pos]))) {
        double v = (double)mant;
        *out = neg ? -v : v;
        *pp = pos;
        return 1;
    }
    return 0;
}

// Decodifica un <hex> simple en out: solo dígitos hexadecimales y blancos,
// cerrado con '>' antes del fin del flujo y de longitud <= max_out. Sigue la
// regla de lee_cadena_hex(): los blancos se saltan y un número impar de dígitos
// se completa con un cero final (nibble bajo). Si algo no encaja (otro
// carácter, fin sin '>', demasiado largo) devuelve 0 sin consumir nada: quien
// llama vuelve a bucle() con el flujo intacto.
static int decodificar_hex_rapido(const uint8_t *p, const uint8_t *fin, uint8_t *out,
                                  size_t max_out, size_t *out_len,
                                  const uint8_t **fin_hex) {
    const uint8_t *q = p + 1;  // tras '<'
    int alto = -1;
    size_t n = 0;
    while (q < fin && *q != '>') {
        if (ES_ESPACIO[*q]) {
            q++;
            continue;
        }
        int v = hex_valor(*q);
        if (v < 0) return 0;
        q++;
        if (alto < 0) {
            alto = v;
        } else {
            if (n >= max_out) return 0;
            out[n++] = (uint8_t)((alto << 4) | v);
            alto = -1;
        }
    }
    if (q >= fin) return 0;  // sin '>' de cierre
    if (alto >= 0) {
        if (n >= max_out) return 0;
        out[n++] = (uint8_t)(alto << 4);
    }
    *out_len = n;
    *fin_hex = q + 1;
    return 1;
}

// Devuelve los `nn` operandos ya leídos a la pila y deja l->pos en `salir`, el
// token que bucle() debe interpretar (o volver a leer) a continuación.
static void vuelca_y_sale(Interprete *it, Lexico *l, const double *nums, int nn,
                          const uint8_t *salir) {
    for (int k = 0; k < nn; k++) empuja_num(it, nums[k]);
    it->operaciones += (int64_t)nn;
    if (it->limite_operaciones > 0 && it->operaciones > it->limite_operaciones)
        it->error = A_ERR_LIMITE;
    l->pos = (size_t)(salir - l->datos);
}

static void bucle_rapido(Interprete *it, Marco *m) {
    Lexico *l = &m->lex;
    Estado *e = &it->estado;
    const uint8_t *datos = l->datos;
    const uint8_t *fin = datos + l->n;
    const uint8_t *p = datos + l->pos;
    double nums[6];
    for (;;) {
        while (p < fin && ES_ESPACIO[*p]) p++;
        if (p >= fin || *p == '%') {
            l->pos = (size_t)(p - datos);
            return;
        }
        int nn = 0;
        for (;;) {
            const uint8_t *tok_ini = p;
            if (p >= fin || !inicio_numero(*p)) break;
            if (nn == 6) {
                vuelca_y_sale(it, l, nums, nn, tok_ini);
                return;
            }
            size_t off = (size_t)(p - datos);
            double v;
            if (!numero_rapido(datos, l->n, &off, &v)) {
                vuelca_y_sale(it, l, nums, nn, tok_ini);
                return;
            }
            p = datos + off;
            nums[nn++] = v;
            while (p < fin && ES_ESPACIO[*p]) p++;
        }
        // Camino inline /Name num Tf: solo si la fuente ya está en la caché de
        // Tf (el mismo /F1 repetido millones de veces). Si algo no encaja no se
        // consume nada: bucle() lo procesa token a token y puebla la caché.
        if (nn == 0 && p < fin && *p == '/') {
            const uint8_t *stmt_ini = p;
            const uint8_t *nom = p + 1;
            const uint8_t *q = nom;
            while (q < fin && !ES_ESPACIO[*q] && !es_delimitador(*q)) q++;
            size_t nlen = (size_t)(q - nom);
            const PdfObj *rec =
                it->n_marcos > 0 ? it->marcos[it->n_marcos - 1].recursos : NULL;
            // Camino inline /DeviceRGB cs|CS: el espacio de color más repetido
            // se fija sin pasar por la pila. Deja el mismo estado que op_cs()
            // tras analiza_espacio_valor() de /DeviceRGB: Espacio a cero con
            // ESP_RGB y 3 componentes.
            if (nlen == 9 && !memchr(nom, '#', nlen) && memcmp(nom, "DeviceRGB", 9) == 0) {
                const uint8_t *r = q;
                while (r < fin && ES_ESPACIO[*r]) r++;
                const uint8_t *op2 = r;
                while (r < fin && !ES_ESPACIO[*r] && !es_delimitador(*r)) r++;
                size_t oplen2 = (size_t)(r - op2);
                int trazo = -1;
                if (oplen2 == 2 && op2[0] == 'c' && op2[1] == 's') trazo = 0;
                else if (oplen2 == 2 && op2[0] == 'C' && op2[1] == 'S') trazo = 1;
                if (trazo >= 0) {
                    if (it->limite_operaciones > 0 &&
                        (uint64_t)it->operaciones + 2u >
                            (uint64_t)it->limite_operaciones) {
                        l->pos = (size_t)(stmt_ini - datos);
                        return;
                    }
                    Espacio esp;
                    memset(&esp, 0, sizeof esp);
                    esp.tipo = ESP_RGB;
                    esp.componentes = 3;
                    if (trazo) e->esp_trazo = esp;
                    else e->esp_relleno = esp;
                    it->operaciones += 2;
                    p = r;
                    continue;
                }
            }
            if (memchr(nom, '#', nlen) || nlen == 0 ||
                nlen >= sizeof it->cache_tf_nombre || it->cache_tf_rec != rec ||
                it->cache_tf_ptr == NULL || nlen != it->cache_tf_len ||
                memcmp(nom, it->cache_tf_nombre, nlen) != 0) {
                vuelca_y_sale(it, l, nums, nn, stmt_ini);
                return;
            }
            while (q < fin && ES_ESPACIO[*q]) q++;
            size_t off = (size_t)(q - datos);
            double tam;
            if (!numero_rapido(datos, l->n, &off, &tam)) {
                vuelca_y_sale(it, l, nums, nn, stmt_ini);
                return;
            }
            q = datos + off;
            while (q < fin && ES_ESPACIO[*q]) q++;
            const uint8_t *op2 = q;
            while (q < fin && !ES_ESPACIO[*q] && !es_delimitador(*q)) q++;
            if ((size_t)(q - op2) != 2 || op2[0] != 'T' || op2[1] != 'f') {
                vuelca_y_sale(it, l, nums, nn, stmt_ini);
                return;
            }
            if (it->limite_operaciones > 0 &&
                (uint64_t)it->operaciones + 3u > (uint64_t)it->limite_operaciones) {
                l->pos = (size_t)(stmt_ini - datos);
                return;
            }
            memcpy(e->fuente, it->cache_tf_nombre, it->cache_tf_len + 1);
            e->fuente_obj = it->cache_tf_obj;
            e->tam_fuente = tam;
            it->operaciones += 3;
            p = q;
            if (it->error != A_OK) {
                l->pos = (size_t)(p - datos);
                return;
            }
            continue;
        }
        // Camino inline (literal simple) Tj: sin paréntesis anidados, escapes
        // ni CR es un tramo del flujo, y mostrar() lo consume en el acto (no lo
        // guarda), igual que la ruta sin copia de lee_cadena_literal().
        if (nn == 0 && p < fin && *p == '(') {
            const uint8_t *stmt_ini = p;
            const uint8_t *q = p + 1;
            while (q < fin && *q != ')' && *q != '(' && *q != '\\' && *q != '\r') q++;
            if (q >= fin || *q != ')') {
                vuelca_y_sale(it, l, nums, nn, stmt_ini);
                return;
            }
            const uint8_t *str_ini = p + 1;
            size_t str_len = (size_t)(q - str_ini);
            q++;
            while (q < fin && ES_ESPACIO[*q]) q++;
            const uint8_t *op2 = q;
            while (q < fin && !ES_ESPACIO[*q] && !es_delimitador(*q)) q++;
            if ((size_t)(q - op2) != 2 || op2[0] != 'T' || op2[1] != 'j') {
                vuelca_y_sale(it, l, nums, nn, stmt_ini);
                return;
            }
            if (it->limite_operaciones > 0 &&
                (uint64_t)it->operaciones + 2u > (uint64_t)it->limite_operaciones) {
                l->pos = (size_t)(stmt_ini - datos);
                return;
            }
            mostrar(it, str_ini, str_len);
            it->operaciones += 2;
            p = q;
            if (it->error != A_OK) {
                l->pos = (size_t)(p - datos);
                return;
            }
            continue;
        }
        // Camino inline <hex> Tj: hex simple que cabe en la pila; mostrar() lo
        // consume en el acto, como la cadena literal de arriba.
        if (nn == 0 && p < fin && *p == '<' && p + 1 < fin && p[1] != '<') {
            const uint8_t *stmt_ini = p;
            uint8_t hbuf[256];
            size_t hlen = 0;
            const uint8_t *q = p;
            if (!decodificar_hex_rapido(p, fin, hbuf, sizeof hbuf, &hlen, &q)) {
                vuelca_y_sale(it, l, nums, nn, stmt_ini);
                return;
            }
            while (q < fin && ES_ESPACIO[*q]) q++;
            const uint8_t *op2 = q;
            while (q < fin && !ES_ESPACIO[*q] && !es_delimitador(*q)) q++;
            if ((size_t)(q - op2) != 2 || op2[0] != 'T' || op2[1] != 'j') {
                vuelca_y_sale(it, l, nums, nn, stmt_ini);
                return;
            }
            if (it->limite_operaciones > 0 &&
                (uint64_t)it->operaciones + 2u > (uint64_t)it->limite_operaciones) {
                l->pos = (size_t)(stmt_ini - datos);
                return;
            }
            mostrar(it, hbuf, hlen);
            it->operaciones += 2;
            p = q;
            if (it->error != A_OK) {
                l->pos = (size_t)(p - datos);
                return;
            }
            continue;
        }
        // Camino inline [ (cadena) ] TJ y [ <hex> ] TJ: un único elemento de
        // cadena en el array, que mostrar_tj() dibujaría igual.
        if (nn == 0 && p < fin && *p == '[') {
            const uint8_t *stmt_ini = p;
            const uint8_t *sptr;
            size_t slen;
            uint8_t hbuf[256];
            const uint8_t *q = p + 1;
            while (q < fin && ES_ESPACIO[*q]) q++;
            if (q < fin && *q == '(') {
                const uint8_t *ini = q + 1;
                const uint8_t *r = ini;
                while (r < fin && *r != ')' && *r != '(' && *r != '\\' && *r != '\r') r++;
                if (r >= fin || *r != ')') {
                    vuelca_y_sale(it, l, nums, nn, stmt_ini);
                    return;
                }
                sptr = ini;
                slen = (size_t)(r - ini);
                q = r + 1;
            } else if (q < fin && *q == '<' && q + 1 < fin && q[1] != '<') {
                if (!decodificar_hex_rapido(q, fin, hbuf, sizeof hbuf, &slen, &q)) {
                    vuelca_y_sale(it, l, nums, nn, stmt_ini);
                    return;
                }
                sptr = hbuf;
            } else {
                vuelca_y_sale(it, l, nums, nn, stmt_ini);
                return;
            }
            while (q < fin && ES_ESPACIO[*q]) q++;
            if (q >= fin || *q != ']') {
                vuelca_y_sale(it, l, nums, nn, stmt_ini);
                return;
            }
            q++;
            while (q < fin && ES_ESPACIO[*q]) q++;
            const uint8_t *op2 = q;
            while (q < fin && !ES_ESPACIO[*q] && !es_delimitador(*q)) q++;
            if ((size_t)(q - op2) != 2 || op2[0] != 'T' || op2[1] != 'J') {
                vuelca_y_sale(it, l, nums, nn, stmt_ini);
                return;
            }
            if (it->limite_operaciones > 0 &&
                (uint64_t)it->operaciones + 4u > (uint64_t)it->limite_operaciones) {
                l->pos = (size_t)(stmt_ini - datos);
                return;
            }
            mostrar(it, sptr, slen);
            it->operaciones += 4;
            p = q;
            if (it->error != A_OK) {
                l->pos = (size_t)(p - datos);
                return;
            }
            continue;
        }
        if (p >= fin || *p == '%' || es_delimitador(*p)) {
            vuelca_y_sale(it, l, nums, nn, p);
            return;
        }
        const uint8_t *op = p;
        while (p < fin && !ES_ESPACIO[*p] && !es_delimitador(*p)) p++;
        size_t oplen = (size_t)(p - op);
        // El límite se comprueba antes de ejecutar: si esta sentencia lo
        // pasaría, se vuelca y bucle() lo aplica token a token como siempre.
        if (it->limite_operaciones > 0 &&
            (uint64_t)it->operaciones + (uint64_t)(nn + 1) >
                (uint64_t)it->limite_operaciones) {
            vuelca_y_sale(it, l, nums, nn, op);
            return;
        }
        int hecho = 1;
        if (oplen == 1) {
            switch (op[0]) {
            case 'm':
                if (nn != 2) {
                    hecho = 0;
                } else if (e->ctm.b == 0.0 && e->ctm.c == 0.0) {
                    it->actual = (Punto){nums[0], nums[1]};
                    it->inicio = it->actual;
                    Segmento *s = camino_reserva(it);
                    if (s) {
                        Punto q = {e->ctm.a * it->actual.x + e->ctm.e,
                                   e->ctm.d * it->actual.y + e->ctm.f};
                        s->tipo = SEG_MOVER;
                        s->p0 = s->p1 = s->p2 = q;
                        camino_extiende(it, q);
                        it->camino.n++;
                    }
                } else {
                    camino_mover(it, nums[0], nums[1]);
                }
                break;
            case 'l':
                if (nn != 2) {
                    hecho = 0;
                } else if (e->ctm.b == 0.0 && e->ctm.c == 0.0) {
                    it->actual = (Punto){nums[0], nums[1]};
                    Segmento *s = camino_reserva(it);
                    if (s) {
                        Punto q = {e->ctm.a * it->actual.x + e->ctm.e,
                                   e->ctm.d * it->actual.y + e->ctm.f};
                        s->tipo = SEG_LINEA;
                        s->p0 = s->p1 = s->p2 = q;
                        camino_extiende(it, q);
                        it->camino.n++;
                    }
                } else {
                    camino_linea(it, nums[0], nums[1]);
                }
                break;
            case 'c':
                if (nn == 6)
                    camino_curva(it, nums[0], nums[1], nums[2], nums[3], nums[4],
                                 nums[5], 0);
                else
                    hecho = 0;
                break;
            case 'h':
                if (nn == 0) camino_cerrar(it);
                else hecho = 0;
                break;
            case 'w':
                if (nn == 1) e->grosor = nums[0];
                else hecho = 0;
                break;
            case 'g':
                if (nn == 1) {
                    e->relleno = color_gris(nums[0]);
                    e->hay_patron_r = 0;
                } else {
                    hecho = 0;
                }
                break;
            case 'G':
                if (nn == 1) e->trazo = color_gris(nums[0]);
                else hecho = 0;
                break;
            case 'f':
            case 'F':
                if (nn == 0) pinta(it, 1, 0, 0, REGLA_NO_CERO);
                else hecho = 0;
                break;
            case 'S':
                if (nn == 0) pinta(it, 0, 1, 0, REGLA_NO_CERO);
                else hecho = 0;
                break;
            case 's':
                if (nn == 0) pinta(it, 0, 1, 1, REGLA_NO_CERO);
                else hecho = 0;
                break;
            case 'n':
                if (nn == 0) pinta(it, 0, 0, 0, REGLA_NO_CERO);
                else hecho = 0;
                break;
            case 'q':
                if (nn == 0) op_q(it);
                else hecho = 0;
                break;
            case 'Q':
                if (nn == 0) op_Q(it);
                else hecho = 0;
                break;
            case 'W':
                if (nn == 0) {
                    e->hay_w = 1;
                    e->regla_w = REGLA_NO_CERO;
                } else {
                    hecho = 0;
                }
                break;
            default:
                hecho = 0;
                break;
            }
        } else if (oplen == 2) {
            uint32_t clave = CLAVE2(op[0], op[1]);
            if (clave == CLAVE2('f', '*')) {
                if (nn == 0) pinta(it, 1, 0, 0, REGLA_PAR);
                else hecho = 0;
            } else if (clave == CLAVE2('r', 'e')) {
                if (nn == 4) camino_rect(it, nums[0], nums[1], nums[2], nums[3]);
                else hecho = 0;
            } else if (clave == CLAVE2('r', 'g')) {
                if (nn == 3) {
                    e->relleno = color_rgb(nums[0], nums[1], nums[2]);
                    e->hay_patron_r = 0;
                } else {
                    hecho = 0;
                }
            } else if (clave == CLAVE2('R', 'G')) {
                if (nn == 3) e->trazo = color_rgb(nums[0], nums[1], nums[2]);
                else hecho = 0;
            } else if (clave == CLAVE2('T', 'm')) {
                if (nn == 6)
                    e->tm = e->tlm = (Matriz){nums[0], nums[1], nums[2],
                                              nums[3], nums[4], nums[5]};
                else
                    hecho = 0;
            } else if (clave == CLAVE2('T', 'd')) {
                if (nn == 2) traslada_texto(e, nums[0], nums[1]);
                else hecho = 0;
            } else if (clave == CLAVE2('B', 'T')) {
                if (nn == 0) e->tm = e->tlm = matriz_identidad();
                else hecho = 0;
            } else if (clave == CLAVE2('E', 'T')) {
                if (nn != 0) hecho = 0;
            } else if (clave == CLAVE2('s', 'c')) {
                if (nn == 3 && !e->esp_relleno.patron &&
                    e->esp_relleno.tipo == ESP_RGB && e->esp_relleno.componentes == 3) {
                    e->relleno = color_rgb(nums[0], nums[1], nums[2]);
                    e->hay_patron_r = 0;
                } else {
                    hecho = 0;
                }
            } else if (clave == CLAVE2('S', 'C')) {
                if (nn == 3 && !e->esp_trazo.patron && e->esp_trazo.tipo == ESP_RGB &&
                    e->esp_trazo.componentes == 3)
                    e->trazo = color_rgb(nums[0], nums[1], nums[2]);
                else
                    hecho = 0;
            } else {
                hecho = 0;
            }
        } else if (oplen == 3) {
            uint32_t clave = CLAVE3(op[0], op[1], op[2]);
            if (clave == CLAVE3('s', 'c', 'n')) {
                if (nn == 3 && !e->esp_relleno.patron &&
                    e->esp_relleno.tipo == ESP_RGB && e->esp_relleno.componentes == 3) {
                    e->relleno = color_rgb(nums[0], nums[1], nums[2]);
                    e->hay_patron_r = 0;
                } else {
                    hecho = 0;
                }
            } else if (clave == CLAVE3('S', 'C', 'N')) {
                if (nn == 3 && !e->esp_trazo.patron && e->esp_trazo.tipo == ESP_RGB &&
                    e->esp_trazo.componentes == 3)
                    e->trazo = color_rgb(nums[0], nums[1], nums[2]);
                else
                    hecho = 0;
            } else {
                hecho = 0;
            }
        } else {
            hecho = 0;
        }
        if (!hecho) {
            vuelca_y_sale(it, l, nums, nn, op);
            return;
        }
        it->operaciones += (int64_t)(nn + 1);
        if (it->error != A_OK) {
            l->pos = (size_t)(p - datos);
            return;
        }
    }
}

// ------------------------------------------------------------------ bucle

static void bucle(Interprete *it) {
    while (it->n_marcos > 0 && it->error == A_OK) {
        Marco *m = &it->marcos[it->n_marcos - 1];
        if (it->n_pila == 0 && m->lex.pos < m->lex.n) {
            bucle_rapido(it, m);
            if (it->error != A_OK) break;
        }
        Token t;
        int r = lexico_siguiente(&m->lex, &t);
        if (r < 0) {
            // -1 es falta de memoria; 0 es fin del flujo, que cierra el marco.
            it->error = A_ERR_MEMORIA;
            break;
        }
        if (r == 0) {
            cierra_marco(it);
            continue;
        }
        it->operaciones++;
        if (it->limite_operaciones > 0 && it->operaciones > it->limite_operaciones) {
            it->error = A_ERR_LIMITE;
            break;
        }
        switch (t.tipo) {
        case T_NUM:
            empuja_num(it, t.num);
            break;
        case T_BOOL:
            empuja_bool(it, t.boolean);
            break;
        case T_NULO:
            empuja_nulo(it);
            break;
        case T_NOMBRE:
            empuja_texto(it, V_NOMBRE, t.texto, t.n);
            break;
        case T_CADENA:
            empuja_texto(it, V_CADENA, t.texto, t.n);
            break;
        case T_ARRAY_INI:
            empuja_marca(it, V_MARCA_ARRAY);
            break;
        case T_ARRAY_FIN:
            cierra_array(it);
            break;
        case T_DICT_INI:
            empuja_marca(it, V_MARCA_DICT);
            break;
        case T_DICT_FIN:
            cierra_dict(it);
            break;
        case T_OPERADOR:
            if (t.clave == CLAVE2('B', 'I')) {
                imagen_inline(it, &m->lex);
            } else {
                ejecuta(it, &t);
            }
            break;
        case T_FIN:
            break;
        }
    }
}

// ------------------------------------------------------------------ ciclo de vida

static void inicia(Interprete *it, PdfDoc *doc, const Dispositivo *disp, void *ctx,
                   const AjustesContenido *ajustes) {
    memset(it, 0, sizeof *it);
    it->doc = doc;
    it->disp = disp;
    it->ctx = ctx;
    it->estado.ctm = matriz_identidad();
    it->estado.tm = matriz_identidad();
    it->estado.tlm = matriz_identidad();
    it->estado.relleno = color_gris(0);
    it->estado.trazo = color_gris(0);
    it->estado.esp_relleno.tipo = ESP_GRIS;
    it->estado.esp_relleno.componentes = 1;
    it->estado.esp_trazo = it->estado.esp_relleno;
    it->estado.grosor = 1;
    it->estado.inglete = 10;
    it->estado.opacidad_r = 1;
    it->estado.opacidad_t = 1;
    it->estado.escala_h = 1;
    it->camino.caja = rect_vacio();
    it->caja_clip = (Rect){-INFINITY, -INFINITY, INFINITY, INFINITY};
    it->limite_operaciones = ajustes && ajustes->limite_operaciones > 0
                                 ? ajustes->limite_operaciones
                                 : CONTENIDO_OPERACIONES_POR_DEFECTO;
    it->profundidad_maxima = ajustes && ajustes->profundidad_maxima > 0
                                 ? ajustes->profundidad_maxima
                                 : CONTENIDO_PROFUNDIDAD_POR_DEFECTO;
    it->error = A_OK;
}

static void termina(Interprete *it) {
    it->cerrando = 1;
    while (it->n_marcos > 0) cierra_marco(it);
    if (it->mascara_actual) {
        if (it->disp->grupo_fin) it->disp->grupo_fin(it->ctx);
        it->mascara_actual = NULL;
    }
    free(it->nombres.tabla);
    it->nombres.tabla = NULL;
    suelta_fuentes_texto(it);
    free(it->camino_buf);
    it->camino_buf = NULL;
    it->camino_cap = 0;
    it->camino.seg = NULL;
    it->camino.cap = 0;
    arena_suelta(&it->arena_texto);
    arena_suelta(&it->arena_clip);
    arena_suelta(&it->arena);
    cache_suelta(&it->cache);
    free(it->marcos);
    free(it->pila_estado);
    it->marcos = NULL;
    it->pila_estado = NULL;
}

AEstado contenido_ejecutar(PdfDoc *documento, PdfPagina *pagina,
                           const Dispositivo *dispositivo, void *ctx) {
    // No se aplican aquí la rotación ni el /UserUnit de la página: las
    // coordenadas salen en el espacio de usuario del PDF y el dispositivo
    // decide la orientación y la escala final.
    if (!pagina) return A_ERR_PAGINA;
    if (!dispositivo) return A_ERR_FORMATO;
    Interprete it;
    inicia(&it, documento, dispositivo, ctx, NULL);
    Rect caja = pdf_pagina_caja(pagina);
    if (!rect_vacio_p(caja)) it.caja_clip = caja;
    const PdfObj *recursos = resuelve(&it, pdf_pagina_recursos(pagina));
    size_t n_contenido = 0;
    uint8_t *contenido = pdf_pagina_contenido(pagina, &n_contenido);
    if (contenido && n_contenido)
        empuja_marco(&it, contenido, n_contenido, recursos, 0, 0, 0, 0, 0, 0);
    bucle(&it);
    AEstado resultado = it.error;
    termina(&it);
    // El contenido de página lo libera quien lo pidió, haya acabado bien o mal.
    // Se suelta después de termina(): las cadenas del lexico pueden apuntar
    // dentro de él (caso común sin copia) y el cierre de marcos aún las usa.
    free(contenido);
    return resultado;
}

AEstado contenido_ejecutar_bytes(PdfDoc *documento, const uint8_t *datos, size_t n,
                                 const PdfObj *recursos, const Dispositivo *dispositivo,
                                 void *ctx, const AjustesContenido *ajustes) {
    if (!datos || !dispositivo) return A_ERR_FORMATO;
    Interprete it;
    inicia(&it, documento, dispositivo, ctx, ajustes);
    empuja_marco(&it, datos, n, recursos, 0, 0, 0, 0, 0, 0);
    bucle(&it);
    AEstado resultado = it.error;
    termina(&it);
    return resultado;
}
