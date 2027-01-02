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

#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "contenido.h"

#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <pthread/qos.h>
#include <sys/sysctl.h>
#endif

#include "color.h"
#include "cmap.h"
#include "fuente.h"
#include "inflar.h"
#include "jit.h"
#include "trans.h"

extern ptrdiff_t inflar_consumido(const uint8_t *src, size_t n, uint8_t *dst,
                                  size_t cap, int crudo, size_t *consumido);
extern int pdf_decodificar_ccitt_con_fin(const uint8_t *src, size_t n, int K,
                                         int columnas, int filas, int negro1,
                                         int con_eol, int alinear, int eob,
                                         uint8_t **out, size_t *out_n,
                                         size_t *consumido);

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
    int8_t autocontenido;  // -1 sin evaluar, 0 no cacheable, 1 autocontenido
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

static int cache_busca_ext(const CacheFlujos *c, const PdfObj *o,
                           const uint8_t **datos, size_t *n,
                           int8_t *autocontenido) {
    if (!c->capacidad) return 0;
    size_t i = hash_objeto(o) & (c->capacidad - 1);
    while (c->tabla[i].objeto) {
        if (c->tabla[i].objeto == o) {
            *datos = c->tabla[i].datos;
            *n = c->tabla[i].n;
            if (autocontenido) *autocontenido = c->tabla[i].autocontenido;
            return 1;
        }
        i = (i + 1) & (c->capacidad - 1);
    }
    return 0;
}

static int cache_busca(const CacheFlujos *c, const PdfObj *o, const uint8_t **datos,
                       size_t *n) {
    return cache_busca_ext(c, o, datos, n, NULL);
}

static void cache_fija_autocontenido(CacheFlujos *c, const PdfObj *o, int val) {
    if (!c->capacidad) return;
    size_t i = hash_objeto(o) & (c->capacidad - 1);
    while (c->tabla[i].objeto) {
        if (c->tabla[i].objeto == o) {
            c->tabla[i].autocontenido = (int8_t)(val ? 1 : 0);
            return;
        }
        i = (i + 1) & (c->capacidad - 1);
    }
}

// Devuelve 1 si la caché se queda con `datos`; 0 si quien llama sigue siendo su
// dueño (falló el crecimiento o ya había una entrada para ese objeto).
static int cache_guarda_ext(CacheFlujos *c, const PdfObj *o, uint8_t *datos,
                            size_t n, int8_t autocontenido) {
    if (n > (16u << 20)) return 0;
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
    c->tabla[i].autocontenido = autocontenido;
    c->usadas++;
    c->bytes += n;
    return 1;
}

static int cache_guarda(CacheFlujos *c, const PdfObj *o, uint8_t *datos, size_t n) {
    return cache_guarda_ext(c, o, datos, n, -1);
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

// Delimitadores del PDF (ISO 32000 7.2.2): ( ) < > [ ] { } / %.
static const uint8_t ES_DELIM[256] = {
    ['('] = 1, [')'] = 1, ['<'] = 1, ['>'] = 1, ['['] = 1,
    [']'] = 1, ['{'] = 1, ['}'] = 1, ['/'] = 1, ['%'] = 1,
};

// Blancos o delimitadores: un byte con ES_SEP[c] == 1 termina cualquier token.
static const uint8_t ES_SEP[256] = {
    [0] = 1, [9] = 1, [10] = 1, [12] = 1, [13] = 1, [32] = 1,
    ['('] = 1, [')'] = 1, ['<'] = 1, ['>'] = 1, ['['] = 1,
    [']'] = 1, ['{'] = 1, ['}'] = 1, ['/'] = 1, ['%'] = 1,
};

static inline int es_espacio(unsigned char c) {
    return ES_ESPACIO[c];
}

static inline int es_delimitador(unsigned char c) {
    return ES_DELIM[c];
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

// Compara un nombre PDF en bruto (como viene en el flujo) con su texto esperado.
// Los nombres pueden escribir cualquier byte como #XX (ISO 32000 7.2.2), y los
// generadores con semilla reparten esos escapes a capricho: si no hay '#' basta
// con comparar los bytes; si lo hay, se decodifica en una copia corta.
static int nombre_igual_pdf(const uint8_t *raw, size_t raw_n, const char *esp,
                            size_t esp_n) {
    if (raw_n == esp_n && memcmp(raw, esp, esp_n) == 0) return 1;
    if (!memchr(raw, '#', raw_n)) return 0;
    char dec[64];
    size_t out = 0;
    for (size_t i = 0; i < raw_n; i++) {
        unsigned char c = raw[i];
        if (c == '#') {
            if (i + 2 >= raw_n) return 0;
            int hi = hex_valor(raw[i + 1]);
            int lo = hex_valor(raw[i + 2]);
            if (hi < 0 || lo < 0) return 0;
            c = (unsigned char)((hi << 4) | lo);
            i += 2;
        }
        if (out >= sizeof dec || out >= esp_n) return 0;
        dec[out++] = (char)c;
    }
    return out == esp_n && memcmp(dec, esp, esp_n) == 0;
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
        if ((digitos > 0 || frac_f > 0) &&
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
    int es_tinta;     // Separation / DeviceN (color inicial = 1.0 en cada componente)
    int es_ninguno;   // Separation /None o DeviceN todo /None (no pinta nada, ISO §8.6.6.4)
    uint8_t es_icc;   // ICCBased (ISO §8.6.5.5: color inicial 0.0 acotado a /Range)
    uint8_t hay_icc_rango;
    double icc_rango[8];
    // Espacio indexado, o base de un patrón no coloreado (aplanada igual):
    EspTipo tipo_base;
    int comp_base;
    const unsigned char *paleta;
    size_t n_paleta;
    int hival;
    // Espacio ya preparado por color.c (Separation, DeviceN, Lab, CalRGB,
    // CalGray, ICCBased). Vive en la caché del intérprete hasta termina().
    const ColorEspacio *cs;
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

static Color color_de_rgb(double r, double g, double b) {
    return (Color){(float)acota01(r), (float)acota01(g), (float)acota01(b), 1};
}

static Color color_de_cmyk(double c, double m, double y, double k) {
    float rgb[3];
    color_cmyk_a_rgb((float)c, (float)m, (float)y, (float)k, rgb);
    return (Color){rgb[0], rgb[1], rgb[2], 1};
}

static Color color_de(const Espacio *e, const double *comp, int n) {
    Color c = {0, 0, 0, 1};
    double v[4] = {0, 0, 0, 0};
    for (int i = 0; i < n && i < 4; i++) v[i] = comp[i];
    if (e->cs) {
        // Espacio preparado por color.c: convierte de verdad (tinte, Lab,
        // calibrados, ICC...). Los componentes llegan en sus unidades
        // naturales, como los espera color_convertir(). La ruta _uno usa las
        // tablas de 256 entradas que color.c ya calculó.
        float fc[64] = {0};
        uint8_t rgb[3];
        int k = n < 0 ? 0 : n;
        if (k > 64) k = 64;
        for (int i = 0; i < k; i++) fc[i] = (float)comp[i];
        color_convertir_uno(e->cs, fc, rgb);
        return (Color){rgb[0] / 255.0f, rgb[1] / 255.0f, rgb[2] / 255.0f, 1.0f};
    }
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
    case ESP_CMYK:
        return color_de_cmyk(v[0], v[1], v[2], v[3]);
    case ESP_INDEXADO: {
        // ISO 32000-1 §8.6.6.3: los índices fuera de [0, hival] se acotan al
        // extremo más cercano dentro del rango.
        int hival = e->hival < 0 ? 0 : e->hival;
        int idx = entero_acotado(v[0], 0, hival);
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
    const CMap *cmap;  // prestado de it->cmaps
    uint8_t *cid_a_gid;
    size_t cid_a_gid_n;
    int simbolica;
    int es_fallback;
} FuenteTexto;

// ------------------------------------------------------------------ estado

typedef struct {
    int refs;
    int n;
    double v[];
} GuionLargo;

typedef struct {
    Matriz ctm;
    Color relleno, trazo;
    Espacio esp_relleno, esp_trazo;
    // Patrón de relleno vigente (scn con espacio /Pattern), ya resuelto.
    const PdfObj *patron_r;
    Color color_base_r;  // color base de un patrón no coloreado
    Matriz patron_r_ctm;
    int hay_patron_r;
    int sin_color_r;
    // Patrón de trazo vigente (SCN con espacio /Pattern), ya resuelto.
    const PdfObj *patron_t;
    Color color_base_t;
    Matriz patron_t_ctm;
    int hay_patron_t;
    int sin_color_t;
    double grosor, inglete, fase;
    double guion[64];
    GuionLargo *guion_largo;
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
    int tk;  // /TK (ISO 32000-1 Tabla 52: true por defecto)
    size_t n_recortes;
    size_t clip_base;
    uint64_t clip_id;
    Rect caja_clip;
    MarcaArena marca_clip;
    // W pendiente de aplicar al próximo pintado; es estado gráfico, así que
    // q/Q lo guardan y lo restauran como el resto.
    int hay_w, regla_w;
    // Último ExtGState aplicado sin cambios posteriores en sus claves.
    const PdfObj *ultimo_eg;
} Estado;

typedef struct {
    Lexico lex;
    const PdfObj *recursos;
    Matriz ctm_patron;  // CTM inicial del marco (ISO 32000-1 §8.7.2)
    int cierra_q;
    int cierra_grupo;
    int n_estado_base;
    int n_pila_base;
    int profundo;
    int datos_libres;  // el flujo de este marco lo libera cierra_marco
    uint8_t tiene_default_cs;  // /Resources/ColorSpace define /DefaultGray|RGB|CMYK
    uint8_t prev_bt_necesita_ko;
    uint8_t memo_activo;
    uint32_t memo_slot;
    size_t bt_scan_fin;
    uint8_t bt_scan_res;
} Marco;

// Memo de subárboles de Form XObject para evitar explosiones DAG exponenciales
// (p. ej. 15 niveles × 10 llamadas idénticas) sin afectar llamadas planas con
// CTMs distintas (p. ej. 120 000 usos de un sello).
typedef struct {
    const PdfObj *xo;
    const PdfObj *rec;
    Matriz ctm;
    Rect caja_clip;
    uint64_t clip_id;
    uint64_t hash_estado;
    uint64_t paint_seq;
    uint8_t valido;
    uint8_t completo;
    uint8_t opaco_normal;
    uint8_t cuantizado;
    uint16_t repeticiones;
} FormMemo;

// Espacio de color ya construido, por objeto PDF. Se libera al terminar.
typedef struct {
    const PdfObj *objeto;
    const PdfObj *def[3];
    ColorEspacio *cs;
} ColorGuardado;

// CMap ya analizado para el avance de fuentes Type0, por objeto /Encoding.
typedef struct {
    const PdfObj *enc;
    CMap *cmap;
} CMapGuardado;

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
    uint8_t *recortes_form;
    size_t n_recortes, cap_recortes;
    size_t clip_base;
    uint64_t clip_id, clip_seq;
    Rect caja_clip;

    Marco *marcos;
    int n_marcos, cap_marcos;

    uint64_t form_llamadas, form_prof_llamadas, form_prof_alta_llamadas;
    uint64_t paint_seq;
    FormMemo *form_memo;
    size_t form_memo_cap;

    int64_t operaciones, limite_operaciones;
    int profundidad_maxima;

    int cerrando;

    // Contornos de recorte de texto (Tr 4-7) acumulados dentro de BT..ET:
    // se aplican juntos como una sola ruta en ET (ISO 32000-1 §9.3.6).
    int en_texto;
    int bt_necesita_ko;
    int bt_grupo_ko;
    int bt_grupo_ko_estado;
    int en_default_cs;
    RutaContenido clip_texto;
    Segmento *clip_texto_buf;
    size_t clip_texto_cap;

    // Espacios de color ya preparados (ver ColorGuardado).
    ColorGuardado *colores;
    int n_colores, cap_colores;

    // CMaps ya analizados para el avance de fuentes Type0.
    CMapGuardado *cmaps;
    int n_cmaps, cap_cmaps;

    // Capas opcionales (OCG): ocultas por /OCProperties y pila de BDC/BMC/EMC.
    // oc_pila guarda 1 si el nivel marcado está oculto; oc_oculto cuenta los
    // niveles ocultos abiertos. Más allá de 64 niveles la marca se pierde (el
    // árbol de páginas ya limita el anidamiento a 256): oc_desborde los empareja.
    const PdfObj **oc_ocultos;
    int n_oc_ocultos, cap_oc_ocultos;
    const PdfObj **oc_visibles;  // /ON cuando /BaseState es OFF
    int n_oc_visibles, cap_oc_visibles;
    int oc_base_off;
    uint8_t oc_pila[64];
    int oc_n, oc_oculto, oc_desborde;

    // Guarda de ciclos, ancho d0/d1 y modo sin color (d1) para fuentes Type 3.
    const PdfObj *t3_activos[16];
    int n_t3_activos;
    int t3_hay_wx;
    double t3_wx;
    int t3_sin_color;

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
        if (ncap > 524288) {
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

static void default_cs_activos(Interprete *it, const PdfObj *out[3]) {
    out[0] = out[1] = out[2] = NULL;
    if (!it || it->en_default_cs || it->n_marcos <= 0 ||
        !it->marcos[it->n_marcos - 1].tiene_default_cs)
        return;
    out[0] = recurso(it, "ColorSpace", "DefaultGray");
    out[1] = recurso(it, "ColorSpace", "DefaultRGB");
    out[2] = recurso(it, "ColorSpace", "DefaultCMYK");
}

// Devuelve el ColorEspacio del objeto `obj`, construyéndolo una sola vez. Vive
// en la caché del intérprete y se libera en termina(): q/Q puede restaurar
// estados que lo referencian, así que nunca se suelta al cerrar un ámbito.
static ColorEspacio *color_cache(Interprete *it, const PdfObj *obj) {
    if (!it->doc || !obj) return NULL;
    const PdfObj *def[3];
    default_cs_activos(it, def);
    for (int i = 0; i < it->n_colores; i++) {
        if (it->colores[i].objeto == obj &&
            it->colores[i].def[0] == def[0] &&
            it->colores[i].def[1] == def[1] &&
            it->colores[i].def[2] == def[2])
            return it->colores[i].cs;
    }
    ColorPorDefecto cdef = {def[0], def[1], def[2]};
    ColorEspacio *cs = color_espacio_con_defecto(it->doc, obj, &cdef);
    if (!cs) return NULL;
    if (it->n_colores == it->cap_colores) {
        int ncap = it->cap_colores ? it->cap_colores * 2 : 8;
        ColorGuardado *nc =
            (ColorGuardado *)a_realloc(it->colores, (size_t)ncap * sizeof *nc);
        if (!nc) {
            // Sin sitio en la caché no se puede garantizar la vida del espacio:
            // se dibuja como antes (el color plano de reserva).
            color_espacio_libre(cs);
            return NULL;
        }
        it->colores = nc;
        it->cap_colores = ncap;
    }
    it->colores[it->n_colores].objeto = obj;
    it->colores[it->n_colores].def[0] = def[0];
    it->colores[it->n_colores].def[1] = def[1];
    it->colores[it->n_colores].def[2] = def[2];
    it->colores[it->n_colores].cs = cs;
    it->n_colores++;
    return cs;
}

static int resuelve_default_cs(Interprete *it, const char *nombre, Espacio *e, int prof);

static void analiza_espacio_obj(Interprete *it, const PdfObj *cs, Espacio *e, int prof) {
    memset(e, 0, sizeof *e);
    e->tipo = ESP_OTRO;
    e->componentes = 1;
    if (!cs || prof > 8) return;
    cs = resuelve(it, cs);
    if (pdf_tipo(cs) == PDF_NOMBRE) {
        const char *nom = pdf_nombre(cs);
        if (!resuelve_default_cs(it, nom, e, prof)) analiza_nombre(nom, e);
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
        e->es_icc = 1;
        e->componentes = nc > 0 ? nc : 1;
        if (perfil) {
            const PdfObj *rg = dget(it, perfil, "Range");
            if (rg && pdf_tipo(rg) == PDF_ARRAY && pdf_array_len(rg) >= 2 * e->componentes) {
                for (int ri = 0; ri < 2 * e->componentes && ri < 8; ri++)
                    e->icc_rango[ri] = num_de(resuelve(it, pdf_array_get(rg, ri)),
                                              (ri & 1) ? 1.0 : 0.0);
                e->hay_icc_rango = 1;
            }
        }
        if (nc == 1) e->tipo = ESP_GRIS;
        else if (nc == 3) e->tipo = ESP_RGB;
        else if (nc == 4) e->tipo = ESP_CMYK;
        ColorEspacio *cc = color_cache(it, cs);
        if (cc) {
            e->cs = cc;
            int k = color_componentes(cc);
            if (k > 0) e->componentes = k;
        }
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
        if (it->n_marcos > 0 && it->marcos[it->n_marcos - 1].tiene_default_cs) {
            ColorEspacio *cc = color_cache(it, cs);
            if (cc) e->cs = cc;
        }
        return;
    }
    if (!strcmp(f, "Separation") || !strcmp(f, "DeviceN")) {
        e->es_tinta = 1;
        e->componentes = 1;
        if (!strcmp(f, "Separation") && n > 1) {
            const char *sn = nombre_de(resuelve(it, pdf_array_get(cs, 1)));
            if (sn && strcmp(sn, "None") == 0) e->es_ninguno = 1;
        } else if (!strcmp(f, "DeviceN") && n > 1) {
            const PdfObj *nombres = resuelve(it, pdf_array_get(cs, 1));
            int k = nombres && pdf_tipo(nombres) == PDF_ARRAY ? pdf_array_len(nombres) : 1;
            if (k > 0) e->componentes = k;
            if (nombres && pdf_tipo(nombres) == PDF_ARRAY && k > 0) {
                int todos_none = 1;
                for (int i = 0; i < k; i++) {
                    const char *sn = nombre_de(resuelve(it, pdf_array_get(nombres, i)));
                    if (!sn || strcmp(sn, "None") != 0) {
                        todos_none = 0;
                        break;
                    }
                }
                if (todos_none) e->es_ninguno = 1;
            }
        }
        ColorEspacio *cc = color_cache(it, cs);
        if (cc) {
            e->cs = cc;
            int k = color_componentes(cc);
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
        e->cs = color_cache(it, cs);
        return;
    }
    if (!strcmp(f, "CalGray")) {
        e->tipo = ESP_GRIS;
        e->cs = color_cache(it, cs);
        return;
    }
    if (!strcmp(f, "Lab")) {
        e->componentes = 3;
        e->cs = color_cache(it, cs);
        return;
    }
}

static int resuelve_default_cs(Interprete *it, const char *nombre, Espacio *e, int prof) {
    if (it->en_default_cs || it->n_marcos <= 0 ||
        !it->marcos[it->n_marcos - 1].tiene_default_cs)
        return 0;
    const char *def_nom = NULL;
    int nc_esp = 0;
    if (!strcmp(nombre, "DeviceGray") || !strcmp(nombre, "G")) {
        def_nom = "DefaultGray";
        nc_esp = 1;
    } else if (!strcmp(nombre, "DeviceRGB") || !strcmp(nombre, "RGB")) {
        def_nom = "DefaultRGB";
        nc_esp = 3;
    } else if (!strcmp(nombre, "DeviceCMYK") || !strcmp(nombre, "CMYK")) {
        def_nom = "DefaultCMYK";
        nc_esp = 4;
    } else {
        return 0;
    }
    const PdfObj *def_cs = recurso(it, "ColorSpace", def_nom);
    if (!def_cs) return 0;
    Espacio tmp;
    int prev = it->en_default_cs;
    it->en_default_cs = 1;
    analiza_espacio_obj(it, def_cs, &tmp, prof + 1);
    it->en_default_cs = prev;
    if (tmp.patron || tmp.componentes != nc_esp) return 0;
    *e = tmp;
    return 1;
}

static void analiza_espacio_valor(Interprete *it, const Valor *v, Espacio *e, int prof) {
    memset(e, 0, sizeof *e);
    e->tipo = ESP_OTRO;
    e->componentes = 1;
    if (!v || prof > 8) return;
    if (v->tipo == V_NOMBRE) {
        const char *nom = (const char *)v->u.texto.p;
        const PdfObj *cs = recurso(it, "ColorSpace", nom);
        if (cs) analiza_espacio_obj(it, cs, e, prof);
        else if (!resuelve_default_cs(it, nom, e, prof)) analiza_nombre(nom, e);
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
        e->es_icc = 1;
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
        e->es_tinta = 1;
        e->componentes = 1;
        if (!strcmp(n, "Separation") && v->u.lista.n > 1 &&
            v->u.lista.v[1].tipo == V_NOMBRE &&
            strcmp((const char *)v->u.lista.v[1].u.texto.p, "None") == 0) {
            e->es_ninguno = 1;
        } else if (!strcmp(n, "DeviceN") && v->u.lista.n > 1 &&
                   v->u.lista.v[1].tipo == V_ARRAY) {
            int k = v->u.lista.v[1].u.lista.n;
            e->componentes = k > 0 ? k : 1;
            if (k > 0) {
                int todos_none = 1;
                for (int i = 0; i < k; i++) {
                    const Valor *nv = &v->u.lista.v[1].u.lista.v[i];
                    if (nv->tipo != V_NOMBRE || strcmp((const char *)nv->u.texto.p, "None") != 0) {
                        todos_none = 0;
                        break;
                    }
                }
                if (todos_none) e->es_ninguno = 1;
            }
        }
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

static void clip_registra_ext(Interprete *it, const RutaContenido *r, int regla, int de_form) {
    if (it->n_recortes == it->cap_recortes) {
        size_t ncap = it->cap_recortes ? it->cap_recortes * 2 : 8;
        Recorte *nuevo = (Recorte *)arena_toma(&it->arena, ncap * sizeof(Recorte));
        uint8_t *nf = (uint8_t *)arena_toma(&it->arena, ncap);
        if (!nuevo || !nf) {
            it->error = A_ERR_MEMORIA;
            return;
        }
        if (it->recortes)
            memcpy(nuevo, it->recortes, it->n_recortes * sizeof(Recorte));
        if (it->recortes_form)
            memcpy(nf, it->recortes_form, it->n_recortes);
        it->recortes = nuevo;
        it->recortes_form = nf;
        it->cap_recortes = ncap;
    }
    it->recortes[it->n_recortes].ruta = r;
    it->recortes[it->n_recortes].regla = regla;
    it->recortes_form[it->n_recortes] = (uint8_t)(de_form != 0);
    it->n_recortes++;
    it->clip_id = ++it->clip_seq;
    it->caja_clip = rect_interseca(it->caja_clip, r->caja);
}

static int ruta_igual(const RutaContenido *a, const RutaContenido *b) {
    if (!a || !b || a->n != b->n) return 0;
    for (size_t i = 0; i < a->n; i++) {
        const Segmento *sa = &a->seg[i], *sb = &b->seg[i];
        if (sa->tipo != sb->tipo) return 0;
        if (sa->tipo == SEG_CERRAR) continue;
        if (sa->p0.x != sb->p0.x || sa->p0.y != sb->p0.y) return 0;
        if (sa->tipo == SEG_CURVA) {
            if (sa->p1.x != sb->p1.x || sa->p1.y != sb->p1.y ||
                sa->p2.x != sb->p2.x || sa->p2.y != sb->p2.y)
                return 0;
        }
    }
    return 1;
}

// Copia la ruta a la arena de recortes (se rebobina al salir del ámbito).
static void clip_apunta_ext(Interprete *it, const RutaContenido *r, int regla, int de_form) {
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
    clip_registra_ext(it, c, regla, de_form);
}

static void clip_apunta(Interprete *it, const RutaContenido *r, int regla) {
    // Intersecar con un recorte ya activo en el mismo ámbito es idempotente
    // (A ∩ A = A); evita costes cuadráticos con miles de clips idénticos anidados.
    if (r && r->n > 0 && r->n <= 256 && it->recortes) {
        size_t base = it->clip_base <= it->n_recortes ? it->clip_base : it->n_recortes;
        size_t desde = it->n_recortes - base > 8 ? it->n_recortes - 8 : base;
        for (size_t i = it->n_recortes; i > desde; i--) {
            const Recorte *ant = &it->recortes[i - 1];
            if (ant->regla == regla && ruta_igual(ant->ruta, r)) {
                if (it->recortes_form && it->recortes_form[i - 1]) continue;
                return;
            }
        }
    }
    clip_apunta_ext(it, r, regla, 0);
}

static Clip clip_actual(const Interprete *it) {
    Clip c;
    size_t base = it->clip_base <= it->n_recortes ? it->clip_base : it->n_recortes;
    c.recortes = it->recortes ? it->recortes + base : NULL;
    c.n = it->n_recortes - base;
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

static inline int bezier_es_recta(Punto p0, Punto c1, Punto c2, Punto p3) {
    if (!isfinite(p0.x) || !isfinite(p0.y) || !isfinite(c1.x) || !isfinite(c1.y) ||
        !isfinite(c2.x) || !isfinite(c2.y) || !isfinite(p3.x) || !isfinite(p3.y))
        return 0;
    if ((c1.x == p0.x && c1.y == p0.y && c2.x == p3.x && c2.y == p3.y) ||
        (c1.x == p0.x && c1.y == p0.y && c2.x == p0.x && c2.y == p0.y) ||
        (c1.x == p3.x && c1.y == p3.y && c2.x == p3.x && c2.y == p3.y))
        return 1;
    double dx = p3.x - p0.x, dy = p3.y - p0.y;
    double len2 = dx * dx + dy * dy;
    if (len2 == 0.0)
        return c1.x == p0.x && c1.y == p0.y && c2.x == p0.x && c2.y == p0.y;
    double cr1 = (c1.x - p0.x) * dy - (c1.y - p0.y) * dx;
    double cr2 = (c2.x - p0.x) * dy - (c2.y - p0.y) * dx;
    if (fabs(cr1) > 1e-12 * len2 || fabs(cr2) > 1e-12 * len2) return 0;
    double t1 = ((c1.x - p0.x) * dx + (c1.y - p0.y) * dy) / len2;
    double t2 = ((c2.x - p0.x) * dx + (c2.y - p0.y) * dy) / len2;
    return t1 >= -1e-9 && t1 <= 1.0 + 1e-9 && t2 >= -1e-9 && t2 <= 1.0 + 1e-9;
}

// variante: 0 = c, 1 = v (primer control = punto actual), 2 = y (segundo = fin)
static void camino_curva(Interprete *it, double x1, double y1, double x2, double y2,
                         double x3, double y3, int variante) {
    Punto c1 = {x1, y1};
    Punto c2 = {x2, y2};
    Punto fin = {x3, y3};
    if (variante == 1) c1 = it->actual;
    else if (variante == 2) c2 = fin;
    if (it->camino.n > 0 && bezier_es_recta(it->actual, c1, c2, fin)) {
        camino_linea(it, fin.x, fin.y);
        return;
    }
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

// Se define tras abre_grupo_objeto(); pinta(), mostrar(), imagen() y sombreado() lo usan.
static int abre_grupo_objeto(Interprete *it, double alfa);

static inline const double *estado_guion_ptr(const Estado *e) {
    if (e->n_guion <= 0) return NULL;
    return e->n_guion > 64 ? (e->guion_largo ? e->guion_largo->v : NULL) : e->guion;
}

static void guion_largo_ref(GuionLargo *g) {
    if (g) g->refs++;
}

static void guion_largo_unref(GuionLargo *g) {
    if (!g) return;
    if (--g->refs <= 0) free(g);
}

static void estado_fijar_guion(Estado *e, const double *vals, int k) {
    if (k < 0) k = 0;
    if (k > 16384) k = 16384;
    guion_largo_unref(e->guion_largo);
    e->guion_largo = NULL;
    e->n_guion = 0;
    if (k == 0 || !vals) return;
    if (k <= 64) {
        for (int i = 0; i < k; i++) e->guion[i] = vals[i];
        e->n_guion = k;
        return;
    }
    GuionLargo *g =
        (GuionLargo *)malloc(sizeof(GuionLargo) + (size_t)k * sizeof(double));
    if (!g) {
        for (int i = 0; i < 64; i++) e->guion[i] = vals[i];
        e->n_guion = 64;
        return;
    }
    g->refs = 1;
    g->n = k;
    memcpy(g->v, vals, (size_t)k * sizeof(double));
    e->guion_largo = g;
    e->n_guion = k;
}

static void estado_restaurar_hasta(Interprete *it, int n_estado_base) {
    if (it->n_estado <= n_estado_base) return;
    guion_largo_unref(it->estado.guion_largo);
    for (int i = n_estado_base + 1; i < it->n_estado; i++) {
        guion_largo_unref(it->pila_estado[i].guion_largo);
        it->pila_estado[i].guion_largo = NULL;
    }
    it->estado = it->pila_estado[n_estado_base];
    it->pila_estado[n_estado_base].guion_largo = NULL;
    it->n_estado = n_estado_base;
}

static PatronRelleno patron_trazo_actual(Interprete *it) {
    const Estado *e = &it->estado;
    PatronRelleno pr;
    pr.objeto = e->patron_t;
    pr.matriz = matriz_mul(matriz_de(dget(it, e->patron_t, "Matrix")), e->patron_t_ctm);
    pr.color_base = e->color_base_t;
    pr.sin_color = e->sin_color_t;
    return pr;
}

static PatronRelleno patron_relleno_actual(Interprete *it) {
    const Estado *e = &it->estado;
    PatronRelleno pr;
    pr.objeto = e->patron_r;
    pr.matriz = matriz_mul(matriz_de(dget(it, e->patron_r, "Matrix")), e->patron_r_ctm);
    pr.color_base = e->color_base_r;
    pr.sin_color = e->sin_color_r;
    return pr;
}

static inline double escala_ctm_trazo(Matriz m) {
    double det = fabs(m.a * m.d - m.b * m.c);
    if (!isfinite(det) || !(det > 0.0)) return 1.0;
    double s = sqrt(det);
    return (isfinite(s) && s > 0.0) ? s : 1.0;
}

static void pinta(Interprete *it, int rellena, int traza, int cierra, int regla) {
    Estado *e = &it->estado;
    if (cierra) camino_cerrar(it);
    Clip clip = clip_actual(it);
    int oculto = it->oc_oculto > 0;
    int pinta_r = rellena && (e->hay_patron_r || !e->esp_relleno.es_ninguno);
    int pinta_t = traza && (e->hay_patron_t || !e->esp_trazo.es_ninguno);
    int grupo = 0;
    int es_bm_no_normal = e->fusion && strcmp(e->fusion, "Normal") != 0;
    // ISO 32000-1 §11.7.4.4: B/B*/b/b* con transparencia o fusión se componen
    // como un solo objeto dentro de un grupo knockout no aislado.
    int es_ko = !oculto && it->camino.n > 0 && pinta_r && pinta_t &&
                (e->opacidad_r < 1.0 || e->opacidad_t < 1.0 || es_bm_no_normal);
    if (es_ko && it->disp->grupo_inicio && it->disp->grupo_fin) {
        if (it->disp->grupo_knockout) it->disp->grupo_knockout(it->ctx, 1);
        Grupo g;
        memset(&g, 0, sizeof g);
        g.mascara = e->smask;
        g.mascara_luminancia = e->smask_lum;
        g.fusion = e->fusion ? e->fusion : "Normal";
        g.alfa = 1.0;
        g.aislado = 0;
        g.knockout = 1;
        g.caja = it->caja_clip;
        if (e->smask) {
            g.smask_ctm = e->smask_ctm;
            g.hay_smask_ctm = 1;
        }
        it->disp->grupo_inicio(it->ctx, &g);
        grupo = 1;
    } else if (!oculto && it->camino.n > 0 && (pinta_r || pinta_t)) {
        // ISO 32000-1 §11.6.5.3: cada objeto recibe su propia máscara suave.
        // Para patrones sin trazo, /ca se aplica al patrón completo como grupo.
        double alfa_g = (pinta_r && e->hay_patron_r && !pinta_t) ? e->opacidad_r : 1.0;
        grupo = abre_grupo_objeto(it, alfa_g);
    }
    if (it->camino.n > 0 && !oculto) {
        if (pinta_r && e->hay_patron_r) {
            // Relleno con patrón: no se sustituye por el color plano vigente.
            if (it->disp->rellenar_patron) {
                PatronRelleno pr = patron_relleno_actual(it);
                it->paint_seq++;
                it->disp->rellenar_patron(it->ctx, &it->camino, regla, &pr, &clip);
            }
        } else if (pinta_r && it->disp->rellenar) {
            it->paint_seq++;
            it->disp->rellenar(it->ctx, &it->camino, regla, e->relleno, e->opacidad_r,
                               &clip);
        }
        if (pinta_t && e->hay_patron_t && e->patron_t && it->disp->trazar_patron) {
            PatronRelleno pr = patron_trazo_actual(it);
            const double *gp_p = estado_guion_ptr(e);
            it->paint_seq++;
            it->disp->trazar_patron(it->ctx, &it->camino, &pr, e->opacidad_t,
                                    e->grosor, e->extremo, e->union_, e->inglete,
                                    gp_p, gp_p ? e->n_guion : 0,
                                    e->fase, e->ctm, &clip);
        } else if (pinta_t && it->disp->trazar) {
            it->paint_seq++;
            double n1 = hypot(e->ctm.a, e->ctm.b);
            double n2 = hypot(e->ctm.c, e->ctm.d);
            int deforme = (n1 > 0.0 && n2 > 0.0) &&
                          (fabs(e->ctm.a * e->ctm.c + e->ctm.b * e->ctm.d) > 1e-4 * n1 * n2 ||
                           fabs(n1 - n2) > 1e-4 * fmax(n1, n2));
            if (deforme && it->disp->trazar_ctm) {
                const double *gp_c = estado_guion_ptr(e);
                it->disp->trazar_ctm(it->ctx, &it->camino, e->trazo, e->opacidad_t,
                                     e->grosor, e->extremo, e->union_, e->inglete,
                                     gp_c, gp_c ? e->n_guion : 0,
                                     e->fase, e->ctm, &clip);
            } else {
                double sc = escala_ctm_trazo(e->ctm);
                double g_esc[64];
                double *g_heap = NULL;
                const double *gp = estado_guion_ptr(e);
                int ng = gp ? e->n_guion : 0;
                double fase = e->fase;
                if (gp && sc != 1.0) {
                    double *dst = g_esc;
                    if (ng > 64) {
                        g_heap = (double *)malloc((size_t)ng * sizeof(double));
                        dst = g_heap;
                    }
                    if (dst) {
                        for (int gi = 0; gi < ng; gi++) dst[gi] = gp[gi] * sc;
                        gp = dst;
                        fase *= sc;
                    }
                }
                it->disp->trazar(it->ctx, &it->camino, e->trazo, e->opacidad_t,
                                 e->grosor * sc, e->extremo, e->union_, e->inglete,
                                 gp, ng, fase, &clip);
                free(g_heap);
            }
        }
    }
    if (grupo) {
        it->disp->grupo_fin(it->ctx);
        if (es_ko && it->disp->grupo_knockout) it->disp->grupo_knockout(it->ctx, 0);
    }
    if (e->hay_w) {
        e->hay_w = 0;
        if (!oculto && it->camino.n > 0) {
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

static int fuente_type0(Interprete *it, const PdfObj *f) {
    const char *s = nombre_de(dget(it, f, "Subtype"));
    return s && strcmp(s, "Type0") == 0;
}

static int fuente_type3(Interprete *it, const PdfObj *f) {
    const char *s = nombre_de(dget(it, f, "Subtype"));
    return s && strcmp(s, "Type3") == 0;
}

static const CMap *cmap_de_enc_prof(Interprete *it, const PdfObj *enc,
                                    const PdfObj *vistos[64], int prof) {
    enc = resuelve(it, enc);
    if (!enc || prof >= 64) return NULL;
    for (int i = 0; i < prof; i++)
        if (vistos[i] == enc) return NULL;
    for (int i = 0; i < it->n_cmaps; i++)
        if (it->cmaps[i].enc == enc) return it->cmaps[i].cmap;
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
            const PdfObj *use_cm = dget(it, enc, "UseCMap");
            if (use_cm) {
                vistos[prof] = enc;
                const CMap *padre = cmap_de_enc_prof(it, use_cm, vistos, prof + 1);
                if (padre) cmap_establecer_padre(cm, padre);
            }
        }
    }
    if (it->n_cmaps == it->cap_cmaps) {
        int ncap = it->cap_cmaps ? it->cap_cmaps * 2 : 8;
        CMapGuardado *nc = (CMapGuardado *)a_realloc(it->cmaps, (size_t)ncap * sizeof *nc);
        if (!nc) {
            if (cm) cmap_libre(cm);
            return NULL;
        }
        it->cmaps = nc;
        it->cap_cmaps = ncap;
    }
    it->cmaps[it->n_cmaps].enc = enc;
    it->cmaps[it->n_cmaps].cmap = cm;
    it->n_cmaps++;
    return cm;
}

static const CMap *cmap_de_enc(Interprete *it, const PdfObj *enc) {
    const PdfObj *vistos[64];
    memset(vistos, 0, sizeof vistos);
    return cmap_de_enc_prof(it, enc, vistos, 0);
}

// Se define tras bucle(): ejecuta los CharProcs de una fuente Type3.
static void mostrar_type3(Interprete *it, const unsigned char *s, size_t n);

static const char *codificacion_de(const PdfObj *fuente_obj);
static int codigo_unicode(const char *codificacion, int codigo);
static const char *diferencia_nombre_c(const PdfObj *fuente_obj, int codigo);
static FuenteTexto *fuente_texto_info(Interprete *it, const Estado *e);

static double ancho_simple(Interprete *it, const PdfObj *f, unsigned code) {
    // Los 256 anchos de una fuente simple se resuelven una sola vez: mostrar un
    // rótulo consulta /Widths por cada carácter y el mismo objeto se repite.
    if (!it->cache_ancho_valido || it->cache_ancho_obj != f) {
        const PdfObj *first = dget(it, f, "FirstChar");
        const PdfObj *widths = dget(it, f, "Widths");
        const PdfObj *fd = dget(it, f, "FontDescriptor");
        const PdfObj *miss = dget(it, f, "MissingWidth");
        if (!miss && fd) miss = dget(it, fd, "MissingWidth");
        double falta = num_de(miss, 0);
        int primero = 0, nw = 0;
        if (widths && pdf_tipo(widths) == PDF_ARRAY && first && pdf_tipo(first) == PDF_NUM) {
            // FirstChar es un código de 8 bits; fuera de [0,255] no hay anchura.
            primero = entero_acotado(pdf_num(first, 0), 0, 255);
            nw = pdf_array_len(widths);
        }
        int emb = fd && (dget(it, fd, "FontFile") || dget(it, fd, "FontFile2") ||
                         dget(it, fd, "FontFile3"));
        const char *bf = nombre_de(dget(it, f, "BaseFont"));
        int std14 = (!emb && bf) ? fuente_std14_indice(bf) : -1;
        const char *cod = NULL;
        const PdfObj *dif_o = NULL;
        FuenteTexto *ft = NULL;
        if (nw < 256 && (std14 >= 0 || emb)) {
            cod = codificacion_de(f);
            int sim = fd && (((int)num_de(dget(it, fd, "Flags"), 0)) & 4) != 0;
            const char *sub = nombre_de(dget(it, f, "Subtype"));
            if (!cod && !sim && sub &&
                (strcmp(sub, "Type1") == 0 || strcmp(sub, "MMType1") == 0))
                cod = "StandardEncoding";
            const PdfObj *enc_o = dget(it, f, "Encoding");
            dif_o = (enc_o && pdf_tipo(enc_o) == PDF_DIC)
                        ? dget(it, enc_o, "Differences")
                        : NULL;
            if (emb && nw == 0 && it->estado.fuente_obj == f)
                ft = fuente_texto_info(it, &it->estado);
        }
        for (int i = 0; i < 256; i++) {
            double w = 0;
            int hay_w = 0;
            int idx = i - primero;
            if (nw > 0 && idx >= 0 && idx < nw) {
                const PdfObj *o = resuelve(it, pdf_array_get(widths, idx));
                if (o && pdf_tipo(o) == PDF_NUM) {
                    w = pdf_num(o, 0);
                    hay_w = 1;
                }
            }
            if (!hay_w) {
                if (nw > 0 && falta != 0) {
                    w = falta;
                } else if (std14 >= 0) {
                    int uc = codigo_unicode(cod, i);
                    int um = uc;
                    if (dif_o) {
                        const char *gn = diferencia_nombre_c(f, i);
                        if (gn) {
                            int ugn = nombre_glifo_a_unicode(gn);
                            if (ugn >= 0) um = ugn;
                        }
                    }
                    double w14 = fuente_std14_ancho(std14, i, um);
                    w = w14 > 0.0 ? w14 * 1000.0 : (falta != 0 ? falta : 500.0);
                } else if (emb && ft && ft->fuente) {
                    int uc = codigo_unicode(cod, i);
                    int um = uc;
                    if (dif_o) {
                        const char *gn = diferencia_nombre_c(f, i);
                        if (gn) {
                            int ugn = nombre_glifo_a_unicode(gn);
                            if (ugn >= 0) um = ugn;
                        }
                    }
                    double we = fuente_avance(ft->fuente, um);
                    w = we > 0.0 ? we * 1000.0 : (falta != 0 ? falta : 500.0);
                } else {
                    w = falta != 0 ? falta : 500.0;
                }
            }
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
                // Los códigos de una fuente Type0 son de 16 bits; descartar CIDs negativos.
                double c1d = pdf_num(a, -1);
                if (!isfinite(c1d) || c1d < 0 || c1d > 65535) {
                    const PdfObj *b = resuelve(it, pdf_array_get(w, i + 1));
                    i += (b && pdf_tipo(b) == PDF_ARRAY) ? 2 : 3;
                    continue;
                }
                int c1 = (int)c1d;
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
                    double c2d = pdf_num(b, -1);
                    if (isfinite(c2d) && c2d >= c1d && c2d <= 65535) {
                        int c2 = (int)c2d;
                        const PdfObj *c = resuelve(it, pdf_array_get(w, i + 2));
                        if ((int)code >= c1 && (int)code <= c2 && c && pdf_tipo(c) == PDF_NUM)
                            return pdf_num(c, 0);
                    }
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

static const char *diferencia_nombre_c(const PdfObj *fuente_obj, int codigo) {
    const PdfObj *enc = fuente_obj ? pdf_dict_get(fuente_obj, "Encoding") : NULL;
    const PdfObj *dif = enc ? pdf_dict_get(enc, "Differences") : NULL;
    if (!dif) return NULL;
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

// Fuente del estado de texto, cargada una sola vez por objeto (o por nombre si
// el recurso falta). Devuelve NULL solo si no hay memoria.
static FuenteTexto *fuente_texto_info(Interprete *it, const Estado *e) {
    const PdfObj *objeto = e->fuente_obj;
    for (int i = 0; i < it->n_fuentes; i++) {
        FuenteTexto *ft = &it->fuentes[i];
        if (ft->objeto != objeto) continue;
        if (!objeto && strcmp(ft->nombre, e->fuente) != 0) continue;
        return ft;
    }
    Fuente *f = NULL;
    uint8_t *datos = NULL;
    const CMap *cm = NULL;
    uint8_t *cid_a_gid = NULL;
    size_t cid_a_gid_n = 0;
    int simbolica = 0;
    int es_fallback = 0;
    if (objeto) {
        const PdfObj *desc = dget(it, objeto, "FontDescriptor");
        const PdfObj *df_comp = NULL;
        if (!desc && fuente_type0(it, objeto)) {
            const PdfObj *dfs = dget(it, objeto, "DescendantFonts");
            if (dfs && pdf_tipo(dfs) == PDF_ARRAY)
                df_comp = resuelve(it, pdf_array_get(dfs, 0));
            if (df_comp) desc = dget(it, df_comp, "FontDescriptor");
        }
        const PdfObj *ff2 = desc ? dget(it, desc, "FontFile2") : NULL;
        const PdfObj *ff3 = desc ? dget(it, desc, "FontFile3") : NULL;
        const PdfObj *ff1 = desc ? dget(it, desc, "FontFile") : NULL;
        size_t n = 0;
        if (ff2) {
            datos = pdf_stream(ff2, &n);
            if (datos) f = fuente_ttf(datos, n);
        } else if (ff3) {
            datos = pdf_stream(ff3, &n);
            if (datos) {
                const char *sub = nombre_de(dget(it, ff3, "Subtype"));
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
        if (!f) {
            const PdfObj *base = dget(it, objeto, "BaseFont");
            const char *nombre = base ? pdf_nombre(base) : NULL;
            f = fuente_estandar14(nombre ? nombre : "Helvetica");
            es_fallback = 1;
        }
        if (f && desc) {
            int flags = (int)num_de(dget(it, desc, "Flags"), 0);
            if ((flags & 4) && !dget(it, objeto, "Encoding")) {
                simbolica = 1;
                fuente_establecer_simbolica(f, 1);
            }
        }
        if (f && fuente_type0(it, objeto)) {
            const PdfObj *enc = dget(it, objeto, "Encoding");
            cm = enc ? cmap_de_enc(it, enc) : NULL;
            if (!df_comp) {
                const PdfObj *dfs = dget(it, objeto, "DescendantFonts");
                if (dfs && pdf_tipo(dfs) == PDF_ARRAY)
                    df_comp = resuelve(it, pdf_array_get(dfs, 0));
            }
            if (df_comp) {
                const PdfObj *mapa = dget(it, df_comp, "CIDToGIDMap");
                if (mapa && pdf_tipo(mapa) == PDF_STREAM)
                    cid_a_gid = pdf_stream(mapa, &cid_a_gid_n);
            }
        }
    } else {
        f = fuente_estandar14(e->fuente[0] ? e->fuente : "Helvetica");
        es_fallback = 1;
    }
    if (!f) {
        free(cid_a_gid);
        return NULL;
    }
    if (it->n_fuentes == it->cap_fuentes) {
        int ncap = it->cap_fuentes ? it->cap_fuentes * 2 : 4;
        FuenteTexto *nf = (FuenteTexto *)a_realloc(it->fuentes, (size_t)ncap * sizeof *nf);
        if (!nf) {
            fuente_libre(f);
            free(datos);
            free(cid_a_gid);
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
    ft->cmap = cm;
    ft->cid_a_gid = cid_a_gid;
    ft->cid_a_gid_n = cid_a_gid_n;
    ft->simbolica = simbolica;
    ft->es_fallback = es_fallback;
    return ft;
}

static void suelta_fuentes_texto(Interprete *it) {
    for (int i = 0; i < it->n_fuentes; i++) {
        fuente_libre(it->fuentes[i].fuente);
        free(it->fuentes[i].datos);
        free(it->fuentes[i].cid_a_gid);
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
static void contorno_glifos(Interprete *it, const FuenteTexto *ft, const Estado *e,
                            const uint8_t *s, size_t n, int compuesta,
                            const char *codificacion, Matriz m, RutaContenido *r) {
    Fuente *f = ft->fuente;
    const PdfObj *fobj = e->fuente_obj;
    const PdfObj *enc_o = (!compuesta && fobj) ? pdf_dict_get(fobj, "Encoding") : NULL;
    const PdfObj *dif_o =
        (enc_o && pdf_tipo(enc_o) == PDF_DICT) ? pdf_dict_get(enc_o, "Differences") : NULL;
    double tc_em = e->tam_fuente != 0.0 ? e->interletra / e->tam_fuente : 0.0;
    double tw_em = e->tam_fuente != 0.0 ? e->interpalabra / e->tam_fuente : 0.0;
    double avance = 0;
    Punto inicio = {0, 0};
    for (size_t i = 0; i < n && it->error == A_OK;) {
        uint32_t cid_val = 0;
        int codigo, paso, cid_ok = 1;
        if (compuesta) {
            if (ft->cmap) {
                size_t cons = 0;
                cid_ok = cmap_decodificar(ft->cmap, s + i, n - i, &cid_val, &cons);
                if (cons == 0) cons = 1;
                codigo = (int)(cid_val & 0xFFFFu);
                paso = (int)cons;
            } else if (i + 1 < n) {
                codigo = ((int)s[i] << 8) | (int)s[i + 1];
                cid_val = (uint32_t)codigo;
                paso = 2;
            } else {
                codigo = s[i];
                cid_val = (uint32_t)codigo;
                paso = 1;
            }
        } else {
            codigo = s[i];
            paso = 1;
        }
        RutaGlifo g;
        glifo_inicia(&g);
        int res = 0;
        double av = 0.0;
        if (compuesta) {
            if (!cid_ok) {
                i += (size_t)paso;
                continue;
            }
            if (!ft->cid_a_gid && fuente_es_cff_cid(f)) {
                int cid_i = cid_val <= 0x7fffffffu ? (int)cid_val : -1;
                res = cid_i >= 0 ? fuente_glifo_cid(f, cid_i, &g, NULL) : 0;
                av = fobj ? ancho_type0(it, fobj, (unsigned)codigo) / 1000.0
                          : (cid_i >= 0 ? fuente_avance_cid(f, cid_i) : 0.0);
            } else {
                int gid = (int)cid_val;
                if (ft->cid_a_gid && cid_val < ft->cid_a_gid_n / 2u)
                    gid = ((int)ft->cid_a_gid[2u * cid_val] << 8) |
                          (int)ft->cid_a_gid[2u * cid_val + 1u];
                res = fuente_glifo_gid(f, gid, &g, NULL);
                av = fobj ? ancho_type0(it, fobj, (unsigned)codigo) / 1000.0
                          : fuente_avance_gid(f, gid);
            }
        } else {
            int unicode = codigo_unicode(codificacion, codigo);
            const char *gn = dif_o ? diferencia_nombre_c(fobj, codigo) : NULL;
            if (ft->es_fallback &&
                (unicode == ' ' || unicode == '\t' || unicode == '\n' || unicode == '\r')) {
                res = 0;
            } else if (gn) {
                res = fuente_glifo_nombre(f, gn, &g, NULL);
                if (res <= 0) res = fuente_glifo(f, unicode, &g, NULL);
            } else if (ft->simbolica && !enc_o) {
                int gid = fuente_glifo_por_cod_simbolico(f, codigo);
                res = gid > 0 ? fuente_glifo_gid(f, gid, &g, NULL) : 0;
                if (res <= 0) res = fuente_glifo(f, unicode, &g, NULL);
            } else {
                res = fuente_glifo(f, unicode, &g, NULL);
            }
            av = fobj ? ancho_simple(it, fobj, (unsigned)codigo) / 1000.0
                      : fuente_avance(f, unicode);
        }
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
        avance += av + tc_em + (paso == 1 && s[i] == 0x20 ? tw_em : 0.0);
        i += (size_t)paso;
    }
}

static void clip_texto_anexar(Interprete *it, const RutaContenido *r) {
    if (!r || r->n == 0) return;
    if (r->n > SIZE_MAX - it->clip_texto.n) {
        it->error = A_ERR_LIMITE;
        return;
    }
    size_t necesita = it->clip_texto.n + r->n;
    if (necesita > it->clip_texto_cap) {
        size_t ncap = it->clip_texto_cap ? it->clip_texto_cap : 64;
        while (ncap < necesita) {
            if (ncap > SIZE_MAX / 2) {
                ncap = necesita;
                break;
            }
            ncap *= 2;
        }
        if (ncap > SIZE_MAX / sizeof(Segmento)) {
            it->error = A_ERR_MEMORIA;
            return;
        }
        Segmento *nuevo =
            (Segmento *)a_realloc(it->clip_texto_buf, ncap * sizeof(Segmento));
        if (!nuevo) {
            it->error = A_ERR_MEMORIA;
            return;
        }
        it->clip_texto_buf = nuevo;
        it->clip_texto_cap = ncap;
        it->clip_texto.seg = nuevo;
        it->clip_texto.cap = ncap;
    }
    memcpy(it->clip_texto.seg + it->clip_texto.n, r->seg, r->n * sizeof(Segmento));
    it->clip_texto.n += r->n;
    it->clip_texto.caja = rect_union(it->clip_texto.caja, r->caja);
}

static void cierra_bt_ko(Interprete *it) {
    if (it->bt_grupo_ko) {
        if (it->disp && it->disp->grupo_fin) it->disp->grupo_fin(it->ctx);
        it->bt_grupo_ko = 0;
    }
}

static int es_delimitador_pdf(unsigned char c) {
    return c == '(' || c == ')' || c == '<' || c == '>' || c == '[' || c == ']' ||
           c == '{' || c == '}' || c == '/' || c == '%';
}

static int flujo_tiene_op(const uint8_t *datos, size_t n, size_t pos,
                          size_t max_bytes, const char *op_buscar,
                          const char *op_fin, const char *op_fin2,
                          size_t *pos_fin_out) {
    if (!datos || pos >= n) {
        if (pos_fin_out) *pos_fin_out = pos;
        return 0;
    }
    size_t rem = n - pos;
    size_t fin = pos + (max_bytes < rem ? max_bytes : rem);
    size_t len_b = op_buscar ? strlen(op_buscar) : 0;
    size_t len_f = op_fin ? strlen(op_fin) : 0;
    size_t len_f2 = op_fin2 ? strlen(op_fin2) : 0;
    size_t i = pos;
    while (i < fin) {
        unsigned char c = datos[i];
        if (es_espacio(c)) {
            i++;
            continue;
        }
        if (c == '%') {
            while (i < fin && datos[i] != '\n' && datos[i] != '\r') i++;
            continue;
        }
        if (c == '(') {
            int paren = 1;
            i++;
            while (i < fin && paren > 0) {
                if (datos[i] == '\\') {
                    i += (i + 1 < fin) ? 2 : 1;
                    continue;
                }
                if (datos[i] == '(') paren++;
                else if (datos[i] == ')') paren--;
                i++;
            }
            continue;
        }
        if (c == '<') {
            if (i + 1 < fin && datos[i + 1] == '<') {
                i += 2;
                continue;
            }
            i++;
            while (i < fin && datos[i] != '>') i++;
            if (i < fin) i++;
            continue;
        }
        if (c == '>') {
            i += (i + 1 < fin && datos[i + 1] == '>') ? 2 : 1;
            continue;
        }
        if (c == '/') {
            i++;
            while (i < fin && !es_espacio(datos[i]) && !es_delimitador_pdf(datos[i])) i++;
            continue;
        }
        if (es_delimitador_pdf(c)) {
            i++;
            continue;
        }
        size_t ini_w = i;
        while (i < fin && !es_espacio(datos[i]) && !es_delimitador_pdf(datos[i])) i++;
        size_t len_w = i - ini_w;
        if (len_b > 0 && len_w == len_b && memcmp(datos + ini_w, op_buscar, len_b) == 0) {
            if (pos_fin_out) *pos_fin_out = ini_w;
            return 1;
        }
        if (len_f > 0 && len_w == len_f && memcmp(datos + ini_w, op_fin, len_f) == 0) {
            if (pos_fin_out) *pos_fin_out = ini_w;
            return 0;
        }
        if (len_f2 > 0 && len_w == len_f2 && memcmp(datos + ini_w, op_fin2, len_f2) == 0) {
            if (pos_fin_out) *pos_fin_out = ini_w;
            return 0;
        }
    }
    if (pos_fin_out) *pos_fin_out = fin;
    return 0;
}

static void texto_inicio(Interprete *it) {
    Estado *e = &it->estado;
    it->en_texto = 1;
    it->clip_texto.n = 0;
    it->clip_texto.caja = rect_vacio();
    it->bt_necesita_ko = 0;
    if (e->tk != 0 && it->disp->grupo_inicio && it->disp->grupo_fin) {
        if (e->opacidad_r < 1.0 - 1e-6 || e->opacidad_t < 1.0 - 1e-6 ||
            (e->fusion && strcmp(e->fusion, "Normal") != 0)) {
            it->bt_necesita_ko = 1;
        } else if (it->n_marcos > 0) {
            Marco *m = &it->marcos[it->n_marcos - 1];
            const Lexico *lx = &m->lex;
            if (lx->pos < m->bt_scan_fin) {
                it->bt_necesita_ko = m->bt_scan_res;
            } else {
                size_t scan_fin = lx->pos;
                int res = flujo_tiene_op(lx->datos, lx->n, lx->pos, 65536,
                                         "gs", "ET", "BT", &scan_fin);
                it->bt_necesita_ko = res;
                size_t rem = lx->n > lx->pos ? lx->n - lx->pos : 0;
                size_t win = lx->pos + (rem < 65536 ? rem : 65536);
                if (!res && scan_fin == win) {
                    m->bt_scan_fin = scan_fin;
                    m->bt_scan_res = 0;
                }
            }
        }
    }
    e->tm = e->tlm = matriz_identidad();
}

static void texto_fin(Interprete *it) {
    cierra_bt_ko(it);
    it->en_texto = 0;
    it->bt_necesita_ko = 0;
    if (it->clip_texto.n > 0) {
        clip_apunta(it, &it->clip_texto, REGLA_NO_CERO);
        if (it->disp->recortar)
            it->disp->recortar(it->ctx, &it->clip_texto, REGLA_NO_CERO);
    }
    it->clip_texto.n = 0;
    it->clip_texto.caja = rect_vacio();
}

static int fuente_vertical(Interprete *it, const PdfObj *f) {
    if (!f) return 0;
    const PdfObj *enc = dget(it, f, "Encoding");
    if (!enc) return 0;
    if (pdf_tipo(enc) == PDF_NOMBRE) {
        const char *n = pdf_nombre(enc);
        if (!n) return 0;
        size_t l = strlen(n);
        if ((l >= 2 && n[l - 2] == '-' && n[l - 1] == 'V') ||
            strcmp(n, "OneByteIdentityV") == 0)
            return 1;
        return 0;
    }
    if (pdf_tipo(enc) == PDF_DICT || pdf_tipo(enc) == PDF_STREAM) {
        const PdfObj *wm = dget(it, enc, "WMode");
        if (wm && pdf_tipo(wm) == PDF_NUM && pdf_num(wm, 0) != 0) return 1;
        if (pdf_tipo(enc) == PDF_STREAM) {
            const CMap *cm = cmap_de_enc(it, enc);
            if (cm && cmap_wmode(cm)) return 1;
        }
    }
    return 0;
}

static void mostrar(Interprete *it, const unsigned char *s, size_t n) {
    Estado *e = &it->estado;
    if (n == 0) return;
    if (fuente_type3(it, e->fuente_obj)) {
        // ISO 32000-1 §9.3.6: 3 Tr oculta los glifos de Type 3 pero mantiene el avance de e->tm.
        if (e->modo_render == 3) {
            static const Dispositivo disp_nulo = {0};
            const Dispositivo *disp_orig = it->disp;
            it->disp = &disp_nulo;
            mostrar_type3(it, s, n);
            it->disp = disp_orig;
            return;
        }
        if (it->en_texto && !it->bt_grupo_ko && e->tk != 0 &&
            (it->bt_necesita_ko || e->opacidad_r < 1.0 - 1e-6 || e->opacidad_t < 1.0 - 1e-6 ||
             (e->fusion && strcmp(e->fusion, "Normal") != 0)) &&
            it->disp->grupo_inicio && it->disp->grupo_fin) {
            Grupo gko;
            memset(&gko, 0, sizeof gko);
            gko.fusion = "Normal";
            gko.alfa = 1.0;
            gko.aislado = 0;
            gko.knockout = 1;
            gko.caja = it->caja_clip;
            it->disp->grupo_inicio(it->ctx, &gko);
            it->bt_grupo_ko = 1;
            it->bt_grupo_ko_estado = it->n_estado;
        }
        mostrar_type3(it, s, n);
        return;
    }
    Matriz esc = {e->tam_fuente * e->escala_h, 0, 0, e->tam_fuente, 0, e->subida};
    // Trm = Tfs · Tm · CTM, en ese orden: el escalado de la fuente se aplica
    // al glifo primero, luego la matriz de texto y por último la CTM.
    // (matriz_mul compone como el producto de filas: el primer operando se
    // aplica antes que el segundo.)
    Matriz matriz = matriz_mul(matriz_mul(esc, e->tm), e->ctm);
    int compuesta = e->fuente_obj == it->cache_tf_obj ? it->cache_tf_type0
                                                      : fuente_type0(it, e->fuente_obj);
    int mr = e->modo_render;
    int rellena_t = (mr == 0 || mr == 2 || mr == 4 || mr == 6);
    int traza_t = (mr == 1 || mr == 2 || mr == 5 || mr == 6);
    int usa_patron_r = e->hay_patron_r && rellena_t;
    int usa_patron_t = e->hay_patron_t && e->patron_t && traza_t &&
                       it->disp->trazar_patron != NULL;
    int oculto = it->oc_oculto > 0;
    int necesita_contorno = !oculto && (usa_patron_r || usa_patron_t || mr >= 4);
    MarcaArena marca_t;
    memset(&marca_t, 0, sizeof marca_t);
    int marca_valida = 0;
    RutaContenido ruta_local;
    memset(&ruta_local, 0, sizeof ruta_local);
    ruta_local.caja = rect_vacio();
    int hay_ruta = 0;
    if (necesita_contorno) {
        FuenteTexto *ft = fuente_texto_info(it, e);
        if (!ft) {
            it->error = A_ERR_MEMORIA;
        } else {
            marca_t = arena_marca(&it->arena_texto);
            marca_valida = 1;
            contorno_glifos(it, ft, e, s, n, compuesta, codificacion_de(e->fuente_obj),
                            matriz, &ruta_local);
            hay_ruta = ruta_local.n > 0;
        }
    }
    int dibuja_patron_r = !oculto && usa_patron_r && hay_ruta && it->disp->rellenar_patron;
    int dibuja_patron_t = !oculto && usa_patron_t && hay_ruta && it->disp->trazar_patron;
    int dibuja_texto = 0;
    int mr_texto = mr;
    if (usa_patron_r && usa_patron_t) {
        dibuja_texto = 0;
    } else if (usa_patron_r) {
        dibuja_texto = !oculto && it->disp->texto && traza_t;
        mr_texto = 1;
    } else if (usa_patron_t) {
        dibuja_texto = !oculto && it->disp->texto && rellena_t;
        mr_texto = 0;
    } else {
        dibuja_texto = !oculto && it->disp->texto;
    }
    int glifo_unico_n = (n == 1 && !compuesta);
    if (!glifo_unico_n && compuesta && n <= 2) {
        const PdfObj *enc_u = dget(it, e->fuente_obj, "Encoding");
        const char *en_u = (enc_u && pdf_tipo(enc_u) == PDF_NOMBRE) ? pdf_nombre(enc_u) : NULL;
        if (n == 2 && en_u &&
            (strcmp(en_u, "Identity-H") == 0 || strcmp(en_u, "Identity-V") == 0)) {
            glifo_unico_n = 1;
        } else if (n == 1 && en_u &&
                   (strcmp(en_u, "OneByteIdentityH") == 0 ||
                    strcmp(en_u, "OneByteIdentityV") == 0)) {
            glifo_unico_n = 1;
        } else if (enc_u && pdf_tipo(enc_u) == PDF_STREAM) {
            const CMap *cm_u = cmap_de_enc(it, enc_u);
            uint32_t cid_tmp = 0;
            size_t cons_tmp = 0;
            if (cm_u && cmap_decodificar(cm_u, s, n, &cid_tmp, &cons_tmp) && cons_tmp == n)
                glifo_unico_n = 1;
        }
    }
    int es_glifo_unico = (dibuja_texto && !dibuja_patron_r && !dibuja_patron_t &&
                          mr == 0 && !e->smask &&
                          (!e->fusion || strcmp(e->fusion, "Normal") == 0) &&
                          glifo_unico_n);
    if (dibuja_texto && it->en_texto && !it->bt_grupo_ko && e->tk != 0 &&
        (it->bt_necesita_ko || e->opacidad_r < 1.0 - 1e-6 || e->opacidad_t < 1.0 - 1e-6 ||
         (e->fusion && strcmp(e->fusion, "Normal") != 0)) &&
        it->disp->grupo_inicio && it->disp->grupo_fin) {
        Grupo gko;
        memset(&gko, 0, sizeof gko);
        gko.fusion = "Normal";
        gko.alfa = 1.0;
        gko.aislado = 0;
        gko.knockout = 1;
        gko.caja = it->caja_clip;
        it->disp->grupo_inicio(it->ctx, &gko);
        it->bt_grupo_ko = 1;
        it->bt_grupo_ko_estado = it->n_estado;
    }
    int grupo = (dibuja_texto || dibuja_patron_r || dibuja_patron_t) && !es_glifo_unico
                    ? abre_grupo_objeto(it, e->opacidad_r)
                    : 0;
    if (dibuja_patron_r) {
        PatronRelleno pr = patron_relleno_actual(it);
        Clip clip = clip_actual(it);
        it->paint_seq++;
        it->disp->rellenar_patron(it->ctx, &ruta_local, REGLA_NO_CERO, &pr, &clip);
    }
    if (dibuja_patron_t) {
        PatronRelleno pr_t = patron_trazo_actual(it);
        Clip clip = clip_actual(it);
        const double *gp_pt = estado_guion_ptr(e);
        it->paint_seq++;
        it->disp->trazar_patron(it->ctx, &ruta_local, &pr_t, e->opacidad_t,
                                e->grosor, e->extremo, e->union_, e->inglete,
                                gp_pt, gp_pt ? e->n_guion : 0, e->fase, e->ctm, &clip);
    }
    int colapsado_cero = 0;
    if (dibuja_texto) {
        size_t n_dib = n;
        if (!compuesta && n > 64 && mr == 0 && !e->smask && e->opacidad_r >= 1.0 &&
            (!e->fusion || strcmp(e->fusion, "Normal") == 0)) {
            // Colapsa ráfagas de bytes idénticos con avance nulo (p. ej. Tc = -ancho):
            // en relleno opaco normal son exactamente idempotentes.
            unsigned char c0 = s[0];
            double adv0 = ancho_simple(it, e->fuente_obj, c0) / 1000.0 * e->tam_fuente +
                          e->interletra + (c0 == 32 ? e->interpalabra : 0.0);
            if (fabs(adv0) <= 1e-6) {
                int iguales = 1;
                for (size_t i = 1; i < n; i++) {
                    if (s[i] != c0) {
                        iguales = 0;
                        break;
                    }
                }
                if (iguales) {
                    n_dib = 1;
                    colapsado_cero = 1;
                }
            }
        }
        Texto t;
        memset(&t, 0, sizeof t);
        t.fuente = e->fuente;
        t.fuente_obj = e->fuente_obj;
        t.tamano = e->tam_fuente;
        t.matriz = matriz;
        t.cadena = s;
        t.n = n_dib;
        t.color = e->relleno;
        if (es_glifo_unico) t.color.a = (float)acota01(e->opacidad_r);
        t.modo_render = mr_texto;
        t.color_trazo = e->trazo;
        double sc_ctm = escala_ctm_trazo(e->ctm);
        double g_esc_t[64];
        double *g_heap_t = NULL;
        const double *gp_t = estado_guion_ptr(e);
        int ng = gp_t ? e->n_guion : 0;
        double fase_t = e->fase;
        if (gp_t) {
            if (sc_ctm != 1.0) {
                double *dst = g_esc_t;
                if (ng > 64) {
                    g_heap_t = (double *)malloc((size_t)ng * sizeof(double));
                    dst = g_heap_t;
                }
                if (dst) {
                    for (int gi = 0; gi < ng; gi++) dst[gi] = gp_t[gi] * sc_ctm;
                    gp_t = dst;
                    fase_t *= sc_ctm;
                }
            }
            t.n_guion_trazo = ng;
        }
        t.grosor_trazo = (e->grosor > 0.0) ? e->grosor * sc_ctm : -1.0;
        t.extremo_trazo = e->extremo;
        t.union_trazo = e->union_;
        t.inglete_trazo = e->inglete;
        t.interletra = e->interletra;
        t.interpalabra = e->interpalabra;
        t.escala_h = e->escala_h;
        t.guion_trazo = gp_t;
        t.fase_trazo = fase_t;
        Clip clip = clip_actual(it);
        it->paint_seq++;
        it->disp->texto(it->ctx, &t, &clip);
        free(g_heap_t);
    }
    if (grupo) it->disp->grupo_fin(it->ctx);
    // Tr 4-7: el texto también recorta. Dentro de BT..ET se acumulan todos los
    // contornos en una única ruta que se aplica en ET (ISO 32000-1 §9.3.6).
    if (!oculto && mr >= 4 && hay_ruta) {
        if (it->en_texto) {
            clip_texto_anexar(it, &ruta_local);
        } else {
            clip_apunta(it, &ruta_local, REGLA_NO_CERO);
            if (it->disp->recortar)
                it->disp->recortar(it->ctx, &ruta_local, REGLA_NO_CERO);
        }
    }
    if (marca_valida) arena_rebobina(&it->arena_texto, marca_t);
    double em = 0;
    int codigos = 0, espacios = 0;
    if (compuesta) {
        const PdfObj *enc_t0 = dget(it, e->fuente_obj, "Encoding");
        const char *en_t0 = (enc_t0 && pdf_tipo(enc_t0) == PDF_NOMBRE) ? pdf_nombre(enc_t0) : NULL;
        int es_id2 = en_t0 && (strcmp(en_t0, "Identity-H") == 0 || strcmp(en_t0, "Identity-V") == 0);
        int es_id1 = en_t0 && (strcmp(en_t0, "OneByteIdentityH") == 0 ||
                               strcmp(en_t0, "OneByteIdentityV") == 0);
        const CMap *cm_t0 = (!es_id2 && !es_id1 && enc_t0) ? cmap_de_enc(it, enc_t0) : NULL;
        size_t i = 0;
        if (cm_t0) {
            while (i < n) {
                uint32_t cid_v = 0;
                size_t cons = 0;
                (void)cmap_decodificar(cm_t0, s + i, n - i, &cid_v, &cons);
                if (cons == 0) cons = 1;
                em += ancho_type0(it, e->fuente_obj, (unsigned)(cid_v & 0xFFFFu)) / 1000.0;
                if (cons == 1 && s[i] == 32) espacios++;
                codigos++;
                i += cons;
            }
        } else if (es_id1) {
            while (i < n) {
                unsigned c = (unsigned)s[i++];
                em += ancho_type0(it, e->fuente_obj, c) / 1000.0;
                if (c == 32) espacios++;
                codigos++;
            }
        } else {
            // ISO 32000-1 §9.3.3: Tw solo aplica al código de un solo byte 0x20,
            // nunca a 0x0020 de dos bytes.
            while (i + 1 < n) {
                unsigned c = ((unsigned)s[i] << 8) | (unsigned)s[i + 1];
                em += ancho_type0(it, e->fuente_obj, c) / 1000.0;
                codigos++;
                i += 2;
            }
        }
    } else if (colapsado_cero) {
        double cod_d = (double)n;
        double esp_d = (s[0] == 32) ? cod_d : 0.0;
        double tx = (ancho_simple(it, e->fuente_obj, s[0]) / 1000.0 * e->tam_fuente * cod_d +
                     e->interletra * cod_d + e->interpalabra * esp_d) *
                    e->escala_h;
        e->tm = matriz_mul((Matriz){1, 0, 0, 1, tx, 0}, e->tm);
        return;
    } else {
        for (size_t i = 0; i < n; i++) {
            em += ancho_simple(it, e->fuente_obj, s[i]) / 1000.0;
            if (s[i] == 32) espacios++;
            codigos++;
        }
    }
    if (compuesta && fuente_vertical(it, e->fuente_obj)) {
        const PdfObj *df = dget(it, e->fuente_obj, "DescendantFonts");
        const PdfObj *desc = (df && pdf_tipo(df) == PDF_ARRAY) ? resuelve(it, pdf_array_get(df, 0)) : NULL;
        double wy = -1000.0;
        const PdfObj *dw2 = desc ? dget(it, desc, "DW2") : NULL;
        if (dw2 && pdf_tipo(dw2) == PDF_ARRAY && pdf_array_len(dw2) >= 2)
            wy = num_de(resuelve(it, pdf_array_get(dw2, 1)), -1000.0);
        double ty = (wy / 1000.0 * e->tam_fuente + e->interletra) * codigos +
                    e->interpalabra * espacios;
        e->tm = matriz_mul((Matriz){1, 0, 0, 1, 0, ty}, e->tm);
    } else {
        double tx =
            (em * e->tam_fuente + e->interletra * codigos + e->interpalabra * espacios) *
            e->escala_h;
        e->tm = matriz_mul((Matriz){1, 0, 0, 1, tx, 0}, e->tm);
    }
}

static void mostrar_tj(Interprete *it, const Valor *arr) {
    if (!arr || arr->tipo != V_ARRAY) return;
    Estado *e = &it->estado;
    int vertical = fuente_vertical(it, e->fuente_obj);
    int n_arr = arr->u.lista.n;
    int colapsar = (n_arr > 64 && !vertical && it->en_texto &&
                    (it->bt_grupo_ko ||
                     (e->tk != 0 && (e->opacidad_r < 1.0 - 1e-6 || it->bt_necesita_ko))) &&
                    e->modo_render == 0 && !e->hay_patron_r &&
                    !fuente_type3(it, e->fuente_obj) &&
                    !fuente_type0(it, e->fuente_obj));
    for (int i = 0; i < n_arr; i++) {
        const Valor *v = &arr->u.lista.v[i];
        if (v->tipo == V_CADENA) {
            if (colapsar && v->u.texto.n == 1 && i + 2 < n_arr &&
                arr->u.lista.v[i + 1].tipo == V_NUM &&
                arr->u.lista.v[i + 2].tipo == V_CADENA &&
                arr->u.lista.v[i + 2].u.texto.n == 1 &&
                arr->u.lista.v[i + 2].u.texto.p[0] == v->u.texto.p[0]) {
                unsigned char c0 = v->u.texto.p[0];
                double adv = ancho_simple(it, e->fuente_obj, c0) / 1000.0 * e->tam_fuente +
                             e->interletra + (c0 == 0x20 ? e->interpalabra : 0.0);
                double ajuste = -arr->u.lista.v[i + 1].u.num / 1000.0 * e->tam_fuente;
                double neto = (adv + ajuste) * e->escala_h;
                if (fabs(neto) <= 1e-4) {
                    e->tm = matriz_mul((Matriz){1, 0, 0, 1, neto, 0}, e->tm);
                    i++;  // salta el ajuste numérico; el siguiente bucle dibuja el par siguiente
                    continue;
                }
            }
            mostrar(it, v->u.texto.p, v->u.texto.n);
        } else if (v->tipo == V_NUM) {
            if (vertical) {
                double ajuste = -v->u.num / 1000.0 * e->tam_fuente;
                e->tm = matriz_mul((Matriz){1, 0, 0, 1, 0, ajuste}, e->tm);
            } else {
                double ajuste = -v->u.num / 1000.0 * e->tam_fuente * e->escala_h;
                e->tm = matriz_mul((Matriz){1, 0, 0, 1, ajuste, 0}, e->tm);
            }
        }
    }
}

// ------------------------------------------------------------------ estado gráfico

static int empuja_estado(Interprete *it) {
    // El clip también es estado gráfico: se guarda aquí para que Q y el cierre
    // de un Form lo restauren junto con la matriz y los colores.
    it->estado.n_recortes = it->n_recortes;
    it->estado.clip_base = it->clip_base;
    it->estado.clip_id = it->clip_id;
    it->estado.caja_clip = it->caja_clip;
    it->estado.marca_clip = arena_marca(&it->arena_clip);
    if (it->n_estado == it->cap_estado) {
        int ncap = it->cap_estado ? it->cap_estado * 2 : 16;
        if (ncap > 262144) {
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
    guion_largo_ref(it->estado.guion_largo);
    it->pila_estado[it->n_estado++] = it->estado;
    return 1;
}

// Abre un grupo temporal para un único objeto pintado (ISO 32000-1 §11.6.5.3):
// la /SMask y el /BM se aplican a ese objeto, no a un grupo compartido por
// operaciones consecutivas. `alfa` es el alfa de grupo (1.0 cuando la propia
// operación ya aplica su opacidad; opacidad_r para texto y sombreados).
static int abre_grupo_objeto(Interprete *it, double alfa) {
    if (it->oc_oculto > 0) return 0;
    if (!it->disp->grupo_inicio || !it->disp->grupo_fin) return 0;
    const char *fusion = it->estado.fusion;
    int distinta = fusion && strcmp(fusion, "Normal") != 0;
    int tiene_mask = it->estado.smask != NULL;
    if (!tiene_mask && !distinta && alfa >= 1.0) return 0;
    Grupo g;
    memset(&g, 0, sizeof g);
    g.mascara = it->estado.smask;
    g.mascara_luminancia = it->estado.smask_lum;
    g.fusion = fusion ? fusion : "Normal";
    g.alfa = alfa;
    g.aislado = 1;
    g.caja = it->caja_clip;
    if (tiene_mask) {
        g.smask_ctm = it->estado.smask_ctm;
        g.hay_smask_ctm = 1;
    }
    it->disp->grupo_inicio(it->ctx, &g);
    return 1;
}

static int bm_reconocido(const char *nombre) {
    if (!nombre) return 0;
    if (strcmp(nombre, "Normal") == 0 || strcmp(nombre, "Compatible") == 0) return 1;
    return trans_modo_por_nombre(nombre) != TRANS_NORMAL;
}

static void aplica_extgstate(Interprete *it, const PdfObj *eg) {
    Estado *e = &it->estado;
    if (eg && eg == e->ultimo_eg) return;
    const PdfObj *o;
    o = dget(it, eg, "CA");
    if (o && pdf_tipo(o) == PDF_NUM) e->opacidad_t = pdf_num(o, 0);
    o = dget(it, eg, "ca");
    if (o && pdf_tipo(o) == PDF_NUM) e->opacidad_r = pdf_num(o, 0);
    o = dget(it, eg, "TK");
    if (o && pdf_tipo(o) == PDF_BOOL) e->tk = pdf_bool(o, 1);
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
        if (k > 16384) k = 16384;
        double g_tmp[64] = {0};
        double *g_buf = k > 64 ? (double *)malloc((size_t)k * sizeof(double)) : g_tmp;
        if (!g_buf) {
            g_buf = g_tmp;
            k = 64;
        }
        for (int i = 0; i < k; i++) {
            const PdfObj *x = pdf_array_get(arr, i);
            g_buf[i] = x && pdf_tipo(x) == PDF_NUM ? pdf_num(x, 0) : 0;
        }
        estado_fijar_guion(e, g_buf, k);
        if (g_buf != g_tmp) free(g_buf);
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
        // ISO 32000-1 §11.6.3: en una lista, vale el primer modo reconocido
        // (Compatible equivale a Normal); si ninguno se reconoce, Normal.
        const char *elegido = "Normal";
        if (pdf_tipo(o) == PDF_ARRAY) {
            for (int i = 0, n_bm = pdf_array_len(o); i < n_bm; i++) {
                const char *nombre = nombre_de(resuelve(it, pdf_array_get(o, i)));
                if (bm_reconocido(nombre)) {
                    elegido = strcmp(nombre, "Compatible") == 0 ? "Normal" : nombre;
                    break;
                }
            }
        } else {
            const char *nombre = nombre_de(o);
            if (bm_reconocido(nombre))
                elegido = strcmp(nombre, "Compatible") == 0 ? "Normal" : nombre;
        }
        e->fusion = elegido;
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
    e->ultimo_eg = eg;
}

// Color inicial de un espacio de color según ISO 32000-1 tabla 74.
static Color color_inicial_espacio(const Espacio *esp) {
    double init[64] = {0};
    int nc = esp->componentes > 0 ? esp->componentes : 1;
    if (nc > 64) nc = 64;
    if (esp->es_tinta) {
        for (int i = 0; i < nc; i++) init[i] = 1.0;
    } else if (esp->es_icc) {
        if (esp->hay_icc_rango) {
            for (int i = 0; i < nc && i < 4; i++) {
                double lo = esp->icc_rango[2 * i];
                double hi = esp->icc_rango[2 * i + 1];
                if (lo < hi) {
                    if (init[i] < lo) init[i] = lo;
                    else if (init[i] > hi) init[i] = hi;
                }
            }
        }
    } else if (esp->tipo == ESP_CMYK) {
        init[3] = 1.0;
    } else if (esp->cs && esp->cs->tipo == CE_LAB) {
        if (0.0 < esp->cs->rango[0]) init[1] = esp->cs->rango[0];
        else if (0.0 > esp->cs->rango[1]) init[1] = esp->cs->rango[1];
        if (0.0 < esp->cs->rango[2]) init[2] = esp->cs->rango[2];
        else if (0.0 > esp->cs->rango[3]) init[2] = esp->cs->rango[3];
    }
    return color_de(esp, init, nc);
}

// g/G/rg/RG/k/K: sustituye por /DefaultGray|/DefaultRGB|/DefaultCMYK si el
// diccionario /Resources/ColorSpace del marco los define (ISO 32000-1 §8.6.5.6)
// y omite cambios de color tras d1 en un CharProc Type 3 (§9.6.5.3).
static void fija_color_dispositivo(Interprete *it, int trazo, int tipo, const double *comp,
                                   int nc) {
    if (it->t3_sin_color) return;
    Estado *e = &it->estado;
    Espacio esp;
    memset(&esp, 0, sizeof esp);
    Color c;
    const char *nom = (tipo == ESP_GRIS) ? "DeviceGray"
                                         : (tipo == ESP_RGB ? "DeviceRGB" : "DeviceCMYK");
    if (resuelve_default_cs(it, nom, &esp, 0)) {
        c = color_de(&esp, comp, nc);
    } else {
        esp.tipo = tipo;
        esp.componentes = nc;
        if (tipo == ESP_GRIS) c = color_gris(comp[0]);
        else if (tipo == ESP_RGB) c = color_de_rgb(comp[0], comp[1], comp[2]);
        else c = color_de_cmyk(comp[0], comp[1], comp[2], comp[3]);
    }
    if (trazo) {
        e->esp_trazo = esp;
        e->trazo = c;
        e->hay_patron_t = 0;
    } else {
        e->esp_relleno = esp;
        e->relleno = c;
        e->hay_patron_r = 0;
    }
}

static void op_cs(Interprete *it, int trazo) {
    if (it->n_pila < 1) {
        it->n_pila = 0;
        return;
    }
    if (it->t3_sin_color) {
        it->n_pila--;
        return;
    }
    Espacio esp;
    analiza_espacio_valor(it, valor_op(it, 1), &esp, 0);
    if (trazo) {
        it->estado.esp_trazo = esp;
        if (!esp.patron) {
            it->estado.trazo = color_inicial_espacio(&esp);
            it->estado.hay_patron_t = 0;
        }
    } else {
        it->estado.esp_relleno = esp;
        if (!esp.patron) {
            it->estado.relleno = color_inicial_espacio(&esp);
            it->estado.hay_patron_r = 0;
        }
    }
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
        if (it->t3_sin_color) {
            it->n_pila -= nb + 1;
            return;
        }
        const Valor *v = valor_op(it, 1);
        const PdfObj *po = v && v->tipo == V_NOMBRE
                               ? recurso(it, "Pattern", (const char *)v->u.texto.p)
                               : NULL;
        Color cbase = (Color){0, 0, 0, 1};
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
            cbase = color_de(&base, comp, nb);
        }
        if (trazo) {
            e->patron_t = po;
            e->sin_color_t = nb > 0;
            e->color_base_t = cbase;
            e->hay_patron_t = 1;
            e->patron_t_ctm = it->n_marcos > 0 ? it->marcos[it->n_marcos - 1].ctm_patron
                                               : matriz_identidad();
        } else {
            e->patron_r = po;
            e->sin_color_r = nb > 0;
            e->color_base_r = cbase;
            e->hay_patron_r = 1;
            e->patron_r_ctm = it->n_marcos > 0 ? it->marcos[it->n_marcos - 1].ctm_patron
                                               : matriz_identidad();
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
    if (it->t3_sin_color) {
        it->n_pila -= nc;
        return;
    }
    double comp[64] = {0};
    for (int i = 0; i < nc && i < 64; i++) comp[i] = num_op(it, nc - i);
    Color c = color_de(esp, comp, nc);
    if (trazo) {
        e->trazo = c;
        e->hay_patron_t = 0;
    } else {
        e->relleno = c;
        e->hay_patron_r = 0;
    }
    it->n_pila -= nc;
}

// ------------------------------------------------------------------ capas opcionales

// ¿Está `o` en la lista? Las listas son cortas (las OCG de un documento).
static int oc_en_lista(const PdfObj *const *lista, int n, const PdfObj *o) {
    for (int i = 0; i < n; i++)
        if (lista[i] == o) return 1;
    return 0;
}

static void oc_lista_pon(const PdfObj ***lista, int *n, int *cap, const PdfObj *o) {
    if (!o || oc_en_lista(*lista, *n, o)) return;
    if (*n == *cap) {
        int ncap = *cap ? *cap * 2 : 8;
        const PdfObj **nl =
            (const PdfObj **)a_realloc((void *)*lista, (size_t)ncap * sizeof *nl);
        if (!nl) return;
        *lista = nl;
        *cap = ncap;
    }
    (*lista)[(*n)++] = o;
}

// Visibilidad de un OCG suelto: /OFF manda; con /BaseState OFF solo se ven los
// de /ON.
static int ocg_oculto(Interprete *it, const PdfObj *o) {
    if (!o) return 0;
    if (oc_en_lista(it->oc_ocultos, it->n_oc_ocultos, o)) return 1;
    if (it->oc_base_off) return !oc_en_lista(it->oc_visibles, it->n_oc_visibles, o);
    return 0;
}

// Evalúa una política /P sobre los recuentos de OCGs visibles/ocultos (ISO 32000-1 §8.11.2.2).
static int ocmd_politica_oculto(const char *p, int n_on, int n_off) {
    if (n_on == 0 && n_off == 0) return 0;
    int visible;
    if (p && strcmp(p, "AllOn") == 0) visible = (n_off == 0);
    else if (p && strcmp(p, "AnyOff") == 0) visible = (n_off > 0);
    else if (p && strcmp(p, "AllOff") == 0) visible = (n_on == 0);
    else visible = (n_on > 0);  // /AnyOn por defecto
    return !visible;
}

// Evalúa una expresión /VE (ISO 32000-1 §8.11.2.2). Devuelve 1 visible,
// 0 oculto o -1 si la entrada es desconocida y debe ignorarse.
static int ve_visible(Interprete *it, const PdfObj *o, int prof, int *visitas,
                      const PdfObj **en_curso) {
    if (!o || prof > 256 || *visitas >= 4096) return -1;
    o = resuelve(it, o);
    if (!o) return -1;
    (*visitas)++;
    PdfTipo t = pdf_tipo(o);
    if (t == PDF_DICT) return !ocg_oculto(it, o);
    if (t != PDF_ARRAY) return -1;
    for (int j = 0; j < prof; j++)
        if (en_curso[j] == o) return -1;
    en_curso[prof] = o;
    int n = pdf_array_len(o);
    if (n < 1) return -1;
    const char *op = nombre_de(resuelve(it, pdf_array_get(o, 0)));
    if (!op) return -1;
    if (strcmp(op, "And") == 0) {
        int visto = 0, res = 1;
        for (int i = 1; i < n; i++) {
            int v = ve_visible(it, pdf_array_get(o, i), prof + 1, visitas, en_curso);
            if (v < 0) continue;
            visto = 1;
            if (!v) { res = 0; break; }
        }
        return visto ? res : -1;
    }
    if (strcmp(op, "Or") == 0) {
        int visto = 0, res = 0;
        for (int i = 1; i < n; i++) {
            int v = ve_visible(it, pdf_array_get(o, i), prof + 1, visitas, en_curso);
            if (v < 0) continue;
            visto = 1;
            if (v) { res = 1; break; }
        }
        return visto ? res : -1;
    }
    if (strcmp(op, "Not") == 0) {
        if (n < 2) return -1;
        int v = ve_visible(it, pdf_array_get(o, 1), prof + 1, visitas, en_curso);
        return v < 0 ? -1 : !v;
    }
    return -1;
}

// Propiedades de marcado: un OCG o un OCMD (/VE o /OCGs + /P).
static int props_oculto(Interprete *it, const PdfObj *o) {
    if (!o) return 0;
    const PdfObj *ve = dget(it, o, "VE");
    if (ve && pdf_tipo(ve) == PDF_ARRAY) {
        int visitas = 0;
        const PdfObj *en_curso[257];
        return ve_visible(it, ve, 0, &visitas, en_curso) == 0;
    }
    const PdfObj *ocgs = dget(it, o, "OCGs");
    if (ocgs) {
        const char *pol = nombre_de(dget(it, o, "P"));
        int n_on = 0, n_off = 0;
        if (pdf_tipo(ocgs) == PDF_ARRAY) {
            int n = pdf_array_len(ocgs);
            for (int i = 0; i < n; i++) {
                const PdfObj *ocg = resuelve(it, pdf_array_get(ocgs, i));
                if (!ocg || pdf_tipo(ocg) != PDF_DICT) continue;
                if (ocg_oculto(it, ocg)) n_off++;
                else n_on++;
            }
            return ocmd_politica_oculto(pol, n_on, n_off);
        }
        if (pdf_tipo(ocgs) == PDF_DICT) {
            if (ocg_oculto(it, ocgs)) n_off = 1;
            else n_on = 1;
            return ocmd_politica_oculto(pol, n_on, n_off);
        }
        return 0;
    }
    return ocg_oculto(it, o);
}

// Valor de una clave en un diccionario del flujo de contenido. Las claves no
// están terminadas en cero: se comparan con su longitud.
static const Valor *dict_valor(const Valor *d, const char *clave) {
    if (!d || d->tipo != V_DICT) return NULL;
    size_t n = strlen(clave);
    for (int i = 0; i < d->u.dicc.n; i++) {
        const EntradaDict *en = &d->u.dicc.e[i];
        if (en->clave && en->clave_n == n && memcmp(en->clave, clave, n) == 0)
            return en->valor;
    }
    return NULL;
}

// OCMD escrito en línea en el flujo (<< /OCGs ... /P ... >> BDC).
static int dict_oculto(Interprete *it, const Valor *d) {
    const Valor *ocgs = dict_valor(d, "OCGs");
    if (!ocgs) return 0;
    const Valor *pv = dict_valor(d, "P");
    const char *pol = (pv && pv->tipo == V_NOMBRE) ? (const char *)pv->u.texto.p : NULL;
    if (ocgs->tipo == V_NOMBRE) {
        const PdfObj *o = recurso(it, "Properties", (const char *)ocgs->u.texto.p);
        if (!o) return 0;
        return pol ? ocmd_politica_oculto(pol, !ocg_oculto(it, o), ocg_oculto(it, o))
                   : props_oculto(it, o);
    }
    if (ocgs->tipo == V_ARRAY) {
        int n = ocgs->u.lista.n;
        int n_on = 0, n_off = 0;
        for (int i = 0; i < n; i++) {
            const Valor *v = &ocgs->u.lista.v[i];
            const PdfObj *o = v->tipo == V_NOMBRE
                                  ? recurso(it, "Properties", (const char *)v->u.texto.p)
                                  : NULL;
            if (!o) continue;
            if (ocg_oculto(it, o)) n_off++;
            else n_on++;
        }
        return ocmd_politica_oculto(pol, n_on, n_off);
    }
    return 0;
}

static void oc_apila(Interprete *it, int oculto) {
    if (it->oc_n < 64) {
        it->oc_pila[it->oc_n++] = (uint8_t)(oculto ? 1 : 0);
        if (oculto) it->oc_oculto++;
    } else {
        it->oc_desborde++;
    }
}

static void oc_desapila(Interprete *it) {
    if (it->oc_desborde > 0) {
        it->oc_desborde--;
        return;
    }
    if (it->oc_n > 0) {
        int h = it->oc_pila[--it->oc_n];
        if (h && it->oc_oculto > 0) it->oc_oculto--;
    }
}

// Lee /OCProperties del catálogo: /D con /BaseState, /ON y /OFF.
static void carga_ocg(Interprete *it, PdfDoc *doc) {
    if (!doc) return;
    const PdfObj *d = dget(it, dget(it, pdf_catalogo(doc), "OCProperties"), "D");
    if (!d) return;
    const char *base = nombre_de(dget(it, d, "BaseState"));
    it->oc_base_off = base && strcmp(base, "OFF") == 0;
    const PdfObj *off = dget(it, d, "OFF");
    if (off && pdf_tipo(off) == PDF_ARRAY)
        for (int i = 0, n = pdf_array_len(off); i < n; i++)
            oc_lista_pon(&it->oc_ocultos, &it->n_oc_ocultos, &it->cap_oc_ocultos,
                         pdf_array_get(off, i));
    const PdfObj *on = dget(it, d, "ON");
    if (on && pdf_tipo(on) == PDF_ARRAY)
        for (int i = 0, n = pdf_array_len(on); i < n; i++)
            oc_lista_pon(&it->oc_visibles, &it->n_oc_visibles, &it->cap_oc_visibles,
                         pdf_array_get(on, i));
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
    m->ctm_patron = it->estado.ctm;
    m->cierra_q = cierra_q;
    m->cierra_grupo = cierra_grupo;
    m->n_estado_base = n_estado_base;
    m->n_pila_base = n_pila_base;
    m->profundo = profundo;
    m->datos_libres = datos_libres;
    m->prev_bt_necesita_ko = it->bt_necesita_ko ? 1 : 0;
    it->bt_necesita_ko = 0;
    if (recursos) {
        const PdfObj *csd = dget(it, recursos, "ColorSpace");
        if (csd && (dict_get(csd, "DefaultGray") || dict_get(csd, "DefaultRGB") ||
                    dict_get(csd, "DefaultCMYK")))
            m->tiene_default_cs = 1;
    }
    return 1;
}

static void cierra_marco(Interprete *it) {
    Marco *m = &it->marcos[it->n_marcos - 1];
    int cierra_q = m->cierra_q;
    int cierra_grupo = m->cierra_grupo;
    int base = m->n_estado_base;
    int pila = m->n_pila_base;
    uint8_t memo_activo = m->memo_activo;
    uint32_t memo_slot = m->memo_slot;
    uint8_t prev_bt_ko = m->prev_bt_necesita_ko;
    if (m->datos_libres) free((void *)m->lex.datos);
    it->n_marcos--;
    it->bt_necesita_ko = prev_bt_ko;
    if (memo_activo && it->form_memo && memo_slot < it->form_memo_cap) {
        FormMemo *fm = &it->form_memo[memo_slot];
        if (it->error == A_OK && !it->cerrando) {
            fm->paint_seq = it->paint_seq;
            fm->completo = 1;
        }
    }
    if (cierra_q) {
        if (it->bt_grupo_ko && it->bt_grupo_ko_estado > base) cierra_bt_ko(it);
        estado_restaurar_hasta(it, base);
        if (it->n_pila > pila) it->n_pila = pila;
        // Restaura el clip que había al entrar (lo mismo que hace Q).
        it->n_recortes = it->estado.n_recortes;
        it->clip_base = it->estado.clip_base;
        it->clip_id = it->estado.clip_id;
        it->caja_clip = it->estado.caja_clip;
        arena_rebobina(&it->arena_clip, it->estado.marca_clip);
    }
    if (cierra_grupo && it->disp->grupo_fin) it->disp->grupo_fin(it->ctx);
}

// ------------------------------------------------------------------ XObjects

// Comprueba de forma conservadora si un Form XObject sin /Group es totalmente
// autocontenido (no lee /Resources, fuente, texto, color, grosor, remate,
// unión, inglete, guiones, opacidad ni /BM del llamador), de modo que pueda
// cachearse como textura aislada sin afectar a sellos dependientes del estado.
static int form_autocontenido(const uint8_t *datos, size_t n) {
    enum {
        F_CR = 1 << 0,
        F_CT = 1 << 1,
        F_W = 1 << 2,
        F_J = 1 << 3,
        F_LJ = 1 << 4,
        F_ML = 1 << 5,
        F_D = 1 << 6,
        F_STROKE = F_CT | F_W | F_J | F_LJ | F_ML | F_D
    };
    uint8_t pila[16];
    int sp = 0;
    uint8_t flags = 0;
    uint8_t cs_dev = 0;
    uint8_t pila_cs[16];
    int ultimo_es_cs_dev = 0;
    int hay_pintado = 0;
    size_t i = 0;
    while (i < n) {
        while (i < n && ES_ESPACIO[datos[i]]) i++;
        if (i >= n) break;
        unsigned char c = datos[i];
        if (c == '%') {
            while (i < n && datos[i] != '\n' && datos[i] != '\r') i++;
            continue;
        }
        if (c == '(') {
            int niv = 1;
            i++;
            while (i < n && niv > 0) {
                if (datos[i] == '\\') {
                    i += 2;
                    continue;
                }
                if (datos[i] == '(') niv++;
                else if (datos[i] == ')') niv--;
                i++;
            }
            if (niv != 0) return 0;
            continue;
        }
        if (c == '<') {
            if (i + 1 < n && datos[i + 1] == '<') {
                int niv = 1;
                i += 2;
                while (i + 1 < n && niv > 0) {
                    if (datos[i] == '<' && datos[i + 1] == '<') {
                        niv++;
                        i += 2;
                    } else if (datos[i] == '>' && datos[i + 1] == '>') {
                        niv--;
                        i += 2;
                    } else {
                        i++;
                    }
                }
                if (niv != 0) return 0;
                continue;
            }
            i++;
            while (i < n && datos[i] != '>') i++;
            if (i >= n) return 0;
            i++;
            continue;
        }
        if (c == '/') {
            size_t ini_n = ++i;
            while (i < n && !ES_SEP[datos[i]]) i++;
            size_t ln = i - ini_n;
            const uint8_t *nm = datos + ini_n;
            ultimo_es_cs_dev = (ln == 10 && memcmp(nm, "DeviceGray", 10) == 0) ||
                               (ln == 9 && memcmp(nm, "DeviceRGB", 9) == 0) ||
                               (ln == 10 && memcmp(nm, "DeviceCMYK", 10) == 0);
            continue;
        }
        if (c == '[' || c == ']') {
            ultimo_es_cs_dev = 0;
            i++;
            continue;
        }
        if (es_delimitador(c)) return 0;
        if ((c >= '0' && c <= '9') || c == '+' || c == '-' || c == '.') {
            ultimo_es_cs_dev = 0;
            while (i < n && !ES_SEP[datos[i]]) i++;
            continue;
        }
        size_t ini = i;
        while (i < n && !ES_SEP[datos[i]]) i++;
        size_t len = i - ini;
        const uint8_t *op = datos + ini;
        if (len == 1) {
            switch (op[0]) {
            case 'q':
                if (sp >= 16) return 0;
                pila[sp] = flags;
                pila_cs[sp] = cs_dev;
                sp++;
                ultimo_es_cs_dev = 0;
                break;
            case 'Q':
                if (sp <= 0) return 0;
                sp--;
                flags = pila[sp];
                cs_dev = pila_cs[sp];
                ultimo_es_cs_dev = 0;
                break;
            case 'g':
            case 'k': flags |= F_CR; break;
            case 'G':
            case 'K': flags |= F_CT; break;
            case 'w': flags |= F_W; break;
            case 'J': flags |= F_J; break;
            case 'j': flags |= F_LJ; break;
            case 'M': flags |= F_ML; break;
            case 'd': flags |= F_D; break;
            case 'f':
            case 'F':
                if (!(flags & F_CR)) return 0;
                hay_pintado = 1;
                break;
            case 'S':
            case 's':
                if ((flags & F_STROKE) != F_STROKE) return 0;
                hay_pintado = 1;
                break;
            case 'B':
            case 'b':
                if (!(flags & F_CR) || (flags & F_STROKE) != F_STROKE) return 0;
                hay_pintado = 1;
                break;
            case 'm': case 'l': case 'c': case 'v': case 'y': case 'h':
            case 'n': case 'W': case 'i':
                break;
            default:
                return 0;
            }
        } else if (len == 2) {
            if (op[0] == 'r' && op[1] == 'g') flags |= F_CR;
            else if (op[0] == 'R' && op[1] == 'G') flags |= F_CT;
            else if (op[0] == 'f' && op[1] == '*') {
                if (!(flags & F_CR)) return 0;
                hay_pintado = 1;
            } else if ((op[0] == 'B' || op[0] == 'b') && op[1] == '*') {
                if (!(flags & F_CR) || (flags & F_STROKE) != F_STROKE) return 0;
                hay_pintado = 1;
            } else if (op[0] == 'c' && op[1] == 's') {
                if (!ultimo_es_cs_dev) return 0;
                cs_dev = 1;
                ultimo_es_cs_dev = 0;
            } else if (op[0] == 's' && op[1] == 'c') {
                if (!cs_dev) return 0;
                flags |= F_CR;
                ultimo_es_cs_dev = 0;
            } else if ((op[0] == 'r' && op[1] == 'e') ||
                       (op[0] == 'c' && op[1] == 'm') ||
                       (op[0] == 'W' && op[1] == '*') ||
                       (op[0] == 'r' && op[1] == 'i') ||
                       (op[0] == 'B' && op[1] == 'X') ||
                       (op[0] == 'E' && op[1] == 'X')) {
                ultimo_es_cs_dev = 0;
                continue;
            } else {
                return 0;
            }
        } else if (len == 3 && op[0] == 's' && op[1] == 'c' && op[2] == 'n') {
            if (!cs_dev) return 0;
            flags |= F_CR;
            ultimo_es_cs_dev = 0;
        } else if ((len == 4 && (memcmp(op, "true", 4) == 0 || memcmp(op, "null", 4) == 0)) ||
                   (len == 5 && memcmp(op, "false", 5) == 0)) {
            ultimo_es_cs_dev = 0;
            continue;
        } else {
            return 0;
        }
    }
    return hay_pintado;
}

// Cierra el estado que dejó abierto un Form cuya ejecución se salta (grupo ya
// compuesto por la caché del dispositivo).
static void form_saltado(Interprete *it, const uint8_t *datos, int datos_libres,
                         int n_estado_base, int n_pila_base) {
    if (datos_libres) free((void *)datos);
    estado_restaurar_hasta(it, n_estado_base);
    if (it->n_pila > n_pila_base) it->n_pila = n_pila_base;
    it->n_recortes = it->estado.n_recortes;
    it->clip_base = it->estado.clip_base;
    it->clip_id = it->estado.clip_id;
    it->caja_clip = it->estado.caja_clip;
    arena_rebobina(&it->arena_clip, it->estado.marca_clip);
    if (it->disp->grupo_fin) it->disp->grupo_fin(it->ctx);
}

static int form_sin_gs_rec(Interprete *it, const PdfObj *xo, int depth,
                           const PdfObj **visitados, int *n_visitados) {
    if (!xo || depth > 24) return 0;
    xo = resuelve(it, xo);
    if (!xo || pdf_tipo(xo) != PDF_STREAM) return 0;
    for (int i = 0; i < *n_visitados; i++)
        if (visitados[i] == xo) return 1;
    if (*n_visitados >= 128) return 0;
    visitados[(*n_visitados)++] = xo;
    const PdfObj *rec = dget(it, xo, "Resources");
    if (rec && dget(it, rec, "ExtGState")) return 0;
    const uint8_t *datos = NULL;
    size_t n = 0;
    int libre = 0;
    if (!cache_busca(&it->cache, xo, &datos, &n)) {
        uint8_t *d = pdf_stream(xo, &n);
        if (!d) return 0;
        datos = d;
        libre = !cache_guarda(&it->cache, xo, d, n);
    }
    int tiene_gs = flujo_tiene_op(datos, n, 0, n, "gs", NULL, NULL, NULL);
    if (libre) free((void *)datos);
    if (tiene_gs) return 0;
    if (rec) {
        const PdfObj *xod = dget(it, rec, "XObject");
        if (xod && pdf_tipo(xod) == PDF_DICT) {
            const char *k = NULL;
            const PdfObj *v = NULL;
            for (int i = 0; pdf_dict_en(xod, i, &k, &v); i++) {
                const PdfObj *sub_xo = resuelve(it, v);
                const char *sub_t = nombre_de(dget(it, sub_xo, "Subtype"));
                if (sub_t && strcmp(sub_t, "Form") == 0) {
                    if (!form_sin_gs_rec(it, sub_xo, depth + 1, visitados, n_visitados))
                        return 0;
                }
            }
        }
    }
    return 1;
}

static int form_sin_gs_recursivo(Interprete *it, const PdfObj *xo, int depth) {
    const PdfObj *visitados[128];
    int n_visitados = 0;
    return form_sin_gs_rec(it, xo, depth, visitados, &n_visitados);
}

static int recorte_rect_contiene(const RutaContenido *cr, Rect caja) {
    if (!cr || !cr->seg || (cr->n != 4 && cr->n != 5)) return 0;
    if (cr->seg[0].tipo != SEG_MOVER || cr->seg[1].tipo != SEG_LINEA ||
        cr->seg[2].tipo != SEG_LINEA || cr->seg[3].tipo != SEG_LINEA ||
        (cr->n == 5 && cr->seg[4].tipo != SEG_CERRAR))
        return 0;
    Punto p[4];
    for (int i = 0; i < 4; i++) {
        p[i] = cr->seg[i].p0;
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
    return minx <= caja.x0 + 1e-4 && maxx >= caja.x1 - 1e-4 &&
           miny <= caja.y0 + 1e-4 && maxy >= caja.y1 - 1e-4;
}

static inline double escala_disp_de(const Interprete *it);

static uint64_t hash_mix64(uint64_t h, uint64_t v) {
    h ^= v;
    h *= 11400714819323198485ull;
    h ^= h >> 30;
    return h;
}

static uint64_t hash_estado_form(const Estado *e) {
    uint64_t h = 14695981039346656037ull;
    uint32_t bits = 0;
    memcpy(&bits, &e->relleno.r, 4); h = hash_mix64(h, bits);
    memcpy(&bits, &e->relleno.g, 4); h = hash_mix64(h, bits);
    memcpy(&bits, &e->relleno.b, 4); h = hash_mix64(h, bits);
    memcpy(&bits, &e->trazo.r, 4); h = hash_mix64(h, bits);
    memcpy(&bits, &e->trazo.g, 4); h = hash_mix64(h, bits);
    memcpy(&bits, &e->trazo.b, 4); h = hash_mix64(h, bits);
    uint64_t db = 0;
    memcpy(&db, &e->opacidad_r, 8); h = hash_mix64(h, db);
    memcpy(&db, &e->opacidad_t, 8); h = hash_mix64(h, db);
    memcpy(&db, &e->grosor, 8); h = hash_mix64(h, db);
    h = hash_mix64(h, (uint64_t)(uintptr_t)e->smask);
    h = hash_mix64(h, (uint64_t)(uintptr_t)e->fusion);
    h = hash_mix64(h, (uint64_t)(uintptr_t)e->fuente_obj);
    h = hash_mix64(h, (uint64_t)e->hay_patron_r | ((uint64_t)e->hay_patron_t << 1));
    h = hash_mix64(h, (uint64_t)(uintptr_t)e->patron_r);
    h = hash_mix64(h, (uint64_t)(uintptr_t)e->patron_t);
    return h;
}

static size_t memo_form_buscar(const Interprete *it, const PdfObj *xo,
                               const PdfObj *rec, Matriz ctm, Rect caja_clip,
                               uint64_t clip_id, uint64_t hash_est, int *encontrado) {
    *encontrado = 0;
    if (!it->form_memo || it->form_memo_cap == 0) return 0;
    uint64_t h = hash_mix64(14695981039346656037ull, (uint64_t)(uintptr_t)xo);
    h = hash_mix64(h, (uint64_t)(uintptr_t)rec);
    uint64_t db = 0;
    memcpy(&db, &ctm.a, 8); h = hash_mix64(h, db);
    memcpy(&db, &ctm.b, 8); h = hash_mix64(h, db);
    memcpy(&db, &ctm.c, 8); h = hash_mix64(h, db);
    memcpy(&db, &ctm.d, 8); h = hash_mix64(h, db);
    memcpy(&db, &ctm.e, 8); h = hash_mix64(h, db);
    memcpy(&db, &ctm.f, 8); h = hash_mix64(h, db);
    h = hash_mix64(h, clip_id);
    h = hash_mix64(h, hash_est);
    size_t mask = it->form_memo_cap - 1u;
    size_t idx = (size_t)h & mask;
    for (size_t step = 0; step < 8u; step++) {
        size_t s = (idx + step) & mask;
        const FormMemo *fm = &it->form_memo[s];
        if (!fm->valido) return s;
        if (fm->xo == xo && fm->rec == rec && fm->clip_id == clip_id &&
            fm->hash_estado == hash_est &&
            fm->ctm.a == ctm.a && fm->ctm.b == ctm.b && fm->ctm.c == ctm.c &&
            fm->ctm.d == ctm.d && fm->ctm.e == ctm.e && fm->ctm.f == ctm.f &&
            fm->caja_clip.x0 == caja_clip.x0 && fm->caja_clip.y0 == caja_clip.y0 &&
            fm->caja_clip.x1 == caja_clip.x1 && fm->caja_clip.y1 == caja_clip.y1) {
            *encontrado = 1;
            return s;
        }
    }
    return idx;
}

static void hacer_xobject(Interprete *it, const char *nombre) {
    if (it->disp->saltando && it->disp->saltando(it->ctx)) return;
    if (it->oc_oculto > 0) return;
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
    // ISO 32000-1 §8.11.3.3: contenido opcional /OC en el propio XObject.
    const PdfObj *oc = dget(it, xo, "OC");
    if (oc && props_oculto(it, oc)) return;
    const char *sub = nombre_de(dget(it, xo, "Subtype"));
    if (sub && !strcmp(sub, "Image")) {
        if (it->disp->imagen) {
            ImagenPintada im;
            memset(&im, 0, sizeof im);
            im.objeto = xo;
            im.con_mascara = bool_de(dget(it, xo, "ImageMask"), 0) ? 1 : 0;
            const PdfObj *im_smask = dget(it, xo, "SMask");
            int tiene_im_smask = im_smask && (pdf_tipo(im_smask) == PDF_STREAM ||
                                              pdf_tipo(im_smask) == PDF_DICT);
            const PdfObj *sm_orig = it->estado.smask;
            int sml_orig = it->estado.smask_lum;
            if (tiene_im_smask) {
                it->estado.smask = NULL;
                it->estado.smask_lum = 0;
            }
            // Non-mask images with ca < 1.0 apply opacity via the object group
            // so the device does not double-apply im.opacidad inside it.
            double alfa_im = (!im.con_mascara && it->estado.opacidad_r < 1.0)
                                 ? it->estado.opacidad_r
                                 : 1.0;
            int grupo = abre_grupo_objeto(it, alfa_im);
            if (tiene_im_smask) {
                it->estado.smask = sm_orig;
                it->estado.smask_lum = sml_orig;
            }
            im.matriz = it->estado.ctm;
            im.color = it->estado.relleno;
            im.opacidad = (!im.con_mascara && grupo) ? 1.0 : it->estado.opacidad_r;
            if (im.con_mascara && it->estado.hay_patron_r && it->estado.patron_r) {
                im.hay_patron = 1;
                im.patron = patron_relleno_actual(it);
            }
            default_cs_activos(it, im.default_cs);
            Clip clip = clip_actual(it);
            it->paint_seq++;
            it->disp->imagen(it->ctx, &im, &clip);
            if (grupo) it->disp->grupo_fin(it->ctx);
        }
        return;
    }
    if (!sub || strcmp(sub, "Form") != 0) return;  // los PostScript no se dibujan
    int prof = it->marcos[it->n_marcos - 1].profundo + 1;
    if (prof > it->profundidad_maxima) {
        it->error = A_ERR_LIMITE;
        return;
    }
    it->form_llamadas++;
    if (prof >= 2) it->form_prof_llamadas++;
    if (prof >= 14) it->form_prof_alta_llamadas++;
    const PdfObj *rec_propio_pre = dget(it, xo, "Resources");
    const PdfObj *rec_memo =
        rec_propio_pre ? rec_propio_pre : it->marcos[it->n_marcos - 1].recursos;
    Matriz ctm_memo = matriz_mul(matriz_de(dget(it, xo, "Matrix")), it->estado.ctm);
    uint64_t clip_id_memo = it->clip_id;
    Rect caja_clip_memo = it->caja_clip;
    uint64_t hash_est_memo = hash_estado_form(&it->estado);
    const PdfObj *grp_memo = dget(it, xo, "Group");
    const char *bm_memo =
        (grp_memo && pdf_tipo(grp_memo) == PDF_DICT) ? nombre_de(dget(it, grp_memo, "BM")) : NULL;
    int estado_opaco_normal =
        it->estado.opacidad_r >= 1.0 && it->estado.opacidad_t >= 1.0 && !it->estado.smask &&
        (!it->estado.fusion || strcmp(it->estado.fusion, "Normal") == 0) &&
        (!bm_memo || strcmp(bm_memo, "Normal") == 0 || strcmp(bm_memo, "Compatible") == 0);
    int usar_memo = (prof >= 2 || it->form_llamadas >= 16u);
    int opaco_normal_memo = estado_opaco_normal && usar_memo &&
                            form_sin_gs_recursivo(it, xo, 0);
    int usar_cuant = (prof >= 14 && it->form_prof_alta_llamadas >= 4096u &&
                      opaco_normal_memo &&
                      fabs(ctm_memo.a - 1.0) < 1e-6 && fabs(ctm_memo.b) < 1e-6 &&
                      fabs(ctm_memo.c) < 1e-6 && fabs(ctm_memo.d - 1.0) < 1e-6 &&
                      isfinite(ctm_memo.e) && isfinite(ctm_memo.f) &&
                      fabs(ctm_memo.e) < 1e9 && fabs(ctm_memo.f) < 1e9);
    Matriz ctm_key = ctm_memo;
    if (usar_cuant) {
        ctm_key.e = (double)llround(ctm_memo.e * 2.0) * 0.5;
        ctm_key.f = (double)llround(ctm_memo.f * 2.0) * 0.5;
    }
    uint8_t memo_activo = 0;
    uint32_t memo_slot = 0;
    if (usar_memo) {
        if (!it->form_memo) {
            it->form_memo = (FormMemo *)calloc(4096u, sizeof(FormMemo));
            if (it->form_memo) it->form_memo_cap = 4096u;
        }
        if (it->form_memo) {
            int hit = 0;
            size_t slot = memo_form_buscar(it, xo, rec_memo, ctm_key, caja_clip_memo,
                                           clip_id_memo, hash_est_memo, &hit);
            if (hit) {
                FormMemo *fm = &it->form_memo[slot];
                if (fm->completo && fm->opaco_normal &&
                    (usar_cuant || fm->paint_seq == it->paint_seq)) {
                    return;
                }
                // ponytail: acota repeticiones consecutivas idénticas en DAGs profundos
                // de Forms con /BM o /ca < 1 (p. ej. forms_fusion 10^15); si otro
                // pintado cambia el fondo (paint_seq distinto) se reinicia el contador.
                if (fm->completo && !fm->opaco_normal && prof >= 2) {
                    uint16_t max_rep = (prof >= 8) ? 1u : (prof >= 4 ? 8u : 64u);
                    if (fm->paint_seq == it->paint_seq) {
                        if (fm->repeticiones >= max_rep) return;
                        fm->repeticiones++;
                    } else {
                        fm->repeticiones = 1u;
                    }
                    fm->completo = 0;
                    fm->paint_seq = it->paint_seq;
                    memo_activo = 1;
                    memo_slot = (uint32_t)slot;
                }
            } else {
                FormMemo *fm = &it->form_memo[slot];
                fm->xo = xo;
                fm->rec = rec_memo;
                fm->ctm = ctm_key;
                fm->caja_clip = caja_clip_memo;
                fm->clip_id = clip_id_memo;
                fm->hash_estado = hash_est_memo;
                fm->paint_seq = it->paint_seq;
                fm->valido = 1;
                fm->completo = 0;
                fm->opaco_normal = (uint8_t)opaco_normal_memo;
                fm->cuantizado = (uint8_t)usar_cuant;
                fm->repeticiones = 1u;
                memo_activo = 1;
                memo_slot = (uint32_t)slot;
            }
        }
    }
    size_t n = 0;
    const uint8_t *datos = NULL;
    int datos_libres = 0;
    int cache_probada = 0;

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
    int hay_clip_ext = 0;
    size_t ext_base = 0, ext_n = 0;
    Rect ext_caja = rect_vacio();
    if (hay_caja) {
        Rect caja_pag = rect_transforma(e->ctm, caja);
        Rect inter = rect_interseca(it->caja_clip, caja_pag);
        if (rect_vacio_p(inter) || inter.x1 <= inter.x0 || inter.y1 <= inter.y0) {
            if (datos_libres) free((void *)datos);
            estado_restaurar_hasta(it, n_estado_base);
            it->n_pila = n_pila_base;
            it->n_recortes = it->estado.n_recortes;
            it->clip_base = it->estado.clip_base;
            it->clip_id = it->estado.clip_id;
            it->caja_clip = it->estado.caja_clip;
            arena_rebobina(&it->arena_clip, it->estado.marca_clip);
            if (memo_activo && it->form_memo) {
                it->form_memo[memo_slot].paint_seq = it->paint_seq;
                it->form_memo[memo_slot].completo = 1;
            }
            return;
        }
        double aw = caja_pag.x1 - caja_pag.x0, ah = caja_pag.y1 - caja_pag.y0;
        if (aw > 0 && ah > 0) {
            double iw = inter.x1 - inter.x0, ih = inter.y1 - inter.y0;
            if (iw < aw * 0.90 || ih < ah * 0.90) form_recortado = 1;
        }
        // Si es un Form aislado sin máscara ni recorte externo, se aísla
        // también su pila de recortes contra su propio /BBox para poder
        // cachear y reutilizar la textura completa aunque una copia se salga
        // del borde del padre.
        const PdfObj *grp_pre = dget(it, xo, "Group");
        const char *st_pre = (grp_pre && pdf_tipo(grp_pre) == PDF_DICT)
                                 ? nombre_de(dget(it, grp_pre, "S"))
                                 : NULL;
        int es_form_aislado = grp_pre && pdf_tipo(grp_pre) == PDF_DICT &&
                              (!st_pre || !strcmp(st_pre, "Transparency")) &&
                              bool_de(dget(it, grp_pre, "I"), 0);
        int tiene_clip_externo = 0;
        for (size_t ci = it->clip_base; ci < it->n_recortes; ci++) {
            if (it->recortes_form && it->recortes_form[ci]) continue;
            if (recorte_rect_contiene(it->recortes[ci].ruta, caja_pag)) continue;
            tiene_clip_externo = 1;
            break;
        }
        int de_form_bbox = 0;
        if (es_form_aislado && it->disp->grupo_inicio) {
            double lw = caja.x1 - caja.x0, lh = caja.y1 - caja.y0;
            double esc_d = escala_disp_de(it);
            double px_w = lw * hypot(e->ctm.a, e->ctm.b) * esc_d;
            double px_h = lh * hypot(e->ctm.c, e->ctm.d) * esc_d;
            int eje_alin = fabs(e->ctm.b) < 1e-6 && fabs(e->ctm.c) < 1e-6;
            int aislar_clip = 0;
            if (!tiene_clip_externo) {
                aislar_clip = 1;
            } else if (isfinite(px_w) && isfinite(px_h) && px_w * px_h <= 4194304.0) {
                ext_base = it->clip_base;
                ext_n = it->n_recortes - it->clip_base;
                ext_caja = it->caja_clip;
                hay_clip_ext = 1;
                aislar_clip = 1;
            } else {
                form_recortado = 1;
            }
            if (aislar_clip) {
                it->caja_clip = caja_pag;
                it->clip_base = it->n_recortes;
                form_recortado = 0;
                if (eje_alin || (px_w <= 1024.0 && px_h <= 1024.0))
                    de_form_bbox = 1;
            }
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
        uint64_t prev_clip_id = it->clip_id;
        clip_apunta_ext(it, &ru, REGLA_NO_CERO, de_form_bbox);
        uint64_t bh = hash_mix64(prev_clip_id, 0x9e3779b97f4a7c15ull);
        for (int bi = 0; bi < 4; bi++) {
            uint64_t bx = 0, by = 0;
            memcpy(&bx, &segs[bi].p0.x, 8);
            memcpy(&by, &segs[bi].p0.y, 8);
            bh = hash_mix64(bh, bx);
            bh = hash_mix64(bh, by);
        }
        it->clip_id = bh;
        if (it->disp->recortar) it->disp->recortar(it->ctx, &ru, REGLA_NO_CERO);
    }

    const PdfObj *rec_propio = dget(it, xo, "Resources");
    const PdfObj *rec = rec_propio ? rec_propio : it->marcos[it->n_marcos - 1].recursos;

    // ¿Merece la pena ofrecerlo a la caché del dispositivo? Se decide sin
    // descomprimir si el flujo es pequeño; para los grandes sin /Group se
    // comprueba una sola vez que sea autocontenido (no herede estado ni /Resources).
    int grupo = 0;
    const PdfObj *g = dget(it, xo, "Group");
    int8_t autocontenido = -1;
    int grande = 0;
    if (!g && hay_caja) {
        if (cache_busca_ext(&it->cache, xo, &datos, &n, &autocontenido)) {
            grande = n >= 256;
        } else {
            size_t raw_n = 0;
            (void)pdf_stream_crudo(xo, &raw_n);
            grande = raw_n >= 128;
        }
        cache_probada = 1;
    }

    if (g && pdf_tipo(g) == PDF_DICT && it->disp->grupo_inicio) {
        const char *st = nombre_de(dget(it, g, "S"));
        if (!st || !strcmp(st, "Transparency")) {
            Grupo gr;
            memset(&gr, 0, sizeof gr);
            Clip clip_ext;
            if (hay_clip_ext) {
                clip_ext.recortes = it->recortes ? it->recortes + ext_base : NULL;
                clip_ext.n = ext_n;
                clip_ext.caja = ext_caja;
                gr.clip_externo = &clip_ext;
            }
            const char *bm = nombre_de(dget(it, g, "BM"));
            gr.fusion = (it->estado.fusion && it->estado.fusion[0])
                            ? it->estado.fusion
                            : (bm ? bm : "Normal");
            gr.alfa = it->estado.opacidad_r;
            gr.mascara = it->estado.smask;
            gr.mascara_luminancia = it->estado.smask_lum;
            if (it->estado.smask) {
                gr.smask_ctm = it->estado.smask_ctm;
                gr.hay_smask_ctm = 1;
            }
            gr.aislado = bool_de(dget(it, g, "I"), 0);
            gr.knockout = bool_de(dget(it, g, "K"), 0);
            gr.caja = hay_caja ? rect_transforma(e->ctm, caja) : it->caja_clip;
            gr.objeto = xo;
            gr.recursos_form = rec;
            gr.bbox_local = caja;
            gr.hay_bbox_local = hay_caja;
            gr.ctm_local = e->ctm;
            gr.recortado = form_recortado;
            gr.hay_estado_heredado = 1;
            gr.relleno_heredado = it->estado.relleno;
            gr.trazo_heredado = it->estado.trazo;
            gr.grosor_heredado = it->estado.grosor;
            gr.extremo_heredado = it->estado.extremo;
            gr.union_heredado = it->estado.union_;
            gr.inglete_heredado = it->estado.inglete;
            gr.opacidad_t_heredada = it->estado.opacidad_t;
            it->disp->grupo_inicio(it->ctx, &gr);
            grupo = 1;
            // ISO 32000 11.6.4.4 / 11.6.5.3: en un grupo de transparencia,
            // /ca, /CA, /BM y /SMask se aplican al componer el grupo entero.
            it->estado.opacidad_r = 1.0;
            it->estado.opacidad_t = 1.0;
            it->estado.fusion = "Normal";
            it->estado.smask = NULL;
            it->estado.smask_lum = 0;
            it->estado.ultimo_eg = NULL;
            if (it->disp->saltando && it->disp->saltando(it->ctx)) {
                form_saltado(it, NULL, 0, n_estado_base, n_pila_base);
                return;
            }
        }
    } else if (!g && hay_caja && !form_recortado && !it->estado.smask &&
               it->estado.opacidad_r >= 0.999 &&
               it->estado.opacidad_t >= 0.999 &&
               (!it->estado.fusion || strcmp(it->estado.fusion, "Normal") == 0) &&
               it->disp->grupo_inicio && it->disp->grupo_fin) {
        int ofrecer_cache = 0;
        if (grande && it->n_marcos == 1 &&
            (!rec_propio || !dget(it, rec_propio, "ExtGState"))) {
            // Form puro (sin /Group) con estado neutro: solo se ofrece a la caché
            // si su contenido es autocontenido (nunca si hereda fuente/color/BM/etc.).
            if (!datos) {
                uint8_t *d = pdf_stream(xo, &n);
                if (d) {
                    datos = d;
                    autocontenido = (int8_t)form_autocontenido(datos, n);
                    datos_libres = !cache_guarda_ext(&it->cache, xo, d, n, autocontenido);
                }
            } else if (autocontenido < 0) {
                autocontenido = (int8_t)form_autocontenido(datos, n);
                cache_fija_autocontenido(&it->cache, xo, autocontenido);
            }
            if (datos && n >= 256 && autocontenido == 1) ofrecer_cache = 1;
        } else if (prof >= 2 && !it->estado.hay_patron_r && !it->estado.hay_patron_t &&
                   form_sin_gs_recursivo(it, xo, 0)) {
            ofrecer_cache = 2;
        }
        if (ofrecer_cache) {
            Rect caja_pag = rect_transforma(e->ctm, caja);
            double esc_d = escala_disp_de(it);
            double px_w = (caja_pag.x1 - caja_pag.x0) * esc_d;
            double px_h = (caja_pag.y1 - caja_pag.y0) * esc_d;
            double px_area = px_w * px_h;
            int tam_ok = (ofrecer_cache == 1)
                             ? (px_area > 0.0 && px_area <= 4194304.0)
                             : (px_w >= 1.0 && px_h >= 1.0 && px_area <= 4194304.0);
            if (tam_ok) {
                Grupo gr;
                memset(&gr, 0, sizeof gr);
                gr.aislado = 1;
                gr.objeto = xo;
                gr.recursos_form = rec;
                gr.bbox_local = caja;
                gr.hay_bbox_local = 1;
                gr.ctm_local = e->ctm;
                gr.caja = caja_pag;
                gr.fusion = "Normal";
                gr.alfa = 1.0;
                if (ofrecer_cache == 2) {
                    gr.hay_estado_heredado = 1;
                    gr.relleno_heredado = it->estado.relleno;
                    gr.trazo_heredado = it->estado.trazo;
                    gr.grosor_heredado = it->estado.grosor;
                    gr.extremo_heredado = it->estado.extremo;
                    gr.union_heredado = it->estado.union_;
                    gr.inglete_heredado = it->estado.inglete;
                    gr.opacidad_t_heredada = it->estado.opacidad_t;
                }
                it->disp->grupo_inicio(it->ctx, &gr);
                grupo = 1;
                it->estado.opacidad_r = 1.0;
                it->estado.opacidad_t = 1.0;
                it->estado.fusion = "Normal";
                it->estado.ultimo_eg = NULL;
                if (it->disp->saltando && it->disp->saltando(it->ctx)) {
                    form_saltado(it, datos, datos_libres, n_estado_base, n_pila_base);
                    return;
                }
            }
        }
    }

    // Descompresión perezosa: solo ahora, cuando el Form se va a ejecutar de
    // verdad (ni el dispositivo lo está saltando por su caché ni el clip lo
    // dejó vacío), se decodifica el flujo.
    if (!datos) {
        if (!cache_probada) (void)cache_busca(&it->cache, xo, &datos, &n);
        if (!datos) {
            uint8_t *d = pdf_stream(xo, &n);
            if (d) {
                datos = d;
                // Si la caché lo admite, es dueña del flujo y el marco no lo
                // libera; si no, lo libera cierra_marco al salir del Form.
                datos_libres = !cache_guarda(&it->cache, xo, d, n);
            }
        }
    }
    if (!datos) {
        if (grupo) {
            form_saltado(it, NULL, 0, n_estado_base, n_pila_base);
            return;
        }
        estado_restaurar_hasta(it, n_estado_base);
        it->n_pila = n_pila_base;
        it->n_recortes = it->estado.n_recortes;
        it->clip_base = it->estado.clip_base;
        it->clip_id = it->estado.clip_id;
        it->caja_clip = it->estado.caja_clip;
        arena_rebobina(&it->arena_clip, it->estado.marca_clip);
        return;
    }

    if (!empuja_marco(it, datos, n, rec, 1, grupo, n_estado_base, n_pila_base, prof,
                      datos_libres)) {
        if (datos_libres) free((void *)datos);
    } else if (memo_activo) {
        it->marcos[it->n_marcos - 1].memo_activo = 1;
        it->marcos[it->n_marcos - 1].memo_slot = memo_slot;
    }
}

// ------------------------------------------------------------------ imágenes inline

typedef struct {
    char clave[20];
    int es_num;
    int es_bool;
    int boolean;
    double num;
    char nombre[32];
    char filtros[4][32];
    int n_filtros;
    double nums[8];
    int n_nums;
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

static void parse_dp_inline(Lexico *l, int en_array, ImagenPintada *im, int *early_change) {
    int nivel_arr = en_array ? 1 : 0;
    int leido_dic = 0;
    Token t;
    if (en_array) {
        while (nivel_arr > 0 && lexico_siguiente(l, &t) == 1) {
            if (t.tipo == T_ARRAY_INI) {
                nivel_arr++;
            } else if (t.tipo == T_ARRAY_FIN) {
                nivel_arr--;
            } else if (t.tipo == T_DICT_INI && !leido_dic && nivel_arr == 1) {
                parse_dp_inline(l, 0, im, early_change);
                leido_dic = 1;
            } else if (t.tipo == T_DICT_INI || t.tipo == T_ARRAY_INI) {
                consume_valor(l, &t);
            }
        }
        return;
    }
    im->hay_dp = 1;
    while (lexico_siguiente(l, &t) == 1) {
        if (t.tipo == T_DICT_FIN) break;
        if (t.tipo != T_NOMBRE) {
            if (t.tipo == T_ARRAY_INI || t.tipo == T_DICT_INI) consume_valor(l, &t);
            continue;
        }
        char dk[24];
        size_t dkn = t.n < 23 ? t.n : 23;
        memcpy(dk, t.texto, dkn);
        dk[dkn] = 0;
        if (lexico_siguiente(l, &t) != 1) break;
        if (t.tipo == T_DICT_FIN) break;
        if (t.tipo == T_ARRAY_INI || t.tipo == T_DICT_INI) {
            consume_valor(l, &t);
            continue;
        }
        if (!strcmp(dk, "K") && t.tipo == T_NUM)
            im->ccitt_k = entero_acotado(t.num, -1, 4096);
        else if (!strcmp(dk, "Columns") && t.tipo == T_NUM) {
            im->ccitt_cols = entero_acotado(t.num, 0, INT32_MAX);
            im->dp_cols = im->ccitt_cols;
        } else if (!strcmp(dk, "Rows") && t.tipo == T_NUM)
            im->ccitt_rows = entero_acotado(t.num, 0, INT32_MAX);
        else if (!strcmp(dk, "EncodedByteAlign") && t.tipo == T_BOOL)
            im->ccitt_align = t.boolean != 0;
        else if (!strcmp(dk, "BlackIs1") && t.tipo == T_BOOL)
            im->ccitt_black1 = t.boolean != 0;
        else if (!strcmp(dk, "EndOfLine") && t.tipo == T_BOOL)
            im->ccitt_eol = t.boolean != 0;
        else if (!strcmp(dk, "EndOfBlock") && t.tipo == T_BOOL)
            im->ccitt_eob = t.boolean != 0;
        else if (!strcmp(dk, "Predictor") && t.tipo == T_NUM)
            im->predictor = entero_acotado(t.num, 1, 15);
        else if (!strcmp(dk, "Colors") && t.tipo == T_NUM)
            im->dp_colors = entero_acotado(t.num, 0, 16);
        else if (!strcmp(dk, "BitsPerComponent") && t.tipo == T_NUM)
            im->dp_bpc = entero_acotado(t.num, 0, 16);
        else if (!strcmp(dk, "EarlyChange") && t.tipo == T_NUM && early_change)
            *early_change = (t.num != 0.0);
        else if (!strcmp(dk, "ColorTransform") && t.tipo == T_NUM) {
            int ct = entero_acotado(t.num, -1, 2);
            if (ct == 0) im->dct_color_transform = 1;
            else if (ct == 1) im->dct_color_transform = 2;
        }
    }
}

static int es_fin_ei(const uint8_t *datos, size_t n, size_t i, size_t base, int exigir_sep) {
    if (i + 1 >= n || datos[i] != 'E' || datos[i + 1] != 'I') return 0;
    if (exigir_sep && i > base && !es_espacio(datos[i - 1])) return 0;
    if (i + 2 < n && !es_espacio(datos[i + 2]) && !es_delimitador(datos[i + 2])) return 0;
    return 1;
}

static size_t fin_filtro_inline(const uint8_t *datos, size_t n, size_t ini,
                                const char *f0, int n_filtros, int ancho, int alto,
                                const ImagenPintada *dp_info, int early_change) {
    if (!f0 || n_filtros <= 0) return ini;
    if (n_filtros == 1 && (!strcmp(f0, "RL") || !strcmp(f0, "RunLengthDecode"))) {
        size_t p = ini;
        int eod = 0;
        while (p < n) {
            unsigned char b = datos[p];
            if (b < 128u) {
                size_t adv = 2u + (size_t)b;
                if (adv > n - p) return ini;
                p += adv;
            } else if (b > 128u) {
                if (2u > n - p) return ini;
                p += 2u;
            } else {
                p += 1u;
                eod = 1;
                break;
            }
        }
        return eod ? p : ini;
    }
    if (!strcmp(f0, "AHx") || !strcmp(f0, "ASCIIHexDecode")) {
        for (size_t p = ini; p < n; p++)
            if (datos[p] == '>') return p + 1;
        return ini;
    }
    if (!strcmp(f0, "A85") || !strcmp(f0, "ASCII85Decode")) {
        for (size_t p = ini; p + 1 < n; p++)
            if (datos[p] == '~' && datos[p + 1] == '>') return p + 2;
        return ini;
    }
    if (n_filtros == 1 && (!strcmp(f0, "DCT") || !strcmp(f0, "DCTDecode"))) {
        if (ini + 2 <= n && datos[ini] == 0xFF && datos[ini + 1] == 0xD8) {
            size_t p = ini + 2;
            int en_scan = 0;
            while (p + 1 < n) {
                if (datos[p] != 0xFF) { p++; continue; }
                while (p < n && datos[p] == 0xFF) p++;
                if (p >= n) break;
                unsigned char m = datos[p++];
                if (m == 0x00 || (m >= 0xD0 && m <= 0xD7)) continue;
                if (m == 0xD9) return p;
                if (m == 0xDA) { en_scan = 1; }
                if (!en_scan && m != 0xD8 && m != 0x01) {
                    if (p + 2 > n) break;
                    size_t seg = ((size_t)datos[p] << 8) | (size_t)datos[p + 1];
                    if (seg < 2 || p + seg > n) break;
                    p += seg;
                } else if (m == 0xDA) {
                    if (p + 2 > n) break;
                    size_t seg = ((size_t)datos[p] << 8) | (size_t)datos[p + 1];
                    if (seg < 2 || p + seg > n) break;
                    p += seg;
                    while (p + 1 < n) {
                        if (datos[p] != 0xFF) { p++; continue; }
                        size_t q = p;
                        while (q < n && datos[q] == 0xFF) q++;
                        if (q >= n) return ini;
                        unsigned char m2 = datos[q];
                        if (m2 == 0x00 || (m2 >= 0xD0 && m2 <= 0xD7)) {
                            p = q + 1;
                            continue;
                        }
                        if (m2 == 0xD9) return q + 1;
                        p = q + 1;
                        if (m2 == 0xDA) {
                            if (p + 2 > n) return ini;
                            size_t s2 = ((size_t)datos[p] << 8) | (size_t)datos[p + 1];
                            if (s2 < 2 || p + s2 > n) return ini;
                            p += s2;
                        }
                    }
                    return ini;
                }
            }
        }
        return ini;
    }
    if (n_filtros == 1 && (!strcmp(f0, "Fl") || !strcmp(f0, "FlateDecode"))) {
        size_t cons = 0;
        if (inflar_consumido(datos + ini, n - ini, NULL, 0, 0, &cons) >= 0 &&
            cons > 0 && cons <= n - ini)
            return ini + cons;
        cons = 0;
        if (inflar_consumido(datos + ini, n - ini, NULL, 0, 1, &cons) >= 0 &&
            cons > 0 && cons <= n - ini)
            return ini + cons;
        return ini;
    }
    if (n_filtros == 1 && (!strcmp(f0, "CCF") || !strcmp(f0, "CCITTFaxDecode"))) {
        int cols = (dp_info && dp_info->ccitt_cols > 0) ? dp_info->ccitt_cols
                                                        : (ancho > 0 ? ancho : 1728);
        int rows = (dp_info && dp_info->ccitt_rows > 0) ? dp_info->ccitt_rows
                                                        : (alto > 0 ? alto : 0);
        int k = dp_info ? dp_info->ccitt_k : 0;
        int negro1 = dp_info ? dp_info->ccitt_black1 : 0;
        int eol = dp_info ? dp_info->ccitt_eol : 0;
        int alinear = dp_info ? dp_info->ccitt_align : 0;
        int eob = dp_info ? dp_info->ccitt_eob : 1;
        uint8_t *out = NULL;
        size_t out_n = 0, cons = 0;
        int ok = pdf_decodificar_ccitt_con_fin(datos + ini, n - ini, k, cols, rows,
                                               negro1, eol, alinear, eob,
                                               &out, &out_n, &cons);
        free(out);
        if (ok == 1 && cons > 0 && cons <= n - ini) return ini + cons;
        return ini;
    }
    if (n_filtros == 1 && (!strcmp(f0, "LZW") || !strcmp(f0, "LZWDecode"))) {
        // Recorrido O(n) de códigos LZW MSB-first hasta EOD (257).
        size_t bit_pos = 0;
        size_t total_bits = (n - ini) * 8u;
        int code_bits = 9;
        int table_size = 258;
        int ec = early_change ? 1 : 0;
        int first = 1;
        while (bit_pos + (size_t)code_bits <= total_bits) {
            uint32_t code = 0;
            for (int b = 0; b < code_bits; b++) {
                size_t bp = bit_pos + (size_t)b;
                code = (code << 1) | ((datos[ini + (bp >> 3)] >> (7u - (bp & 7u))) & 1u);
            }
            bit_pos += (size_t)code_bits;
            if (code == 256u) {
                code_bits = 9;
                table_size = 258;
                first = 1;
            } else if (code == 257u) {
                size_t cons = (bit_pos + 7u) / 8u;
                return (cons > 0 && cons <= n - ini) ? ini + cons : ini;
            } else {
                if (!first && table_size < 4096) table_size++;
                first = 0;
                if (table_size + ec >= 2048) code_bits = 12;
                else if (table_size + ec >= 1024) code_bits = 11;
                else if (table_size + ec >= 512) code_bits = 10;
            }
        }
        return ini;
    }
    return ini;
}

static int imagen_inline(Interprete *it, Lexico *l) {
    EntradaInline ent[24];
    int n = 0;
    ImagenPintada dp_info;
    memset(&dp_info, 0, sizeof dp_info);
    dp_info.ccitt_cols = 1728;
    dp_info.ccitt_eob = 1;
    dp_info.predictor = 1;
    int early_change = 1;
    int es_indexada = 0, hival = 0, base_comp = 3;
    const uint8_t *paleta = NULL;
    size_t n_paleta = 0;
    Token t;
    for (;;) {
        if (lexico_siguiente(l, &t) != 1) return 0;
        if (t.tipo == T_OPERADOR && t.clave == CLAVE2('I', 'D')) break;
        if (t.tipo == T_NOMBRE) {
            char clave[20];
            size_t cn = t.n < 19 ? t.n : 19;
            memcpy(clave, t.texto, cn);
            clave[cn] = 0;
            if (lexico_siguiente(l, &t) != 1) return 0;
            if (t.tipo == T_OPERADOR && t.clave == CLAVE2('I', 'D')) break;
            if (n < 24) {
                memset(&ent[n], 0, sizeof ent[n]);
                memcpy(ent[n].clave, clave, cn + 1);
            }
            if (t.tipo == T_ARRAY_INI &&
                (!strcmp(clave, "CS") || !strcmp(clave, "ColorSpace"))) {
                int nivel = 1, pos_arr = 0, es_idx = 0;
                while (nivel > 0 && lexico_siguiente(l, &t) == 1) {
                    if (t.tipo == T_ARRAY_INI) nivel++;
                    else if (t.tipo == T_ARRAY_FIN) nivel--;
                    else if (nivel == 1) {
                        if (pos_arr == 0 && t.tipo == T_NOMBRE) {
                            char fn[16];
                            size_t fl = t.n < 15 ? t.n : 15;
                            memcpy(fn, t.texto, fl);
                            fn[fl] = 0;
                            if (!strcmp(fn, "I") || !strcmp(fn, "Indexed")) es_idx = 1;
                        } else if (es_idx && pos_arr == 1 && t.tipo == T_NOMBRE) {
                            char bn[16];
                            size_t bl = t.n < 15 ? t.n : 15;
                            memcpy(bn, t.texto, bl);
                            bn[bl] = 0;
                            if (!strcmp(bn, "G") || !strcmp(bn, "DeviceGray")) base_comp = 1;
                            else if (!strcmp(bn, "CMYK") || !strcmp(bn, "DeviceCMYK")) base_comp = 4;
                            else if (!strcmp(bn, "RGB") || !strcmp(bn, "DeviceRGB")) base_comp = 3;
                            else {
                                const PdfObj *bobj = recurso(it, "ColorSpace", bn);
                                if (bobj) {
                                    Espacio besp;
                                    analiza_espacio_obj(it, bobj, &besp, 0);
                                    if (besp.componentes >= 1 && besp.componentes <= 4)
                                        base_comp = besp.componentes;
                                }
                            }
                        } else if (es_idx && pos_arr == 2 && t.tipo == T_NUM) {
                            hival = entero_acotado(t.num, 0, 255);
                        } else if (es_idx && pos_arr == 3 && t.tipo == T_CADENA) {
                            paleta = t.texto;
                            n_paleta = t.n;
                            es_indexada = 1;
                        }
                        pos_arr++;
                    }
                }
                continue;
            }
            if (t.tipo == T_ARRAY_INI &&
                (!strcmp(clave, "F") || !strcmp(clave, "Filter"))) {
                int nivel = 1;
                while (nivel > 0 && lexico_siguiente(l, &t) == 1) {
                    if (t.tipo == T_ARRAY_INI) nivel++;
                    else if (t.tipo == T_ARRAY_FIN) nivel--;
                    else if (nivel == 1 && t.tipo == T_NOMBRE && n < 24 &&
                             ent[n].n_filtros < 4) {
                        size_t nn = t.n < 31 ? t.n : 31;
                        memcpy(ent[n].filtros[ent[n].n_filtros], t.texto, nn);
                        ent[n].filtros[ent[n].n_filtros][nn] = 0;
                        ent[n].n_filtros++;
                    }
                }
                if (n < 24) n++;
                continue;
            }
            if (t.tipo == T_ARRAY_INI &&
                (!strcmp(clave, "D") || !strcmp(clave, "Decode"))) {
                int nivel = 1;
                while (nivel > 0 && lexico_siguiente(l, &t) == 1) {
                    if (t.tipo == T_ARRAY_INI) nivel++;
                    else if (t.tipo == T_ARRAY_FIN) nivel--;
                    else if (nivel == 1 && t.tipo == T_NUM && n < 24 &&
                             ent[n].n_nums < 8) {
                        ent[n].nums[ent[n].n_nums++] = t.num;
                    }
                }
                if (n < 24) n++;
                continue;
            }
            if ((t.tipo == T_DICT_INI || t.tipo == T_ARRAY_INI) &&
                (!strcmp(clave, "DP") || !strcmp(clave, "DecodeParms"))) {
                parse_dp_inline(l, t.tipo == T_ARRAY_INI, &dp_info, &early_change);
                continue;
            }
            if (t.tipo == T_ARRAY_INI || t.tipo == T_DICT_INI) consume_valor(l, &t);
            if (n < 24) {
                if (t.tipo == T_NUM) {
                    ent[n].es_num = 1;
                    ent[n].num = t.num;
                } else if (t.tipo == T_BOOL) {
                    ent[n].es_bool = 1;
                    ent[n].boolean = t.boolean != 0;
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

    double ancho = 0, alto = 0, bpc = 8;
    int hay_bpc = 0;
    const char *cs = "G";
    const char *filtro = NULL;
    const char *filtros[4] = {0};
    int n_filtros = 0;
    int con_mascara = 0;
    int hay_decode = 0, n_decode = 0;
    double decode[8] = {0};
    for (int i = 0; i < n; i++) {
        const char *k = ent[i].clave;
        if ((!strcmp(k, "W") || !strcmp(k, "Width")) && ent[i].es_num) ancho = ent[i].num;
        else if ((!strcmp(k, "H") || !strcmp(k, "Height")) && ent[i].es_num) alto = ent[i].num;
        else if ((!strcmp(k, "BPC") || !strcmp(k, "BitsPerComponent")) && ent[i].es_num) {
            bpc = ent[i].num;
            hay_bpc = 1;
        } else if ((!strcmp(k, "CS") || !strcmp(k, "ColorSpace")) && ent[i].nombre[0])
            cs = ent[i].nombre;
        else if (!strcmp(k, "F") || !strcmp(k, "Filter")) {
            if (ent[i].n_filtros > 0) {
                n_filtros = ent[i].n_filtros;
                for (int fi = 0; fi < n_filtros; fi++) filtros[fi] = ent[i].filtros[fi];
                filtro = filtros[0];
            } else if (ent[i].nombre[0]) {
                filtro = ent[i].nombre;
                filtros[0] = ent[i].nombre;
                n_filtros = 1;
            }
        } else if (!strcmp(k, "IM") || !strcmp(k, "ImageMask")) {
            if (ent[i].es_bool) con_mascara = ent[i].boolean != 0;
            else if (ent[i].es_num) con_mascara = ent[i].num != 0;
        } else if ((!strcmp(k, "D") || !strcmp(k, "Decode")) && ent[i].n_nums >= 2) {
            hay_decode = 1;
            n_decode = ent[i].n_nums;
            memcpy(decode, ent[i].nums, (size_t)n_decode * sizeof(double));
        }
    }
    const PdfObj *cs_obj_res = NULL;
    int comp = 1;
    if (!con_mascara && !es_indexada) {
        if (!strcmp(cs, "RGB") || !strcmp(cs, "DeviceRGB")) comp = 3;
        else if (!strcmp(cs, "CMYK") || !strcmp(cs, "DeviceCMYK")) comp = 4;
        else if (strcmp(cs, "G") && strcmp(cs, "DeviceGray")) {
            Espacio esp_cs;
            const PdfObj *cs_obj = recurso(it, "ColorSpace", cs);
            if (cs_obj) {
                cs_obj_res = cs_obj;
                analiza_espacio_obj(it, cs_obj, &esp_cs, 0);
                if (esp_cs.componentes >= 1 && esp_cs.componentes <= 32)
                    comp = esp_cs.componentes;
            } else if (resuelve_default_cs(it, cs, &esp_cs, 0)) {
                if (esp_cs.componentes >= 1 && esp_cs.componentes <= 32)
                    comp = esp_cs.componentes;
            }
        }
    }
    int ancho_i = (isfinite(ancho) && ancho > 0) ? entero_acotado(ancho, 1, INT32_MAX) : 0;
    int alto_i = (isfinite(alto) && alto > 0) ? entero_acotado(alto, 1, INT32_MAX) : 0;
    int bpc_i = con_mascara ? 1 : 8;
    if (!con_mascara && hay_bpc &&
        (bpc == 1 || bpc == 2 || bpc == 4 || bpc == 8 || bpc == 16))
        bpc_i = (int)bpc;

    // Para imágenes inline sin comprimir se conoce el tamaño exacto de muestras:
    // permite aceptar EI sin blanco previo (p. ej. issue9655_reduced) y evita
    // falsos EI o recorte de bytes 0x00 finales (issue4436r, issue918).
    int tiene_esperado = 0;
    size_t esperado = 0;
    if (n_filtros == 0 && ancho_i > 0 && alto_i > 0) {
        uint64_t fila_bytes =
            ((uint64_t)ancho_i * (uint64_t)comp * (uint64_t)bpc_i + 7u) / 8u;
        if (fila_bytes > 0 && (uint64_t)alto_i <= (uint64_t)SIZE_MAX / fila_bytes) {
            uint64_t tot = fila_bytes * (uint64_t)alto_i;
            if (tot <= l->n - ini) {
                esperado = (size_t)tot;
                tiene_esperado = 1;
            }
        }
    }

    size_t fin = l->n;
    if (tiene_esperado) {
        size_t base = ini + esperado;
        size_t p = base;
        while (p < l->n && es_espacio(l->datos[p])) p++;
        if (es_fin_ei(l->datos, l->n, p, base, 0)) {
            fin = p;
        } else {
            for (size_t i = base; i + 1 < l->n; i++) {
                if (es_fin_ei(l->datos, l->n, i, base, 1)) {
                    fin = i;
                    break;
                }
            }
        }
    } else {
        size_t base = (n_filtros > 0)
                          ? fin_filtro_inline(l->datos, l->n, ini, filtros[0], n_filtros,
                                              ancho_i, alto_i, &dp_info, early_change)
                          : ini;
        if (base > ini) {
            size_t p = base;
            while (p < l->n && es_espacio(l->datos[p])) p++;
            if (es_fin_ei(l->datos, l->n, p, base, 0)) {
                fin = p;
            } else {
                for (size_t i = base; i + 1 < l->n; i++) {
                    if (es_fin_ei(l->datos, l->n, i, base, 1)) {
                        fin = i;
                        break;
                    }
                }
            }
        }
        if (fin == l->n) {
            for (size_t i = ini + 1; i + 1 < l->n; i++) {
                if (es_fin_ei(l->datos, l->n, i, ini, 1)) {
                    fin = i;
                    break;
                }
            }
        }
        if (fin == l->n) {
            for (size_t i = ini; i + 1 < l->n; i++) {
                if (es_fin_ei(l->datos, l->n, i, ini, 0)) {
                    fin = i;
                    break;
                }
            }
        }
    }
    size_t pos_fin = fin < l->n ? fin + 2 : l->n;
    // Quita solo el separador blanco (nunca bytes NUL 0x00, que son datos válidos)
    // y nunca por debajo del tamaño esperado sin comprimir.
    size_t min_fin = tiene_esperado ? ini + esperado : ini;
    if (fin > min_fin) {
        unsigned char ult = l->datos[fin - 1];
        if (ult == '\n') {
            fin--;
            if (fin > min_fin && l->datos[fin - 1] == '\r') fin--;
        } else if (ult == '\r' || ult == ' ' || ult == '\t' || ult == '\f') {
            fin--;
        }
    }
    l->pos = pos_fin;

    if (it->oc_oculto == 0 && it->disp->imagen) {
        double alfa_im = (!con_mascara && it->estado.opacidad_r < 1.0)
                             ? it->estado.opacidad_r
                             : 1.0;
        int grupo = abre_grupo_objeto(it, alfa_im);
        ImagenPintada im;
        memset(&im, 0, sizeof im);
        im.datos = l->datos + ini;
        im.n_datos = fin - ini;
        im.ancho = ancho_i;
        im.alto = alto_i;
        im.bpc = bpc_i;
        im.componentes = comp;
        im.filtro = filtro;
        im.n_filtros = n_filtros;
        for (int fi = 0; fi < n_filtros; fi++) im.filtros[fi] = filtros[fi];
        im.con_mascara = con_mascara;
        im.hay_decode = hay_decode;
        im.n_decode = n_decode;
        if (hay_decode) memcpy(im.decode, decode, (size_t)n_decode * sizeof(double));
        im.hay_dp = dp_info.hay_dp;
        im.ccitt_k = dp_info.ccitt_k;
        im.ccitt_cols = dp_info.ccitt_cols;
        im.ccitt_rows = dp_info.ccitt_rows;
        im.ccitt_align = dp_info.ccitt_align;
        im.ccitt_black1 = dp_info.ccitt_black1;
        im.ccitt_eol = dp_info.ccitt_eol;
        im.ccitt_eob = dp_info.ccitt_eob;
        im.predictor = dp_info.predictor;
        im.dp_colors = dp_info.dp_colors;
        im.dp_bpc = dp_info.dp_bpc;
        im.dp_cols = dp_info.dp_cols;
        im.dct_color_transform = dp_info.dct_color_transform;
        im.es_indexada = es_indexada;
        im.hival = hival;
        im.base_comp = base_comp;
        im.paleta = paleta;
        im.n_paleta = n_paleta;
        im.matriz = it->estado.ctm;
        im.color = it->estado.relleno;
        im.opacidad = (!con_mascara && grupo) ? 1.0 : it->estado.opacidad_r;
        if (im.con_mascara && it->estado.hay_patron_r && it->estado.patron_r) {
            im.hay_patron = 1;
            im.patron = patron_relleno_actual(it);
        }
        im.cs_obj = cs_obj_res;
        default_cs_activos(it, im.default_cs);
        Clip clip = clip_actual(it);
        it->paint_seq++;
        it->disp->imagen(it->ctx, &im, &clip);
        if (grupo) it->disp->grupo_fin(it->ctx);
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
    // Suelo: dentro de un Form XObject (cierra_q), hacer_xobject ya apiló el
    // estado del llamador en n_estado_base y aplicó /Matrix y /BBox en
    // it->estado; un Q desequilibrado dentro del Form no puede deshacer ese
    // marco (ISO 32000-1 §8.10.1). cierra_marco restaura n_estado_base al salir.
    int suelo = 0;
    if (it->n_marcos > 0) {
        const Marco *m = &it->marcos[it->n_marcos - 1];
        suelo = m->cierra_q ? m->n_estado_base + 1 : m->n_estado_base;
    }
    if (it->n_estado > suelo) {
        int destino = it->n_estado - 1;
        if (it->bt_grupo_ko && destino < it->bt_grupo_ko_estado) cierra_bt_ko(it);
        estado_restaurar_hasta(it, destino);
        it->n_recortes = it->estado.n_recortes;
        it->clip_base = it->estado.clip_base;
        it->clip_id = it->estado.clip_id;
        it->caja_clip = it->estado.caja_clip;
        arena_rebobina(&it->arena_clip, it->estado.marca_clip);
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
            e->ultimo_eg = NULL;
            it->n_pila--;
        }
        break;
    case CLAVE1('J'):
        if (it->n_pila >= 1) {
            e->extremo = entero_acotado(num_op(it, 1), 0, 2);
            e->ultimo_eg = NULL;
            it->n_pila--;
        }
        break;
    case CLAVE1('j'):
        if (it->n_pila >= 1) {
            e->union_ = entero_acotado(num_op(it, 1), 0, 2);
            e->ultimo_eg = NULL;
            it->n_pila--;
        }
        break;
    case CLAVE1('M'):
        if (it->n_pila >= 1) {
            e->inglete = num_op(it, 1);
            e->ultimo_eg = NULL;
            it->n_pila--;
        }
        break;
    case CLAVE1('d'):
        if (it->n_pila >= 2) {
            const Valor *arr = valor_op(it, 2);
            e->fase = num_op(it, 1);
            if (arr && arr->tipo == V_ARRAY) {
                int k = arr->u.lista.n;
                if (k > 16384) k = 16384;
                double g_tmp[64] = {0};
                double *g_buf = k > 64 ? (double *)malloc((size_t)k * sizeof(double)) : g_tmp;
                if (!g_buf) {
                    g_buf = g_tmp;
                    k = 64;
                }
                for (int i = 0; i < k; i++)
                    g_buf[i] = arr->u.lista.v[i].tipo == V_NUM ? arr->u.lista.v[i].u.num : 0;
                estado_fijar_guion(e, g_buf, k);
                if (g_buf != g_tmp) free(g_buf);
            } else {
                estado_fijar_guion(e, NULL, 0);
            }
            e->ultimo_eg = NULL;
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
            double v = num_op(it, 1);
            fija_color_dispositivo(it, 0, ESP_GRIS, &v, 1);
            it->n_pila--;
        }
        break;
    case CLAVE1('G'):
        if (it->n_pila >= 1) {
            double v = num_op(it, 1);
            fija_color_dispositivo(it, 1, ESP_GRIS, &v, 1);
            it->n_pila--;
        }
        break;
    case CLAVE2('r', 'g'):
        if (it->n_pila >= 3) {
            double v[3] = {num_op(it, 3), num_op(it, 2), num_op(it, 1)};
            fija_color_dispositivo(it, 0, ESP_RGB, v, 3);
            it->n_pila -= 3;
        }
        break;
    case CLAVE2('R', 'G'):
        if (it->n_pila >= 3) {
            double v[3] = {num_op(it, 3), num_op(it, 2), num_op(it, 1)};
            fija_color_dispositivo(it, 1, ESP_RGB, v, 3);
            it->n_pila -= 3;
        }
        break;
    case CLAVE1('k'):
        if (it->n_pila >= 4) {
            double v[4] = {num_op(it, 4), num_op(it, 3), num_op(it, 2), num_op(it, 1)};
            fija_color_dispositivo(it, 0, ESP_CMYK, v, 4);
            it->n_pila -= 4;
        }
        break;
    case CLAVE1('K'):
        if (it->n_pila >= 4) {
            double v[4] = {num_op(it, 4), num_op(it, 3), num_op(it, 2), num_op(it, 1)};
            fija_color_dispositivo(it, 1, ESP_CMYK, v, 4);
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
        texto_inicio(it);
        break;
    case CLAVE2('E', 'T'):
        texto_fin(it);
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
                        it->cache_tf_type0 = fuente_type0(it, e->fuente_obj);
                    } else {
                        it->cache_tf_rec = NULL;  // nombre largo: sin caché
                        it->cache_tf_ptr = NULL;
                    }
                }
            }
            e->tam_fuente = num_op(it, 1);
            e->ultimo_eg = NULL;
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
            if (v && v->tipo == V_NOMBRE && it->disp->sombreado && it->oc_oculto == 0) {
                const PdfObj *s = recurso(it, "Shading", (const char *)v->u.texto.p);
                if (s) {
                    int grupo = abre_grupo_objeto(it, e->opacidad_r);
                    Sombreado so;
                    so.objeto = s;
                    so.matriz = e->ctm;
                    Clip clip = clip_actual(it);
                    it->paint_seq++;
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
        oc_apila(it, 0);
        break;
    case CLAVE3('B', 'D', 'C'): {
        int oculto = 0;
        if (it->n_pila >= 2) {
            const Valor *tag = valor_op(it, 2);
            const Valor *props = valor_op(it, 1);
            if (tag && tag->tipo == V_NOMBRE && tag->u.texto.n == 2 &&
                memcmp(tag->u.texto.p, "OC", 2) == 0) {
                if (props && props->tipo == V_NOMBRE)
                    oculto = props_oculto(
                        it, recurso(it, "Properties", (const char *)props->u.texto.p));
                else if (props && props->tipo == V_DICT)
                    oculto = dict_oculto(it, props);
            }
            it->n_pila -= 2;
        } else {
            it->n_pila = 0;
        }
        oc_apila(it, oculto);
        break;
    }
    case CLAVE3('E', 'M', 'C'):
        oc_desapila(it);
        break;
    case CLAVE2('B', 'X'):
    case CLAVE2('E', 'X'):
        break;
    case CLAVE2('d', '0'):
        if (it->n_pila >= 2) {
            double wx = num_op(it, 2);
            if (isfinite(wx)) {
                it->t3_wx = wx;
                it->t3_hay_wx = 1;
            }
            it->n_pila -= 2;
        }
        break;
    case CLAVE2('d', '1'):
        it->t3_sin_color = 1;
        if (it->n_pila >= 6) {
            double wx = num_op(it, 6);
            if (isfinite(wx)) {
                it->t3_wx = wx;
                it->t3_hay_wx = 1;
            }
            it->n_pila -= 6;
        }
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
static inline int numero_rapido(const uint8_t *datos, size_t len, size_t *pp, double *out) {
    size_t pos = *pp;
    if (pos >= len) return 0;
    unsigned char ch = datos[pos];
    int neg = 0;
    if (ch == '-') {
        neg = 1;
        if (++pos >= len) return 0;
        ch = datos[pos];
    } else if (ch == '+') {
        if (++pos >= len) return 0;
        ch = datos[pos];
    }
    uint64_t mant = 0;
    int digitos = 0;
    // Fast path: 1..15 ASCII digits followed by separator or EOF.
    unsigned d = (unsigned)(ch - '0');
    if (d <= 9u) {
        mant = d;
        digitos = 1;
        pos++;
        size_t lim = pos + 14u;
        if (lim > len) lim = len;
        while (pos < lim) {
            d = (unsigned)(datos[pos] - '0');
            if (d > 9u) break;
            mant = mant * 10u + d;
            digitos++;
            pos++;
        }
        if (pos >= len || ES_SEP[datos[pos]]) {
            double v = (double)mant;
            *out = neg ? -v : v;
            *pp = pos;
            return 1;
        }
    }
    if (pos < len && datos[pos] == '.' && digitos < 15) {
        size_t q = pos + 1;
        uint64_t m = mant;
        int max_f = 18 - digitos;
        if (max_f > 9) max_f = 9;
        size_t lim = q + (size_t)max_f;
        if (lim > len) lim = len;
        while (q < lim) {
            d = (unsigned)(datos[q] - '0');
            if (d > 9u) break;
            m = m * 10u + d;
            q++;
        }
        int frac_f = (int)(q - (pos + 1));
        if ((digitos > 0 || frac_f > 0) &&
            (q >= len || ES_SEP[datos[q]])) {
            double v = (double)m / POT10[frac_f];
            *out = neg ? -v : v;
            *pp = q;
            return 1;
        }
    }
    return 0;
}

// ------------------------------------------------------------------ BT rápido
//
// Un bloque BT...ET de un rótulo subpíxel solo cambia el estado de texto (Tf,
// Td, Tm y el avance de Tj/TJ) y llama a mostrar() por cada cadena. Si TODAS
// las cadenas caen por debajo del umbral con que dispositivo.c descarta el
// texto subpíxel, se puede saltar el bloque entero sin decodificar cadenas:
// mostrar() no pintaría nada y el avance que deja es menor que un píxel.
// Cualquier cosa fuera de esa gramática mínima hace que bt_rapido devuelva 0:
// quien llama rehace el bloque con el intérprete general, sin cambios.

typedef struct {
    const unsigned char *tf_ptr;  // nombre internado de la fuente en la caché Tf
    size_t tf_len;
    const char *tf_nombre;        // su texto (cache_tf_nombre)
    const PdfObj *tf_obj;
    double ctm_esc;
    double escala_h;              // Tz/100: ensancha el texto
    int modo_render;
} EntornoBt;

// Escala del dispositivo (píxeles por unidad de página) o 1 si no la ofrece:
// el umbral de texto subpíxel de dispositivo.c está en píxeles.
static inline double escala_disp_de(const Interprete *it) {
    if (!it->disp || !it->disp->escala_dispositivo) return 1.0;
    double s = it->disp->escala_dispositivo(it->ctx);
    return (isfinite(s) && s > 0.0) ? s : 1.0;
}

// Escanea datos[ini..len), que empieza en "BT". Si el bloque es simple y todo su
// texto es subpíxel, deja en *fin_out el fin del bloque (tras ET), en *ops_out
// los tokens consumidos y en *tm_out/*tlm_out/*tam_out el estado de texto final
// (*tf_out: hubo Tf, así que la fuente es la de la caché). Devuelve 0 sin tocar
// nada si hay cualquier cosa inesperada.
static int bt_rapido(const uint8_t *datos, size_t len, size_t ini, const EntornoBt *en,
                     double tam_ini, size_t *fin_out, int64_t *ops_out, Matriz *tm_out,
                     Matriz *tlm_out, double *tam_out, int *tf_out) {
    size_t q = ini;
    if (q + 2 > len || datos[q] != 'B' || datos[q + 1] != 'T') return 0;
    q += 2;
    // BT fija las dos matrices de texto a la identidad.
    Matriz tm = matriz_identidad(), tlm = matriz_identidad();
    double tam = tam_ini;
    int tf_visto = 0;
    int64_t ops = 1;  // BT
    double nums[6];
    int nn = 0;
    // 0 nada, 1 cadena literal, 2 cadena hex, 3 array de TJ, 4 nombre.
    int pendiente = 0;
    int64_t ult_chars = 0, total_chars = 0;
    size_t nom_ini = 0, nom_fin = 0;
    for (;;) {
        while (q < len && ES_ESPACIO[datos[q]]) q++;
        if (q >= len) return 0;
        unsigned char c = datos[q];
        if (c == '%') {
            // Un comentario no ejecuta nada: se salta hasta el fin de línea.
            while (q < len && datos[q] != '\n' && datos[q] != '\r') q++;
            continue;
        }
        if (c == '(') {
            if (pendiente != 0) return 0;
            // Cadena literal simple: sin anidar, sin escapes y sin CR.
            size_t r = q + 1;
            while (r < len && datos[r] != ')' && datos[r] != '(' && datos[r] != '\\' &&
                   datos[r] != '\r')
                r++;
            if (r >= len || datos[r] != ')') return 0;
            ult_chars = (int64_t)(r - (q + 1));
            q = r + 1;
            pendiente = 1;
            ops++;
            continue;
        }
        if (c == '<') {
            if (pendiente != 0) return 0;
            if (q + 1 < len && datos[q + 1] == '<') return 0;  // diccionario
            size_t r = q + 1;
            int64_t hex_n = 0;
            while (r < len && datos[r] != '>') {
                if (!ES_ESPACIO[datos[r]]) {
                    if (hex_valor(datos[r]) < 0) return 0;
                    hex_n++;
                }
                r++;
            }
            if (r >= len) return 0;
            ult_chars = (hex_n + 1) / 2;
            q = r + 1;
            pendiente = 2;
            ops++;
            continue;
        }
        if (c == '[') {
            if (pendiente != 0) return 0;
            // Array con un único elemento de cadena: lo que mostrar_tj() dibuja.
            size_t r = q + 1;
            while (r < len && ES_ESPACIO[datos[r]]) r++;
            if (r < len && datos[r] == '(') {
                size_t s = r + 1;
                while (s < len && datos[s] != ')' && datos[s] != '(' && datos[s] != '\\' &&
                       datos[s] != '\r')
                    s++;
                if (s >= len || datos[s] != ')') return 0;
                ult_chars = (int64_t)(s - (r + 1));
                r = s + 1;
            } else if (r < len && datos[r] == '<' && r + 1 < len && datos[r + 1] != '<') {
                size_t s = r + 1;
                int64_t hex_n = 0;
                while (s < len && datos[s] != '>') {
                    if (!ES_ESPACIO[datos[s]]) {
                        if (hex_valor(datos[s]) < 0) return 0;
                        hex_n++;
                    }
                    s++;
                }
                if (s >= len) return 0;
                ult_chars = (hex_n + 1) / 2;
                r = s + 1;
            } else {
                return 0;
            }
            while (r < len && ES_ESPACIO[datos[r]]) r++;
            if (r >= len || datos[r] != ']') return 0;
            q = r + 1;
            pendiente = 3;
            ops += 3;  // '[', la cadena y ']'
            continue;
        }
        if (c == '/') {
            if (pendiente != 0) return 0;
            size_t r = q + 1;
            while (r < len && !ES_SEP[datos[r]]) r++;
            nom_ini = q + 1;
            nom_fin = r;
            q = r;
            pendiente = 4;
            ops++;
            continue;
        }
        if (inicio_numero(c)) {
            size_t off = q;
            double v;
            if (nn == 6 || !numero_rapido(datos, len, &off, &v)) return 0;
            nums[nn++] = v;
            q = off;
            ops++;
            continue;
        }
        // Operador: hasta el blanco o delimitador.
        size_t oi = q;
        while (q < len && !ES_SEP[datos[q]]) q++;
        size_t on = q - oi;
        if (on == 0) return 0;
        const uint8_t *op = datos + oi;
        if (on == 2 && op[0] == 'T' && op[1] == 'f') {
            // El nombre debe ser el de la caché para que el estado quede igual.
            if (pendiente != 4 || nn != 1 || !en->tf_ptr) return 0;
            if (!nombre_igual_pdf(datos + nom_ini, nom_fin - nom_ini, en->tf_nombre,
                                  en->tf_len))
                return 0;
            tf_visto = 1;
            tam = nums[0];
            nn = 0;
            pendiente = 0;
            ops++;
            continue;
        }
        if (on == 2 && op[0] == 'T' && op[1] == 'd') {
            if (nn != 2 || pendiente != 0) return 0;
            tlm = matriz_mul((Matriz){1, 0, 0, 1, nums[0], nums[1]}, tlm);
            tm = tlm;
            nn = 0;
            ops++;
            continue;
        }
        if (on == 2 && op[0] == 'T' && op[1] == 'm') {
            if (nn != 6 || pendiente != 0) return 0;
            tm = tlm = (Matriz){nums[0], nums[1], nums[2], nums[3], nums[4], nums[5]};
            nn = 0;
            ops++;
            continue;
        }
        if (on == 2 && op[0] == 'T' && (op[1] == 'j' || op[1] == 'J')) {
            if (nn != 0 || !tf_visto) return 0;
            if (op[1] == 'j') {
                if (pendiente != 1 && pendiente != 2) return 0;
            } else if (pendiente != 3) {
                return 0;
            }
            if (en->modo_render >= 4) return 0;
            double tm_esc = fmax(hypot(tm.a, tm.b), hypot(tm.c, tm.d));
            // Tamaño efectivo (sin signo: Tf admite tamaños negativos; Tz
            // ensancha) estrictamente por debajo del umbral con que
            // dispositivo.c descarta el texto (0.20 en espacio de dispositivo).
            double esc_h = fmax(fabs(en->escala_h), 1.0);
            double eff = fabs(tam) * tm_esc * en->ctm_esc * esc_h;
            if (!(eff < 0.19)) return 0;
            total_chars += ult_chars;
            if (total_chars > 32 || (double)total_chars * eff * eff >= 0.0005) return 0;
            ult_chars = 0;
            nn = 0;
            pendiente = 0;
            ops++;
            continue;
        }
        if (on == 2 && op[0] == 'E' && op[1] == 'T') {
            if (nn != 0 || pendiente != 0) return 0;
            ops++;
            *fin_out = q;
            *ops_out = ops;
            *tm_out = tm;
            *tlm_out = tlm;
            *tam_out = tam;
            *tf_out = tf_visto;
            return 1;
        }
        return 0;  // cualquier otro operador: al intérprete general
    }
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

// Salta blancos y comentarios desde p: Pluma.unir() puede meter "%...\n" entre
// dos tokens cualesquiera. Deja p en el primer byte que no es ninguno de los dos.
static const uint8_t *salta_blancos_y_comentarios(const uint8_t *p,
                                                const uint8_t *fin) {
    for (;;) {
        while (p < fin && ES_ESPACIO[*p]) p++;
        if (p < fin && *p == '%') {
            while (p < fin && *p != '\n' && *p != '\r') p++;
            continue;
        }
        return p;
    }
}

static void bucle_rapido(Interprete *it, int idx_marco) {
    Lexico *l = &it->marcos[idx_marco].lex;
    Estado *e = &it->estado;
    const uint8_t *datos = l->datos;
    const uint8_t *fin = datos + l->n;
    const uint8_t *p = datos + l->pos;
    double nums[6];
    int def_o_t3 = it->t3_sin_color || it->marcos[idx_marco].tiene_default_cs;
    // Escala de la CTM para decidir si un rótulo es subpíxel. Se calcula solo
    // cuando aparece un BT: cm no se ejecuta aquí, así que no cambia.
    double ctm_esc = -1;
    for (;;) {
        p = salta_blancos_y_comentarios(p, fin);
        if (p >= fin) {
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
            p = salta_blancos_y_comentarios(p, fin);
        }
        // Camino inline /Name num Tf: solo si la fuente ya está en la caché de
        // Tf (el mismo /F1 repetido millones de veces). Si algo no encaja no se
        // consume nada: bucle() lo procesa token a token y puebla la caché.
        if (nn == 0 && p < fin && *p == '/') {
            const uint8_t *stmt_ini = p;
            const uint8_t *nom = p + 1;
            const uint8_t *q = nom;
            while (q < fin && !ES_SEP[*q]) q++;
            size_t nlen = (size_t)(q - nom);
            const PdfObj *rec =
                it->n_marcos > 0 ? it->marcos[it->n_marcos - 1].recursos : NULL;
            // Camino inline /DeviceRGB cs|CS: el espacio de color más repetido
            // se fija sin pasar por la pila. Deja el mismo estado que op_cs()
            // tras analiza_espacio_valor() de /DeviceRGB: Espacio a cero con
            // ESP_RGB y 3 componentes.
            if (!def_o_t3 && nlen == 9 && !memchr(nom, '#', nlen) &&
                memcmp(nom, "DeviceRGB", 9) == 0) {
                const uint8_t *r = q;
                while (r < fin && ES_ESPACIO[*r]) r++;
                const uint8_t *op2 = r;
                while (r < fin && !ES_SEP[*r]) r++;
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
                    if (trazo) {
                        e->esp_trazo = esp;
                        e->trazo = (Color){0, 0, 0, 1};
                        e->hay_patron_t = 0;
                    } else {
                        e->esp_relleno = esp;
                        e->relleno = (Color){0, 0, 0, 1};
                        e->hay_patron_r = 0;
                    }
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
            while (q < fin && !ES_SEP[*q]) q++;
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
            e->ultimo_eg = NULL;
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
            while (q < fin && !ES_SEP[*q]) q++;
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
            l = &it->marcos[idx_marco].lex;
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
            while (q < fin && !ES_SEP[*q]) q++;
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
            l = &it->marcos[idx_marco].lex;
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
            while (q < fin && !ES_SEP[*q]) q++;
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
            l = &it->marcos[idx_marco].lex;
            it->operaciones += 4;
            p = q;
            if (it->error != A_OK) {
                l->pos = (size_t)(p - datos);
                return;
            }
            continue;
        }
        p = salta_blancos_y_comentarios(p, fin);
        if (p >= fin || es_delimitador(*p)) {
            vuelca_y_sale(it, l, nums, nn, p);
            return;
        }
        const uint8_t *op = p;
        while (p < fin && !ES_SEP[*p]) p++;
        size_t oplen = (size_t)(p - op);
        // Bloque BT...ET de texto subpíxel: se salta entero (ver bt_rapido).
        // Si no es simple o algún rótulo se vería, se rehace con bucle().
        if (nn == 0 && oplen == 2 && op[0] == 'B' && op[1] == 'T' &&
            e->modo_render < 4) {
            if (ctm_esc < 0)
                ctm_esc = fmax(hypot(e->ctm.a, e->ctm.b),
                               hypot(e->ctm.c, e->ctm.d)) *
                          escala_disp_de(it);
            EntornoBt en = {it->cache_tf_ptr, it->cache_tf_len, it->cache_tf_nombre,
                            it->cache_tf_obj, ctm_esc, e->escala_h, e->modo_render};
            size_t fin_bt = 0;
            int64_t delta = 0;
            Matriz tm_f = matriz_identidad(), tlm_f = matriz_identidad();
            double tam_f = 0;
            int tf_f = 0;
            if (bt_rapido(datos, l->n, (size_t)(op - datos), &en, e->tam_fuente, &fin_bt,
                          &delta, &tm_f, &tlm_f, &tam_f, &tf_f) &&
                !(it->limite_operaciones > 0 &&
                  (uint64_t)it->operaciones + (uint64_t)delta >
                      (uint64_t)it->limite_operaciones)) {
                e->tm = tm_f;
                e->tlm = tlm_f;
                e->tam_fuente = tam_f;
                if (tf_f) {
                    memcpy(e->fuente, it->cache_tf_nombre, it->cache_tf_len + 1);
                    e->fuente_obj = it->cache_tf_obj;
                    e->ultimo_eg = NULL;
                }
                it->operaciones += delta;
                p = datos + fin_bt;
                continue;
            }
            vuelca_y_sale(it, l, nums, nn, op);
            return;
        }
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
            case 'v':
                if (nn == 4)
                    camino_curva(it, 0, 0, nums[0], nums[1], nums[2], nums[3], 1);
                else
                    hecho = 0;
                break;
            case 'y':
                if (nn == 4)
                    camino_curva(it, nums[0], nums[1], 0, 0, nums[2], nums[3], 2);
                else
                    hecho = 0;
                break;
            case 'h':
                if (nn == 0) camino_cerrar(it);
                else hecho = 0;
                break;
            case 'w':
                if (nn == 1) {
                    e->grosor = nums[0];
                    e->ultimo_eg = NULL;
                } else {
                    hecho = 0;
                }
                break;
            case 'g':
                if (nn == 1 && !def_o_t3) {
                    e->relleno = color_gris(nums[0]);
                    e->hay_patron_r = 0;
                    if (e->esp_relleno.tipo != ESP_GRIS || e->esp_relleno.cs ||
                        e->esp_relleno.patron) {
                        memset(&e->esp_relleno, 0, sizeof e->esp_relleno);
                        e->esp_relleno.tipo = ESP_GRIS;
                        e->esp_relleno.componentes = 1;
                    }
                } else {
                    hecho = 0;
                }
                break;
            case 'G':
                if (nn == 1 && !def_o_t3) {
                    e->trazo = color_gris(nums[0]);
                    e->hay_patron_t = 0;
                    if (e->esp_trazo.tipo != ESP_GRIS || e->esp_trazo.cs ||
                        e->esp_trazo.patron) {
                        memset(&e->esp_trazo, 0, sizeof e->esp_trazo);
                        e->esp_trazo.tipo = ESP_GRIS;
                        e->esp_trazo.componentes = 1;
                    }
                } else {
                    hecho = 0;
                }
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
                if (nn == 3 && !def_o_t3) {
                    e->relleno = color_de_rgb(nums[0], nums[1], nums[2]);
                    e->hay_patron_r = 0;
                    if (e->esp_relleno.tipo != ESP_RGB || e->esp_relleno.cs ||
                        e->esp_relleno.patron) {
                        memset(&e->esp_relleno, 0, sizeof e->esp_relleno);
                        e->esp_relleno.tipo = ESP_RGB;
                        e->esp_relleno.componentes = 3;
                    }
                } else {
                    hecho = 0;
                }
            } else if (clave == CLAVE2('R', 'G')) {
                if (nn == 3 && !def_o_t3) {
                    e->trazo = color_de_rgb(nums[0], nums[1], nums[2]);
                    e->hay_patron_t = 0;
                    if (e->esp_trazo.tipo != ESP_RGB || e->esp_trazo.cs ||
                        e->esp_trazo.patron) {
                        memset(&e->esp_trazo, 0, sizeof e->esp_trazo);
                        e->esp_trazo.tipo = ESP_RGB;
                        e->esp_trazo.componentes = 3;
                    }
                } else {
                    hecho = 0;
                }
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
                if (nn == 0) {
                    texto_inicio(it);
                } else {
                    hecho = 0;
                }
            } else if (clave == CLAVE2('E', 'T')) {
                if (nn != 0) hecho = 0;
                else texto_fin(it);
            } else if (clave == CLAVE2('s', 'c')) {
                if (nn == 3 && !def_o_t3 && !e->esp_relleno.patron && !e->esp_relleno.cs &&
                    e->esp_relleno.tipo == ESP_RGB && e->esp_relleno.componentes == 3) {
                    e->relleno = color_de_rgb(nums[0], nums[1], nums[2]);
                    e->hay_patron_r = 0;
                } else {
                    hecho = 0;
                }
            } else if (clave == CLAVE2('S', 'C')) {
                if (nn == 3 && !def_o_t3 && !e->esp_trazo.patron && !e->esp_trazo.cs &&
                    e->esp_trazo.tipo == ESP_RGB && e->esp_trazo.componentes == 3) {
                    e->trazo = color_de_rgb(nums[0], nums[1], nums[2]);
                    e->hay_patron_t = 0;
                } else {
                    hecho = 0;
                }
            } else {
                hecho = 0;
            }
        } else if (oplen == 3) {
            uint32_t clave = CLAVE3(op[0], op[1], op[2]);
            if (clave == CLAVE3('s', 'c', 'n')) {
                if (nn == 3 && !def_o_t3 && !e->esp_relleno.patron && !e->esp_relleno.cs &&
                    e->esp_relleno.tipo == ESP_RGB && e->esp_relleno.componentes == 3) {
                    e->relleno = color_de_rgb(nums[0], nums[1], nums[2]);
                    e->hay_patron_r = 0;
                } else {
                    hecho = 0;
                }
            } else if (clave == CLAVE3('S', 'C', 'N')) {
                if (nn == 3 && !def_o_t3 && !e->esp_trazo.patron && !e->esp_trazo.cs &&
                    e->esp_trazo.tipo == ESP_RGB && e->esp_trazo.componentes == 3) {
                    e->trazo = color_de_rgb(nums[0], nums[1], nums[2]);
                    e->hay_patron_t = 0;
                } else {
                    hecho = 0;
                }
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

// Aplica un token ya leído. Lo comparten bucle() y bucle_hasta().
static void paso_token(Interprete *it, Marco *m, const Token *t) {
    switch (t->tipo) {
    case T_NUM:
        empuja_num(it, t->num);
        break;
    case T_BOOL:
        empuja_bool(it, t->boolean);
        break;
    case T_NULO:
        empuja_nulo(it);
        break;
    case T_NOMBRE:
        empuja_texto(it, V_NOMBRE, t->texto, t->n);
        break;
    case T_CADENA:
        empuja_texto(it, V_CADENA, t->texto, t->n);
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
        if (t->clave == CLAVE2('B', 'I')) {
            imagen_inline(it, &m->lex);
        } else {
            ejecuta(it, t);
        }
        break;
    case T_FIN:
        break;
    }
}

// Ejecuta marcos hasta que se cierren todos los que abrió `base` (sin contar
// los de debajo). bucle() es el caso base = 0; los CharProcs de una Type3
// quieren solo su propio marco.
static void bucle_marco(Interprete *it, int base) {
    while (it->n_marcos > base && it->error == A_OK) {
        int idx = it->n_marcos - 1;
        if (it->n_pila == 0 && it->marcos[idx].lex.pos < it->marcos[idx].lex.n) {
            bucle_rapido(it, idx);
            if (it->error != A_OK) break;
        }
        Marco *m = &it->marcos[idx];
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
        paso_token(it, m, &t);
    }
}

static void bucle(Interprete *it) {
    bucle_marco(it, 0);
}

// Nombre de glifo del código `c`: /Encoding /Differences o, si no, el ASCII
// imprimible (el nombre de un CharProc suele ser el propio carácter).
static const char *glifo_diferencias(Interprete *it, const PdfObj *dif, unsigned c,
                                     char ascii[2]) {
    if (dif && pdf_tipo(dif) == PDF_ARRAY) {
        int codigo = -1;
        for (int i = 0, n = pdf_array_len(dif); i < n; i++) {
            const PdfObj *x = resuelve(it, pdf_array_get(dif, i));
            if (!x) continue;
            if (pdf_tipo(x) == PDF_NUM) {
                codigo = entero_acotado(pdf_num(x, 0), 0, 255);
            } else if (pdf_tipo(x) == PDF_NOMBRE) {
                if (codigo == (int)c) return pdf_nombre(x);
                if (codigo >= 0) codigo++;
            }
        }
    }
    if (c > 0 && c < 128) {
        ascii[0] = (char)c;
        ascii[1] = 0;
        return ascii;
    }
    return NULL;
}

// Fuente Type3: cada byte elige un CharProc (un flujo en espacio de glifo) que
// se interpreta como un Form: estado propio, FontMatrix·Trm y recursos de la
// fuente. Los modos de renderizado (incluido 3 Tr) no afectan a Type 3
// (ISO 32000-1 §9.3.6).
static void mostrar_type3(Interprete *it, const unsigned char *s, size_t n) {
    Estado *e = &it->estado;
    const PdfObj *f = e->fuente_obj;
    if (!f || it->n_marcos <= 0) return;
    const PdfObj *fm_obj = dget(it, f, "FontMatrix");
    Matriz fm = fm_obj ? matriz_de(fm_obj) : (Matriz){0.001, 0, 0, 0.001, 0, 0};
    const PdfObj *charprocs = dget(it, f, "CharProcs");
    const PdfObj *dif = dget(it, dget(it, f, "Encoding"), "Differences");
    const PdfObj *recursos_f = dget(it, f, "Resources");
    if (!recursos_f) recursos_f = it->marcos[it->n_marcos - 1].recursos;
    int prof = it->marcos[it->n_marcos - 1].profundo + 1;
    const PdfObj *first_t3 = dget(it, f, "FirstChar");
    const PdfObj *widths_t3 = dget(it, f, "Widths");
    int t3_fc = (first_t3 && pdf_tipo(first_t3) == PDF_NUM)
                    ? entero_acotado(pdf_num(first_t3, 0), 0, 255)
                    : 0;
    int t3_nw = (widths_t3 && pdf_tipo(widths_t3) == PDF_ARRAY)
                    ? pdf_array_len(widths_t3)
                    : 0;
    for (size_t i = 0; i < n && it->error == A_OK; i++) {
        unsigned c = s[i];
        Matriz esc = {e->tam_fuente * e->escala_h, 0, 0, e->tam_fuente, 0, e->subida};
        Matriz matriz = matriz_mul(matriz_mul(esc, e->tm), e->ctm);
        char ascii[2];
        const char *gn = glifo_diferencias(it, dif, c, ascii);
        const PdfObj *proc = gn ? dget(it, charprocs, gn) : NULL;
        int idx_w = (int)c - t3_fc;
        int en_widths = (t3_nw > 0 && idx_w >= 0 && idx_w < t3_nw &&
                         pdf_tipo(resuelve(it, pdf_array_get(widths_t3, idx_w))) == PDF_NUM);
        int t3_ciclo = 0;
        if (proc) {
            if (it->n_t3_activos >= 16) t3_ciclo = 1;
            for (int ti = 0; ti < it->n_t3_activos && !t3_ciclo; ti++)
                if (it->t3_activos[ti] == proc) t3_ciclo = 1;
        }
        int prev_hay_wx = it->t3_hay_wx;
        double prev_wx = it->t3_wx;
        int prev_sin_color = it->t3_sin_color;
        it->t3_hay_wx = 0;
        it->t3_wx = 0.0;
        it->t3_sin_color = 0;
        if (proc && !t3_ciclo && pdf_tipo(proc) == PDF_STREAM && it->oc_oculto == 0 &&
            prof <= it->profundidad_maxima) {
            size_t np = 0;
            const uint8_t *datos = NULL;
            int datos_libres = 0;
            if (!cache_busca(&it->cache, proc, &datos, &np)) {
                uint8_t *d = pdf_stream(proc, &np);
                if (d) {
                    datos = d;
                    datos_libres = !cache_guarda(&it->cache, proc, d, np);
                }
            }
            if (datos) {
                int n_estado_base = it->n_estado;
                int n_pila_base = it->n_pila;
                if (empuja_estado(it)) {
                    it->estado.ctm = matriz_mul(fm, matriz);
                    if (empuja_marco(it, datos, np, recursos_f, 1, 0, n_estado_base,
                                     n_pila_base, prof, datos_libres)) {
                        it->t3_activos[it->n_t3_activos++] = proc;
                        bucle_marco(it, it->n_marcos - 1);
                        it->n_t3_activos--;
                    } else if (datos_libres) {
                        free((void *)datos);
                    }
                } else if (datos_libres) {
                    free((void *)datos);
                }
            }
        }
        double w_char = en_widths ? ancho_simple(it, f, c)
                                  : (it->t3_hay_wx ? it->t3_wx : ancho_simple(it, f, c));
        it->t3_hay_wx = prev_hay_wx;
        it->t3_wx = prev_wx;
        it->t3_sin_color = prev_sin_color;
        double avance = w_char * fm.a * e->tam_fuente +
                        e->interletra + (c == 32 ? e->interpalabra : 0);
        e->tm = matriz_mul((Matriz){1, 0, 0, 1, avance * e->escala_h, 0}, e->tm);
    }
}

// Ejecuta el intérprete general sobre el flujo hasta `fin`, sin cerrar el marco
// de la página: lo usa el tramo que se rehace en serie. Deja el flujo como
// estaba (lex.n) y para limpio si llega al final del tramo.
static void bucle_hasta(Interprete *it, size_t fin) {
    int base = it->n_marcos - 1;
    if (base < 0) return;
    size_t n_guardado = it->marcos[base].lex.n;
    if (fin > n_guardado) fin = n_guardado;
    it->marcos[base].lex.n = fin;
    while (it->error == A_OK && it->n_marcos > base) {
        int idx = it->n_marcos - 1;
        if (it->n_marcos == base + 1 && it->marcos[idx].lex.pos >= fin) break;
        if (it->n_pila == 0 && it->marcos[idx].lex.pos < it->marcos[idx].lex.n) {
            bucle_rapido(it, idx);
            if (it->error != A_OK) break;
        }
        Marco *m = &it->marcos[idx];
        Token t;
        int r = lexico_siguiente(&m->lex, &t);
        if (r < 0) {
            it->error = A_ERR_MEMORIA;
            break;
        }
        if (r == 0) {
            if (it->n_marcos == base + 1) break;  // fin del tramo, no del marco
            cierra_marco(it);
            continue;
        }
        it->operaciones++;
        if (it->limite_operaciones > 0 && it->operaciones > it->limite_operaciones) {
            it->error = A_ERR_LIMITE;
            break;
        }
        paso_token(it, m, &t);
    }
    it->marcos[base].lex.n = n_guardado;
}

// ------------------------------------------------------------------ en paralelo
//
// Los flujos enormes y simples (millones de "números operador": un mapa urbano
// con sus manzanas, edificios y rótulos) se reparten en olas de 4 MiB por núcleo
// entre los núcleos. Cada trabajador interpreta su tramo sobre una instantánea de
// solo lectura y apunta en un vector plano las órdenes que cambian el estado
// (camino, color, grosor, pintado). El hilo principal las reproduce en orden
// sobre el intérprete real, con las mismas funciones que usa el intérprete
// general. Si un tramo usa algo fuera de la gramática rápida, se rehace entero
// con bucle(): el resultado nunca depende del reparto.
//
// Se usan pthreads directamente (y no hilos.c) para que contenido.c siga
// enlazándose solo: las pruebas enlazan test_contenido con contenido.o.

// Bytes que reparte cada tramo de una ola: 1,5 MiB con robo de trabajo
// dinámico (varios tramos por hilo) para ocultar la cola de núcleos lentos.
#define OLA_TRAMO_BYTES ((size_t)1536 << 10)
#define MAX_TRABAJADORES 12
#define MAX_TRAMOS_OLA 36
// Tope de órdenes por tramo: acota la memoria de los vectores (40 B cada una).
#define CMDS_MAX ((size_t)1 << 20)

enum {
    CR_COLOR_R = 0,   // relleno: v[0] gris o v[0..2] RGB
    CR_COLOR_T,       // trazo: ídem
    CR_GROSOR,        // v[0]
    CR_MOVER,         // v[0], v[1]
    CR_LINEA,         // v[0], v[1]
    CR_CURVA,         // v[0..5]: c1x, c1y, c2x, c2y, p3x, p3y
    CR_RECT,          // v[0..3]
    CR_CERRAR,
    CR_FILL,
    CR_FILL_PAR,
    CR_STROKE,
    CR_STROKE_CLOSE,
    CR_ENDPATH,
    CR_NADA,          // relleno minúsculo: v[0] = regla; limpia si el camino era solo su rect
    CR_CS_R,          // /DeviceRGB cs
    CR_CS_T,          // /DeviceRGB CS
    CR_GUION,         // v[0] = fase, v[1..n_v-1] = guiones (hasta 4)
    CR_CLIP,          // W
    CR_CLIP_PAR,      // W*
    CR_PUNTO_TRAZO,   // v[0], v[1]: x y m x y l S (subcamino de longitud cero)
    CR_TRAMO_SERIE,   // v[0], v[1]: [bt_ini, bt_fin) ejecutado con bucle_hasta()
};

typedef struct {
    double v[6];
    uint16_t ops;  // tokens de la orden, para el recuento exacto
    uint8_t op;
    uint8_t n_v;
} CmdRapido;

// Estado que el hilo principal tiene al empezar la ola y que los trabajadores
// solo leen (copia por valor: nada compartido con el intérprete vivo).
typedef struct {
    Matriz ctm, tm, tlm;
    int modo_render;
    double tam_fuente;
    double escala_h;
    const unsigned char *tf_ptr;
    size_t tf_len;
    char tf_nombre[64];
    const PdfObj *tf_obj;
    const PdfObj *tf_rec;
    double ctm_esc;
    double escala_disp;  // píxeles por unidad de página
    int hay_w;           // hay un W pendiente de aplicar
    int hay_camino;      // ya había un camino abierto al empezar la ola
    int extremo;         // estilo de remate vivo (1 = redondo, ISO 32000-1 §8.4.3.3)
} Instantanea;

typedef struct {
    const uint8_t *datos;     // flujo (solo lectura)
    const Instantanea *snap; // instantánea (solo lectura)
    size_t ini, fin;
    size_t fin_op_end;       // fin del token operador si corte_local_usado == 1
    int corte_local_usado;   // 1: fin viene de corte_local (verificar al caer a serie)
    int fallback;  // 1: el tramo se rehace con bucle()
    CmdRapido *cmds;
    size_t n_cmds, cap_cmds;
    int64_t total_ops;
    int req_esp_r, req_esp_t;  // usa sc/scn (o SC/SCN) sin cs: el espacio vivo debe ser RGB
    int usa_extremo;           // el tramo optimizó un trazo de longitud cero con snap->extremo
    int texto_cambiado, tf_usado;
    Matriz tm, tlm;
    double tam_fuente;
} Bloque;

static int espacio_rgb3(const Espacio *e) {
    return e->tipo == ESP_RGB && e->componentes == 3 && !e->patron;
}

static int cont_nucleos(void) {
#if defined(__APPLE__)
    // Igual que hilos.c y pdf.c: todos los núcleos lógicos.
    int n = 0;
    size_t tam = sizeof n;
    if (sysctlbyname("hw.ncpu", &n, &tam, NULL, 0) == 0 && n > 0) return n;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 0) return (int)n;
#endif
    return 1;
}

// Bytes que cambian de estado al partir un flujo: los delimitadores de cadenas,
// arrays y diccionarios, el comentario, el escape, el fin de línea, la 'I' de
// ID y las 'B'/'E' de BT/ET. Fuera de ellos (y de una cadena) el escáner no
// tiene nada que mirar y los salta de golpe.
static const uint8_t ES_ESPECIAL_CORTE[256] = {
    ['('] = 1, [')'] = 1, ['<'] = 1, ['>'] = 1, ['['] = 1, [']'] = 1,
    ['%'] = 1, ['\\'] = 1, ['I'] = 1, ['B'] = 1, ['E'] = 1,
};

// ¿El token [tok_ini, tok_fin) es un operador que termina una sentencia? Solo
// ahí se puede cortar un tramo: la pila queda vacía y el siguiente empieza en
// un límite de sentencia. Devuelve 2 para un cierre de subcamino/sentencia
// limpia (preferido), 1 para una orden intermedia de camino (corte blando,
// evita fallbacks en v/y cuando hay un cierre cerca) y 0 en otro caso.
static int fin_de_operador(const uint8_t *d, size_t tok_ini, size_t tok_fin) {
    const uint8_t *p = d + tok_ini;
    size_t n = tok_fin - tok_ini;
    if (n == 1) {
        switch (p[0]) {
        case 'm': case 'l': case 'c': case 'v': case 'y':
            return 1;
        case 'f': case 'F': case 'S': case 's': case 'B': case 'b': case 'n':
        case 'h': case 'g': case 'G': case 'k': case 'K': case 'w': case 'J':
        case 'j': case 'M': case 'd': case 'q': case 'Q':
            return 2;
        default:
            return 0;
        }
    }
    if (n == 2) {
        int ok = 0;
        switch (p[0]) {
        case 'r': ok = (p[1] == 'e' || p[1] == 'g'); break;
        case 'R': ok = (p[1] == 'G'); break;
        case 's': ok = (p[1] == 'c' || p[1] == 'h'); break;
        case 'S': ok = (p[1] == 'C'); break;
        case 'c': ok = (p[1] == 's' || p[1] == 'm'); break;
        case 'C': ok = (p[1] == 'S'); break;
        case 'f': ok = (p[1] == '*'); break;
        case 'B': ok = (p[1] == '*'); break;
        case 'b': ok = (p[1] == '*'); break;
        case 'E': ok = (p[1] == 'T'); break;
        case 'g': ok = (p[1] == 's'); break;
        case 'D': ok = (p[1] == 'o'); break;
        default: break;
        }
        return ok ? 2 : 0;
    }
    if (n == 3)
        return ((p[0] == 's' && p[1] == 'c' && p[2] == 'n') ||
                (p[0] == 'S' && p[1] == 'C' && p[2] == 'N'))
                   ? 2
                   : 0;
    return 0;
}

// Punto de corte seguro para partir un flujo: la posición tras el primer
// operador que termina sentencia a partir de `objetivo`, fuera de cadenas,
// arrays, diccionarios, comentarios, imágenes inline y bloques BT...ET.
//
// Pluma.unir() mete saltos de línea (y comentarios) entre dos tokens
// cualesquiera, así que cortar por líneas parte sentencias por la mitad: el
// corte tiene que ser por tokens completos. Antes del objetivo basta con mirar
// los bytes que cambian de estado; a partir de él se leen tokens enteros y se
// corta en el primero que cierre sentencia. Los tramos nunca se parten a mitad
// de un token ni de un BT...ET: si lo hicieran, el tramo se reharía mal.
static size_t corte_seguro(const uint8_t *d, size_t desde, size_t objetivo, size_t fin) {
    int en_cadena = 0, nivel = 0, en_hex = 0, escapa = 0, en_comentario = 0, prof = 0;
    int binario = 0, en_bt = 0;
    size_t i = desde;
    size_t corte_blando = 0;
    size_t lim_duro =
        (objetivo < fin && fin - objetivo > 4096u) ? objetivo + 4096u : fin;
    while (i < fin) {
        if (corte_blando && i >= lim_duro) return corte_blando;
        unsigned char c = d[i];
        if (binario) {
            // Fin de una imagen inline: blanco + "EI" + blanco/delimitador/fin,
            // o "EI" justo al final del flujo.
            if (c == 'E' && i + 1 < fin && d[i + 1] == 'I' &&
                ((i > 0 && ES_ESPACIO[d[i - 1]]) || i + 2 >= fin) &&
                (i + 2 >= fin || ES_ESPACIO[d[i + 2]] || es_delimitador(d[i + 2]))) {
                binario = 0;
                i += 2;
                continue;
            }
            i++;
            continue;
        }
        if (en_comentario) {
            while (i < fin && d[i] != '\n' && d[i] != '\r') i++;
            if (i < fin) {
                en_comentario = 0;
                i++;
            }
            continue;
        }
        if (en_cadena) {
            if (escapa) escapa = 0;
            else if (c == '\\') escapa = 1;
            else if (c == '(') nivel++;
            else if (c == ')' && --nivel <= 0) en_cadena = 0;
            else {
                while (i < fin && d[i] != ')' && d[i] != '(' && d[i] != '\\') i++;
                continue;
            }
            i++;
            continue;
        }
        if (en_hex) {
            while (i < fin && d[i] != '>') i++;
            if (i < fin) {
                en_hex = 0;
                i++;
            }
            continue;
        }
        if (ES_ESPACIO[c]) {
            i++;
            continue;
        }
        // Antes del objetivo basta con mirar los bytes que cambian de estado;
        // se saltan de golpe todos los que no.
        if (i < objetivo && !ES_ESPECIAL_CORTE[c]) {
            while (i + 8 <= objetivo &&
                   !(ES_ESPECIAL_CORTE[d[i]] | ES_ESPECIAL_CORTE[d[i + 1]] |
                     ES_ESPECIAL_CORTE[d[i + 2]] | ES_ESPECIAL_CORTE[d[i + 3]] |
                     ES_ESPECIAL_CORTE[d[i + 4]] | ES_ESPECIAL_CORTE[d[i + 5]] |
                     ES_ESPECIAL_CORTE[d[i + 6]] | ES_ESPECIAL_CORTE[d[i + 7]]))
                i += 8;
            while (i < objetivo && !ES_ESPECIAL_CORTE[d[i]]) i++;
            continue;
        }
        if (c == '(') {
            en_cadena = 1;
            nivel = 1;
            i++;
            continue;
        }
        if (c == '<') {
            if (i + 1 < fin && d[i + 1] == '<') {
                prof++;
                i += 2;
            } else {
                en_hex = 1;
                i++;
            }
            continue;
        }
        if (c == '>') {
            if (i + 1 < fin && d[i + 1] == '>') {
                if (prof > 0) prof--;
                i += 2;
            } else {
                i++;
            }
            continue;
        }
        if (c == '[') {
            prof++;
            i++;
            continue;
        }
        if (c == ']') {
            if (prof > 0) prof--;
            i++;
            continue;
        }
        if (c == '%') {
            en_comentario = 1;
            i++;
            continue;
        }
        if (c == '\\') {
            i++;
            continue;
        }
        if (c == '/') {
            // Un nombre entero: sus bytes nunca son operadores.
            i++;
            while (i < fin && !ES_SEP[d[i]]) i++;
            continue;
        }
        // Inicio de los datos de una imagen inline: el token ID.
        if (i + 1 < fin && c == 'I' && d[i + 1] == 'D' &&
            (i == desde || ES_SEP[d[i - 1]]) &&
            (i + 2 >= fin || ES_SEP[d[i + 2]])) {
            binario = 1;
            i += 2;
            continue;
        }
        // BT y ET acotan los objetos de texto: no se corta dentro de ellos.
        if (i + 1 < fin && d[i + 1] == 'T' && (c == 'B' || c == 'E') &&
            (i == desde || ES_ESPACIO[d[i - 1]] ||
             (es_delimitador(d[i - 1]) && d[i - 1] != '/')) &&
            (i + 2 >= fin || ES_ESPACIO[d[i + 2]] || es_delimitador(d[i + 2]))) {
            if (c == 'B') {
                en_bt = 1;
                i += 2;
                continue;
            }
            en_bt = 0;
            i += 2;
            // Justo tras ET es un corte válido (fuera de arrays o diccionarios).
            if (i >= objetivo && prof == 0) return i;
            continue;
        }
        if (es_delimitador(c)) {  // ')' y '{' '}' sueltos
            i++;
            continue;
        }
        // Token ordinario: si ya pasamos el objetivo, el primero que sea
        // operador de fin de sentencia marca el corte. La comprobación del
        // byte anterior descarta tokens parciales (el objetivo cayó dentro).
        size_t tok_ini = i;
        while (i < fin && !ES_SEP[d[i]]) i++;
        if (i >= objetivo && !en_bt && prof == 0 &&
            (tok_ini == desde || ES_ESPACIO[d[tok_ini - 1]] ||
             (es_delimitador(d[tok_ini - 1]) && d[tok_ini - 1] != '/'))) {
            int fo = fin_de_operador(d, tok_ini, i);
            if (fo == 2) return i;
            if (fo == 1 && !corte_blando) corte_blando = i;
        }
    }
    if (corte_blando) return corte_blando;
    return fin;
}

// Búsqueda rápida O(1) de un fin de sentencia duro seguido de '\n' en
// [objetivo, min(objetivo + 4096, tope)). Nunca garantiza el estado previo
// (el bucle paralelo lo verifica por inducción en analiza_tramo o con
// corte_seguro al caer a serie). Devuelve 0 si no encuentra candidato limpio.
static size_t corte_local(const uint8_t *d, size_t objetivo, size_t tope,
                          size_t *out_op_end) {
    if (objetivo >= tope) return 0;
    size_t lim = objetivo + 4096u;
    if (lim < objetivo || lim > tope) lim = tope;
    size_t lin_ini = objetivo;
    // Seguimiento continuo para aceptar también BT..ET partidos en varias líneas.
    int en_cad = 0, p_par = 0, esc = 0, en_hex = 0, p_cor = 0, en_com = 0;
    int vio_bt = 0, ok_bt = 1;
    for (size_t i = objetivo; i < lim; i++) {
        if (d[i] != '\n') continue;
        size_t end = i;
        while (end > lin_ini &&
               (d[end - 1] == ' ' || d[end - 1] == '\t' || d[end - 1] == '\r'))
            end--;
        size_t tok_ini = end;
        while (tok_ini > lin_ini && !ES_SEP[d[tok_ini - 1]]) tok_ini--;
        int tok_ok = end > tok_ini &&
                     (tok_ini > objetivo ||
                      (tok_ini == objetivo &&
                       (objetivo == 0 ||
                        (ES_SEP[d[objetivo - 1]] && d[objetivo - 1] != '/'))));
        if (tok_ok && !vio_bt && !en_cad && !en_hex && !en_com && p_cor == 0) {
            size_t len = end - tok_ini;
            const uint8_t *t = d + tok_ini;
            int duro = (len == 1 &&
                        (t[0] == 'f' || t[0] == 'F' || t[0] == 'S' ||
                         t[0] == 's' || t[0] == 'n' || t[0] == 'Q' ||
                         t[0] == 'h')) ||
                       (len == 2 && t[0] == 'f' && t[1] == '*');
            if (duro) {
                int limpia = 1;
                for (size_t j = lin_ini; j < tok_ini; j++) {
                    unsigned char ch = d[j];
                    if (ch == '(' || ch == ')' || ch == '<' || ch == '>' ||
                        ch == '%' || ch == '\\' || ch == '/' || ch == '[' ||
                        ch == ']') {
                        limpia = 0;
                        break;
                    }
                }
                if (limpia) {
                    if (out_op_end) *out_op_end = end;
                    return i + 1;
                }
            }
        }
        // Avanza el estado de la línea [lin_ini, i) buscando BT..ET limpio.
        for (size_t j = lin_ini; j < i; j++) {
            unsigned char ch = d[j];
            if (en_com) continue;
            if (en_cad) {
                if (esc) esc = 0;
                else if (ch == '\\') esc = 1;
                else if (ch == '(') p_par++;
                else if (ch == ')' && --p_par <= 0) en_cad = 0;
                continue;
            }
            if (en_hex) {
                if (ch == '>') en_hex = 0;
                continue;
            }
            if (ch == '%') { en_com = 1; continue; }
            if (ch == '(') { en_cad = 1; p_par = 1; continue; }
            if (ch == ')') { ok_bt = 0; continue; }
            if (ch == '<') {
                if (j + 1 < i && d[j + 1] == '<') ok_bt = 0;
                else en_hex = 1;
                continue;
            }
            if (ch == '>') { ok_bt = 0; continue; }
            if (ch == '[') { p_cor++; continue; }
            if (ch == ']') { if (--p_cor < 0) ok_bt = 0; continue; }
            if (ch == 'B' && j + 1 < i && d[j + 1] == 'T' &&
                (j == lin_ini || ES_SEP[d[j - 1]]) &&
                (j + 2 >= i || (ES_SEP[d[j + 2]] && d[j + 2] != '/'))) {
                vio_bt = 1;
                ok_bt = 1;
            }
        }
        if (tok_ok && vio_bt && ok_bt && !en_cad && !en_hex && p_cor == 0 &&
            end - tok_ini == 2 && d[tok_ini] == 'E' && d[tok_ini + 1] == 'T') {
            if (out_op_end) *out_op_end = end;
            return i + 1;
        }
        if (en_com) en_com = 0;
        if (!ok_bt) { vio_bt = 0; ok_bt = 1; p_cor = 0; }
        lin_ini = i + 1;
    }
    return 0;
}

// Localiza el final de un bloque BT..ET aislado (para ejecutarlo en serie sin
// descartar el resto del tramo). Devuelve 0 si no es un bloque simple y seguro.
static size_t busca_fin_bt_simple(const uint8_t *d, size_t oi, size_t fin) {
    size_t lim = oi + 4096u;
    if (lim < oi || lim > fin) lim = fin;
    if (lim > ((size_t)1 << 52)) return 0;
    size_t i = oi + 2;
    int en_cadena = 0, nivel = 0, escapa = 0, en_hex = 0, en_com = 0;
    while (i < lim) {
        unsigned char c = d[i];
        if (en_com) {
            if (c == '\n' || c == '\r') en_com = 0;
            i++;
            continue;
        }
        if (en_cadena) {
            if (escapa) escapa = 0;
            else if (c == '\\') escapa = 1;
            else if (c == '(') nivel++;
            else if (c == ')' && --nivel <= 0) en_cadena = 0;
            i++;
            continue;
        }
        if (en_hex) {
            if (c == '>') en_hex = 0;
            i++;
            continue;
        }
        if (ES_ESPACIO[c]) { i++; continue; }
        if (c == '%') { en_com = 1; i++; continue; }
        if (c == '(') { en_cadena = 1; nivel = 1; i++; continue; }
        if (c == '<') {
            if (i + 1 < lim && d[i + 1] == '<') return 0;
            en_hex = 1;
            i++;
            continue;
        }
        if (c == '/') {
            i++;
            while (i < lim && !ES_SEP[d[i]]) i++;
            continue;
        }
        if (c == '[' || c == ']' || es_delimitador(c) || inicio_numero(c)) {
            if (es_delimitador(c) && c != '[' && c != ']') i++;
            else if (c == '[' || c == ']') i++;
            else {
                while (i < lim && !ES_SEP[d[i]]) i++;
            }
            continue;
        }
        size_t ti = i;
        while (i < lim && !ES_SEP[d[i]]) i++;
        size_t tn = i - ti;
        const uint8_t *t = d + ti;
        if (tn == 2 && t[0] == 'E' && t[1] == 'T') return i;
        // Solo operadores de texto benignos que no rompan el estado del tramo.
        if (tn == 1) {
            if (t[0] == 'q' || t[0] == 'Q' || t[0] == 'J' || t[0] == 'j' ||
                t[0] == 'w' || t[0] == 'd' || t[0] == 'g' || t[0] == 'G' ||
                t[0] == 'k' || t[0] == 'K')
                return 0;
            if (t[0] != '\'' && t[0] != '"') return 0;
        } else if (tn == 2) {
            if (!((t[0] == 'T' && (t[1] == 'f' || t[1] == 'm' || t[1] == 'd' ||
                                   t[1] == 'D' || t[1] == '*' || t[1] == 'c' ||
                                   t[1] == 'w' || t[1] == 'L' || t[1] == 's' ||
                                   t[1] == 'j' || t[1] == 'J')) ||
                  (t[0] == 'r' && t[1] == 'g') ||
                  (t[0] == 'R' && t[1] == 'G') ||
                  (t[0] == 's' && t[1] == 'c') ||
                  (t[0] == 'S' && t[1] == 'C')))
                return 0;
        } else if (tn == 3) {
            if (!((t[0] == 's' && t[1] == 'c' && t[2] == 'n') ||
                  (t[0] == 'S' && t[1] == 'C' && t[2] == 'N')))
                return 0;
        } else {
            return 0;
        }
    }
    return 0;
}

static int bloque_crecer(Bloque *b) {
    if (b->cap_cmds >= CMDS_MAX) return 0;
    size_t ncap = b->cap_cmds ? b->cap_cmds * 2 : 4096;
    if (ncap > CMDS_MAX) ncap = CMDS_MAX;
    CmdRapido *nc = (CmdRapido *)realloc(b->cmds, ncap * sizeof *nc);
    if (!nc) return 0;
    b->cmds = nc;
    b->cap_cmds = ncap;
    return 1;
}

static inline int bloque_pon(Bloque *b, uint8_t op, int n_v, const double *v, uint16_t ops) {
    if (__builtin_expect(b->n_cmds == b->cap_cmds, 0) && !bloque_crecer(b)) return 0;
    CmdRapido *c = &b->cmds[b->n_cmds++];
    c->op = op;
    c->n_v = (uint8_t)n_v;
    c->ops = ops;
    for (int i = 0; i < n_v; i++) c->v[i] = v[i];
    return 1;
}

static int bloque_pon_color(Bloque *b, uint8_t op, int n_v, const double *v, uint16_t ops) {
    if (b->n_cmds > 0 && b->cmds[b->n_cmds - 1].op == op) {
        CmdRapido *prev = &b->cmds[b->n_cmds - 1];
        prev->n_v = (uint8_t)n_v;
        for (int i = 0; i < n_v; i++) prev->v[i] = v[i];
        return 1;
    }
    return bloque_pon(b, op, n_v, v, ops);
}

// Si el camino en curso es solo un rectángulo y su área en píxeles es
// despreciable, descarta el CR_RECT directamente cuando sabemos seguro que el
// camino estaba vacío antes de este `re`, o lo sustituye por CR_NADA si venía
// de otro tramo. La suma de operaciones no cambia (5 del re + 1 del relleno).
static int rect_insignificante(Bloque *b, const Instantanea *s, int camino_n,
                               int camino_seguro, int regla) {
    if (camino_n != 5 || s->hay_w || b->n_cmds == 0) return 0;
    const CmdRapido *r = &b->cmds[b->n_cmds - 1];
    if (r->op != CR_RECT) return 0;
    double det = s->ctm.a * s->ctm.d - s->ctm.b * s->ctm.c;
    double area = fabs(r->v[2] * r->v[3] * det) * s->escala_disp * s->escala_disp;
    if (!(area <= 1e-6)) return 0;
    if (camino_seguro) {
        b->n_cmds--;
        b->total_ops += 1;
        return 1;
    }
    double v = (double)regla;
    if (!bloque_pon(b, CR_NADA, 1, &v, 1)) return 0;
    b->total_ops += 1;
    return 1;
}

// Compactación subpíxel: si el subcamino recto acumulado (n vértices en
// coordenadas de usuario) cabe en un píxel, lo sustituye por un rectángulo de
// su misma área. Devuelve 1 si consumió el relleno (el llamador sigue), 0 si no
// aplica (sigue el camino normal) o -1 si hay que rehacer el tramo.
static int compacta_subcamino(Bloque *b, const Instantanea *s, size_t sub_cmd_ini,
                              const Punto *pts, int n, int regla) {
    if (n > 3 && pts[n - 1].x == pts[0].x && pts[n - 1].y == pts[0].y) n--;
    double ux0 = pts[0].x, ux1 = pts[0].x, uy0 = pts[0].y, uy1 = pts[0].y;
    double cx = 0.0, cy = 0.0, area2 = 0.0;
    for (int k = 0; k < n; k++) {
        Punto p = pts[k];
        if (p.x < ux0) ux0 = p.x;
        if (p.x > ux1) ux1 = p.x;
        if (p.y < uy0) uy0 = p.y;
        if (p.y > uy1) uy1 = p.y;
        cx += p.x;
        cy += p.y;
        Punto q = pts[(k + 1) % n];
        area2 += p.x * q.y - q.x * p.y;
    }
    cx /= n;
    cy /= n;
    double a_user = fabs(area2) * 0.5;
    Punto esq[4] = {{ux0, uy0}, {ux1, uy0}, {ux1, uy1}, {ux0, uy1}};
    double dx0 = 0.0, dx1 = 0.0, dy0 = 0.0, dy1 = 0.0;
    for (int k = 0; k < 4; k++) {
        Punto d = matriz_aplica(s->ctm, esq[k]);
        d.x *= s->escala_disp;
        d.y *= s->escala_disp;
        if (k == 0 || d.x < dx0) dx0 = d.x;
        if (k == 0 || d.x > dx1) dx1 = d.x;
        if (k == 0 || d.y < dy0) dy0 = d.y;
        if (k == 0 || d.y > dy1) dy1 = d.y;
    }
    double dw = dx1 - dx0, dh = dy1 - dy0;
    double det_px = fabs(s->ctm.a * s->ctm.d - s->ctm.b * s->ctm.c) *
                    s->escala_disp * s->escala_disp;
    if (!isfinite(dw) || !isfinite(dh) || dw > 1.0 || dh > 1.0 ||
        !isfinite(a_user) || !isfinite(det_px))
        return 0;
    if (a_user * det_px <= 1e-6) {
        // Área despreciable: como rect_insignificante, se tira el camino; los
        // tokens del camino ya se contaron, solo falta el del relleno.
        b->n_cmds = sub_cmd_ini;
        b->total_ops += 1;
        return 1;
    }
    if (!(ux1 > ux0 && uy1 > uy0)) return 0;
    double bw = ux1 - ux0, bh = uy1 - uy0;
    double k = sqrt(a_user / (bw * bh));
    if (k > 1.0) k = 1.0;
    double rw = bw * k, rh = bh * k;
    double rv[4] = {cx - rw * 0.5, cy - rh * 0.5, rw, rh};
    b->n_cmds = sub_cmd_ini;
    if (!bloque_pon(b, CR_RECT, 4, rv, 0)) return -1;
    if (!bloque_pon(b, regla != 0 ? CR_FILL_PAR : CR_FILL, 0, NULL, 1)) return -1;
    b->total_ops += 1;
    return 1;
}

// Interpreta [b->ini, b->fin) sin tocar el intérprete: devuelve 0 si todo el
// tramo es de la gramática rápida (y deja sus órdenes en b) y 1 si hay que
// rehacerlo entero con bucle().
static int analiza_tramo(const uint8_t *datos, Bloque *b, const Instantanea *s) {
    size_t q = b->ini;
    const size_t fin = b->fin;
    double nums[8];
    int nn = 0;
    int pend_nombre = 0;
    size_t nom_ini = 0, nom_fin = 0;
    int fijado_r = 0, fijado_t = 0;
    int camino_n = s->hay_camino ? 1 : 0;  // 1: nunca 5 si el camino venía abierto
    int camino_seguro = 0;                 // 1 tras cerrar/pintar un camino en este tramo
    double cur_x = 0.0, cur_y = 0.0, sub_x = 0.0, sub_y = 0.0;
    int hay_punto = 0;
    int hay_w_local = 0;
    // Compactación subpíxel: un único subcamino recto y limpio que cabe en un
    // píxel se sustituye por el rectángulo equivalente con su misma área.
    size_t sub_cmd_ini = 0;
    Punto sub_pts[16];
    int sub_v = 0;
    int sub_curva = 0;
    Matriz tm = s->tm, tlm = s->tlm;
    double tam = s->tam_fuente;
    for (;;) {
        while (q < fin && ES_ESPACIO[datos[q]]) q++;
        if (q >= fin) break;
        unsigned char c = datos[q];
        if (c == '%') {
            // Pluma.unir() puede meter comentarios entre dos tokens: no
            // ejecutan nada y cuentan 0 operaciones, como salta_blancos().
            while (q < fin && datos[q] != '\n' && datos[q] != '\r') q++;
            continue;
        }
        if (c == '(' || c == '<') return 1;
        if (c == '[') {
            if (nn != 0 || pend_nombre) return 1;
            double gv[5] = {0.0, 0.0, 0.0, 0.0, 0.0};
            int nd = 0;
            q++;
            for (;;) {
                while (q < fin) {
                    if (ES_ESPACIO[datos[q]]) {
                        q++;
                    } else if (datos[q] == '%') {
                        while (q < fin && datos[q] != '\n' && datos[q] != '\r') q++;
                    } else {
                        break;
                    }
                }
                if (q >= fin) return 1;
                if (datos[q] == ']') {
                    q++;
                    break;
                }
                if (nd == 4 || !inicio_numero(datos[q])) return 1;
                size_t off = q;
                double v;
                if (!numero_rapido(datos, fin, &off, &v)) return 1;
                gv[1 + nd] = v;
                nd++;
                q = off;
            }
            while (q < fin) {
                if (ES_ESPACIO[datos[q]]) {
                    q++;
                } else if (datos[q] == '%') {
                    while (q < fin && datos[q] != '\n' && datos[q] != '\r') q++;
                } else {
                    break;
                }
            }
            if (q >= fin || !inicio_numero(datos[q])) return 1;
            size_t off_f = q;
            if (!numero_rapido(datos, fin, &off_f, &gv[0])) return 1;
            q = off_f;
            while (q < fin) {
                if (ES_ESPACIO[datos[q]]) {
                    q++;
                } else if (datos[q] == '%') {
                    while (q < fin && datos[q] != '\n' && datos[q] != '\r') q++;
                } else {
                    break;
                }
            }
            size_t oi_d = q;
            while (q < fin && !ES_SEP[datos[q]]) q++;
            if (q - oi_d != 1 || datos[oi_d] != 'd') return 1;
            uint16_t ops_d = (uint16_t)(nd + 4);
            if (!bloque_pon(b, CR_GUION, nd + 1, gv, ops_d)) return 1;
            b->total_ops += ops_d;
            sub_v = 0;
            continue;
        }
        if (c == '/') {
            size_t r = q + 1;
            while (r < fin && !ES_SEP[datos[r]]) r++;
            nom_ini = q + 1;
            nom_fin = r;
            pend_nombre = 1;
            q = r;
            continue;
        }
        if (inicio_numero(c)) {
            size_t off = q;
            double v;
            if (nn == 8 || !numero_rapido(datos, fin, &off, &v)) return 1;
            nums[nn++] = v;
            q = off;
            continue;
        }
        size_t oi = q;
        while (q < fin && !ES_SEP[datos[q]]) q++;
        size_t on = q - oi;
        if (on == 0) return 1;
        const uint8_t *op = datos + oi;
        if (on == 2 && op[0] == 'B' && op[1] == 'T') {
            if (nn != 0 || pend_nombre) return 1;
            EntornoBt en = {s->tf_ptr, s->tf_len, s->tf_nombre, s->tf_obj, s->ctm_esc,
                            s->escala_h, s->modo_render};
            size_t fin_bt = 0;
            int64_t delta = 0;
            Matriz tm_f = matriz_identidad(), tlm_f = matriz_identidad();
            double tam_f = 0;
            int tf_f = 0;
            if (!bt_rapido(datos, fin, oi, &en, tam, &fin_bt, &delta, &tm_f, &tlm_f,
                           &tam_f, &tf_f)) {
                size_t fin_et = (!camino_n && !hay_w_local && !s->hay_w)
                                    ? busca_fin_bt_simple(datos, oi, fin)
                                    : 0;
                if (!fin_et) return 1;
                double bv[2] = {(double)oi, (double)fin_et};
                if (!bloque_pon(b, CR_TRAMO_SERIE, 2, bv, 0)) return 1;
                b->texto_cambiado = 0;
                b->tf_usado = 0;
                fijado_r = 0;
                fijado_t = 0;
                camino_seguro = 0;
                sub_v = 0;
                q = fin_et;
                continue;
            }
            tm = tm_f;
            tlm = tlm_f;
            tam = tam_f;
            b->total_ops += delta;
            b->texto_cambiado = 1;
            if (tf_f) b->tf_usado = 1;
            sub_v = 0;
            q = fin_bt;
            continue;
        }
        if (pend_nombre) {
            if (nn != 0) return 1;
            if (on == 2 && op[0] == 'c' && op[1] == 's' &&
                nombre_igual_pdf(datos + nom_ini, nom_fin - nom_ini, "DeviceRGB", 9)) {
                if (!bloque_pon(b, CR_CS_R, 0, NULL, 2)) return 1;
                fijado_r = 1;
                b->total_ops += 2;
                pend_nombre = 0;
                sub_v = 0;
                continue;
            }
            if (on == 2 && op[0] == 'C' && op[1] == 'S' &&
                nombre_igual_pdf(datos + nom_ini, nom_fin - nom_ini, "DeviceRGB", 9)) {
                if (!bloque_pon(b, CR_CS_T, 0, NULL, 2)) return 1;
                fijado_t = 1;
                b->total_ops += 2;
                pend_nombre = 0;
                sub_v = 0;
                continue;
            }
            return 1;
        }
        if (on == 2 && op[0] == 'r' && op[1] == 'e') {
            if (nn != 4) return 1;
            if (!bloque_pon(b, CR_RECT, 4, nums, 5)) return 1;
            b->total_ops += 5;
            camino_n += 5;
            sub_v = 0;
            cur_x = sub_x = nums[0];
            cur_y = sub_y = nums[1];
            hay_punto = 1;
            nn = 0;
            continue;
        }
        if (on == 2 && op[0] == 'W' && op[1] == '*') {
            if (nn != 0) return 1;
            if (!bloque_pon(b, CR_CLIP_PAR, 0, NULL, 1)) return 1;
            b->total_ops += 1;
            hay_w_local = 1;
            sub_v = 0;
            continue;
        }
        if (on == 2 && op[0] == 'f' && op[1] == '*') {
            if (nn != 0) return 1;
            if (sub_v >= 3 && !sub_curva && !hay_w_local && !s->hay_w) {
                int cr = compacta_subcamino(b, s, sub_cmd_ini, sub_pts, sub_v, 1);
                if (cr < 0) return 1;
                if (cr > 0) {
                    camino_n = 0;
                    camino_seguro = 1;
                    hay_punto = 0;
                    sub_v = 0;
                    sub_curva = 0;
                    continue;
                }
            }
            sub_v = 0;
            sub_curva = 0;
            if (!hay_w_local && rect_insignificante(b, s, camino_n, camino_seguro, 1)) {
                camino_n = 0;
                camino_seguro = 1;
                hay_punto = 0;
                continue;
            }
            if (!bloque_pon(b, CR_FILL_PAR, 0, NULL, 1)) return 1;
            b->total_ops += 1;
            camino_n = 0;
            camino_seguro = 1;
            hay_punto = 0;
            hay_w_local = 0;
            continue;
        }
        if (on == 2 && op[0] == 'r' && op[1] == 'g') {
            if (nn != 3) return 1;
            if (!bloque_pon_color(b, CR_COLOR_R, 3, nums, 4)) return 1;
            b->total_ops += 4;
            fijado_r = 1;
            nn = 0;
            sub_v = 0;
            continue;
        }
        if (on == 2 && op[0] == 'R' && op[1] == 'G') {
            if (nn != 3) return 1;
            if (!bloque_pon_color(b, CR_COLOR_T, 3, nums, 4)) return 1;
            b->total_ops += 4;
            fijado_t = 1;
            nn = 0;
            sub_v = 0;
            continue;
        }
        if ((on == 2 && op[0] == 's' && op[1] == 'c') ||
            (on == 3 && op[0] == 's' && op[1] == 'c' && op[2] == 'n')) {
            if (nn != 3) return 1;
            if (fijado_r < 0) return 1;  // tras g/G el espacio ya no es de fiar
            if (fijado_r == 0) b->req_esp_r = 1;
            if (!bloque_pon_color(b, CR_COLOR_R, 3, nums, 4)) return 1;
            b->total_ops += 4;
            nn = 0;
            sub_v = 0;
            continue;
        }
        if ((on == 2 && op[0] == 'S' && op[1] == 'C') ||
            (on == 3 && op[0] == 'S' && op[1] == 'C' && op[2] == 'N')) {
            if (nn != 3) return 1;
            if (fijado_t < 0) return 1;  // tras g/G el espacio ya no es de fiar
            if (fijado_t == 0) b->req_esp_t = 1;
            if (!bloque_pon_color(b, CR_COLOR_T, 3, nums, 4)) return 1;
            b->total_ops += 4;
            nn = 0;
            sub_v = 0;
            continue;
        }
        if (on == 1) {
            switch (op[0]) {
            case 'm':
                if (nn != 2) return 1;
                if (camino_n == 0 && camino_seguro && !s->hay_w && !hay_w_local) {
                    sub_cmd_ini = b->n_cmds;
                    sub_pts[0] = (Punto){nums[0], nums[1]};
                    sub_v = 1;
                    sub_curva = 0;
                } else {
                    sub_v = 0;
                }
                if (!bloque_pon(b, CR_MOVER, 2, nums, 3)) return 1;
                b->total_ops += 3;
                camino_n++;
                cur_x = sub_x = nums[0];
                cur_y = sub_y = nums[1];
                hay_punto = 1;
                nn = 0;
                continue;
            case 'l':
                if (nn != 2) return 1;
                if (sub_v > 0 && sub_v < 16 && !sub_curva) {
                    sub_pts[sub_v++] = (Punto){nums[0], nums[1]};
                } else {
                    sub_v = 0;
                }
                if (!bloque_pon(b, CR_LINEA, 2, nums, 3)) return 1;
                b->total_ops += 3;
                camino_n++;
                if (hay_punto) {
                    cur_x = nums[0];
                    cur_y = nums[1];
                }
                nn = 0;
                continue;
            case 'c':
                if (nn != 6) return 1;
                if (hay_punto &&
                    bezier_es_recta((Punto){cur_x, cur_y}, (Punto){nums[0], nums[1]},
                                    (Punto){nums[2], nums[3]},
                                    (Punto){nums[4], nums[5]})) {
                    if (sub_v > 0 && sub_v < 16 && !sub_curva) {
                        sub_pts[sub_v++] = (Punto){nums[4], nums[5]};
                    } else {
                        sub_v = 0;
                    }
                    if (!bloque_pon(b, CR_LINEA, 2, nums + 4, 7)) return 1;
                } else {
                    sub_curva = 1;
                    sub_v = 0;
                    if (!bloque_pon(b, CR_CURVA, 6, nums, 7)) return 1;
                }
                b->total_ops += 7;
                camino_n++;
                if (hay_punto) {
                    cur_x = nums[4];
                    cur_y = nums[5];
                }
                nn = 0;
                continue;
            case 'v': {
                if (nn != 4 || !hay_punto) return 1;
                Punto p0 = {cur_x, cur_y};
                Punto c2 = {nums[0], nums[1]};
                Punto fin_p = {nums[2], nums[3]};
                if (bezier_es_recta(p0, p0, c2, fin_p)) {
                    if (sub_v > 0 && sub_v < 16 && !sub_curva) {
                        sub_pts[sub_v++] = (Punto){nums[2], nums[3]};
                    } else {
                        sub_v = 0;
                    }
                    if (!bloque_pon(b, CR_LINEA, 2, nums + 2, 5)) return 1;
                } else {
                    sub_curva = 1;
                    sub_v = 0;
                    double cv[6] = {cur_x, cur_y, nums[0], nums[1], nums[2], nums[3]};
                    if (!bloque_pon(b, CR_CURVA, 6, cv, 5)) return 1;
                }
                b->total_ops += 5;
                camino_n++;
                cur_x = nums[2];
                cur_y = nums[3];
                nn = 0;
                continue;
            }
            case 'y': {
                if (nn != 4 || !hay_punto) return 1;
                Punto p0 = {cur_x, cur_y};
                Punto c1 = {nums[0], nums[1]};
                Punto fin_p = {nums[2], nums[3]};
                if (bezier_es_recta(p0, c1, fin_p, fin_p)) {
                    if (sub_v > 0 && sub_v < 16 && !sub_curva) {
                        sub_pts[sub_v++] = (Punto){nums[2], nums[3]};
                    } else {
                        sub_v = 0;
                    }
                    if (!bloque_pon(b, CR_LINEA, 2, nums + 2, 5)) return 1;
                } else {
                    sub_curva = 1;
                    sub_v = 0;
                    double cv[6] = {nums[0], nums[1], nums[2], nums[3], nums[2], nums[3]};
                    if (!bloque_pon(b, CR_CURVA, 6, cv, 5)) return 1;
                }
                b->total_ops += 5;
                camino_n++;
                cur_x = nums[2];
                cur_y = nums[3];
                nn = 0;
                continue;
            }
            case 'h':
                if (nn != 0) return 1;
                if (!bloque_pon(b, CR_CERRAR, 0, NULL, 1)) return 1;
                b->total_ops += 1;
                camino_n++;
                if (hay_punto) {
                    cur_x = sub_x;
                    cur_y = sub_y;
                }
                continue;
            case 'W':
                if (nn != 0) return 1;
                if (!bloque_pon(b, CR_CLIP, 0, NULL, 1)) return 1;
                b->total_ops += 1;
                hay_w_local = 1;
                sub_v = 0;
                continue;
            case 'f':
            case 'F':
                if (nn != 0) return 1;
                if (sub_v >= 3 && !sub_curva && !hay_w_local && !s->hay_w) {
                    int cr = compacta_subcamino(b, s, sub_cmd_ini, sub_pts, sub_v, 0);
                    if (cr < 0) return 1;
                    if (cr > 0) {
                        camino_n = 0;
                        camino_seguro = 1;
                        hay_punto = 0;
                        sub_v = 0;
                        sub_curva = 0;
                        continue;
                    }
                }
                sub_v = 0;
                sub_curva = 0;
                if (!hay_w_local && rect_insignificante(b, s, camino_n, camino_seguro, 0)) {
                    camino_n = 0;
                    camino_seguro = 1;
                    hay_punto = 0;
                    continue;
                }
                if (!bloque_pon(b, CR_FILL, 0, NULL, 1)) return 1;
                b->total_ops += 1;
                camino_n = 0;
                camino_seguro = 1;
                hay_punto = 0;
                hay_w_local = 0;
                continue;
            case 'S':
                if (nn != 0) return 1;
                if (!hay_w_local && !s->hay_w && camino_n == 2 && b->n_cmds >= 2 &&
                    b->cmds[b->n_cmds - 2].op == CR_MOVER &&
                    b->cmds[b->n_cmds - 1].op == CR_LINEA &&
                    b->cmds[b->n_cmds - 2].v[0] == b->cmds[b->n_cmds - 1].v[0] &&
                    b->cmds[b->n_cmds - 2].v[1] == b->cmds[b->n_cmds - 1].v[1]) {
                    b->usa_extremo = 1;
                    if (s->extremo != 1) {  // plano/cuadrado: no pinta nada (ISO §8.4.3.3)
                        b->n_cmds -= 2;
                    } else {
                        CmdRapido *cp = &b->cmds[b->n_cmds - 2];
                        cp->op = CR_PUNTO_TRAZO;
                        cp->n_v = 2;
                        cp->ops = 7;
                        b->n_cmds -= 1;
                    }
                    b->total_ops += 1;
                    camino_n = 0;
                    camino_seguro = 1;
                    hay_punto = 0;
                    hay_w_local = 0;
                    sub_v = 0;
                    sub_curva = 0;
                    continue;
                }
                if (!bloque_pon(b, CR_STROKE, 0, NULL, 1)) return 1;
                b->total_ops += 1;
                camino_n = 0;
                camino_seguro = 1;
                hay_punto = 0;
                hay_w_local = 0;
                sub_v = 0;
                sub_curva = 0;
                continue;
            case 's':
                if (nn != 0) return 1;
                if (!hay_w_local && !s->hay_w && camino_n == 2 && b->n_cmds >= 2 &&
                    b->cmds[b->n_cmds - 2].op == CR_MOVER &&
                    b->cmds[b->n_cmds - 1].op == CR_LINEA &&
                    b->cmds[b->n_cmds - 2].v[0] == b->cmds[b->n_cmds - 1].v[0] &&
                    b->cmds[b->n_cmds - 2].v[1] == b->cmds[b->n_cmds - 1].v[1]) {
                    b->usa_extremo = 1;
                    if (s->extremo != 1) {
                        b->n_cmds -= 2;
                    } else {
                        CmdRapido *cp = &b->cmds[b->n_cmds - 2];
                        cp->op = CR_PUNTO_TRAZO;
                        cp->n_v = 2;
                        cp->ops = 7;
                        b->n_cmds -= 1;
                    }
                    b->total_ops += 1;
                    camino_n = 0;
                    camino_seguro = 1;
                    hay_punto = 0;
                    hay_w_local = 0;
                    sub_v = 0;
                    sub_curva = 0;
                    continue;
                }
                if (!bloque_pon(b, CR_STROKE_CLOSE, 0, NULL, 1)) return 1;
                b->total_ops += 1;
                camino_n = 0;
                camino_seguro = 1;
                hay_punto = 0;
                hay_w_local = 0;
                sub_v = 0;
                sub_curva = 0;
                continue;
            case 'n':
                if (nn != 0) return 1;
                if (!bloque_pon(b, CR_ENDPATH, 0, NULL, 1)) return 1;
                b->total_ops += 1;
                camino_n = 0;
                camino_seguro = 1;
                hay_punto = 0;
                hay_w_local = 0;
                sub_v = 0;
                sub_curva = 0;
                continue;
            case 'g':
                if (nn != 1) return 1;
                if (!bloque_pon_color(b, CR_COLOR_R, 1, nums, 2)) return 1;
                b->total_ops += 2;
                fijado_r = -1;
                nn = 0;
                sub_v = 0;
                continue;
            case 'G':
                if (nn != 1) return 1;
                if (!bloque_pon_color(b, CR_COLOR_T, 1, nums, 2)) return 1;
                b->total_ops += 2;
                fijado_t = -1;
                nn = 0;
                sub_v = 0;
                continue;
            case 'w':
                if (nn != 1) return 1;
                if (!bloque_pon(b, CR_GROSOR, 1, nums, 2)) return 1;
                b->total_ops += 2;
                nn = 0;
                sub_v = 0;
                continue;
            default:
                return 1;
            }
        }
        return 1;
    }
    if (nn != 0 || pend_nombre) return 1;
    b->tm = tm;
    b->tlm = tlm;
    b->tam_fuente = tam;
    return 0;
}

// Grupo de hilos persistente de las olas: se crea una vez por bucle_paralelo()
// y se reutiliza en cada ola (crear y unir hilos por ola costaba más que el
// propio trabajo en flujos con muchas olas cortas).
typedef struct ContPool ContPool;

typedef struct {
    ContPool *pool;
    int id;
} Trabajador;

struct ContPool {
    pthread_mutex_t mutex;
    pthread_cond_t cv_ini, cv_fin;
    pthread_t hilos[MAX_TRABAJADORES];
    Trabajador args[MAX_TRABAJADORES];
    int n_trab;         // hilos creados
    unsigned long gen;  // ola pedida por el hilo principal
    int activos;        // trabajadores que corren en esta ola
    int terminados;     // de esos, los que ya han acabado
    int cerrar;
    int iniciado;       // mutex y condiciones listos
    Bloque *bs;         // tramos de la ola en curso
    int real;
    atomic_int siguiente;  // índice de tramo para robo de trabajo dinámico
};

static void *trabaja_pool(void *arg) {
    Trabajador *t = (Trabajador *)arg;
    ContPool *p = t->pool;
#if defined(__APPLE__)
    // Los hilos de trabajo, como el resto de la aplicación, van en la clase de
    // QoS interactiva: si no, el planificador los deja en un segundo plano.
    (void)pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
#endif
    unsigned long visto = 0;
    pthread_mutex_lock(&p->mutex);
    for (;;) {
        while (!p->cerrar && p->gen == visto) pthread_cond_wait(&p->cv_ini, &p->mutex);
        if (p->cerrar) break;
        visto = p->gen;
        int real = p->real;
        Bloque *bs = p->bs;
        int activo = t->id < p->activos;
        pthread_mutex_unlock(&p->mutex);
        if (activo) {
            for (;;) {
                int k = atomic_fetch_add_explicit(&p->siguiente, 1, memory_order_relaxed);
                if (k >= real) break;
                if (analiza_tramo(bs[k].datos, &bs[k], bs[k].snap) != 0)
                    bs[k].fallback = 1;
            }
            pthread_mutex_lock(&p->mutex);
            p->terminados++;
            pthread_cond_signal(&p->cv_fin);
        } else {
            // No le tocaba: no toca terminados (el principal no lo espera).
            pthread_mutex_lock(&p->mutex);
        }
    }
    pthread_mutex_unlock(&p->mutex);
    return NULL;
}

static void pool_inicia(ContPool *p, int nt) {
    memset(p, 0, sizeof *p);
    atomic_init(&p->siguiente, 0);
    if (nt > MAX_TRABAJADORES) nt = MAX_TRABAJADORES;
    int crear = nt > 1 ? nt - 1 : 0;  // el hilo principal hace de trabajador 0
    if (crear == 0) return;
    if (pthread_mutex_init(&p->mutex, NULL) != 0) return;
    if (pthread_cond_init(&p->cv_ini, NULL) != 0) {
        pthread_mutex_destroy(&p->mutex);
        return;
    }
    if (pthread_cond_init(&p->cv_fin, NULL) != 0) {
        pthread_cond_destroy(&p->cv_ini);
        pthread_mutex_destroy(&p->mutex);
        return;
    }
    p->iniciado = 1;
    for (int k = 0; k < crear; k++) {
        p->args[k].pool = p;
        p->args[k].id = k;
        if (pthread_create(&p->hilos[k], NULL, trabaja_pool, &p->args[k]) != 0) break;
        p->n_trab++;
    }
}

static void pool_cierra(ContPool *p) {
    if (!p->iniciado) return;
    pthread_mutex_lock(&p->mutex);
    p->cerrar = 1;
    pthread_cond_broadcast(&p->cv_ini);
    pthread_mutex_unlock(&p->mutex);
    for (int k = 0; k < p->n_trab; k++) pthread_join(p->hilos[k], NULL);
    pthread_cond_destroy(&p->cv_fin);
    pthread_cond_destroy(&p->cv_ini);
    pthread_mutex_destroy(&p->mutex);
    p->iniciado = 0;
}

// Comprueba que el estado vivo sigue siendo el que supuso el trabajador.
static int bloque_rapido_ok(const Interprete *it, const Bloque *b, const Instantanea *s) {
    if (b->fallback) return 0;
    if (it->n_pila != 0 || it->n_marcos != 1) return 0;
    const Matriz *ctm = &it->estado.ctm;
    if (ctm->a != s->ctm.a || ctm->b != s->ctm.b || ctm->c != s->ctm.c ||
        ctm->d != s->ctm.d || ctm->e != s->ctm.e || ctm->f != s->ctm.f)
        return 0;
    if (b->req_esp_r && !espacio_rgb3(&it->estado.esp_relleno)) return 0;
    if (b->req_esp_t && !espacio_rgb3(&it->estado.esp_trazo)) return 0;
    if (b->usa_extremo && it->estado.extremo != s->extremo) return 0;
    // El salto de texto se decidió con el modo de dibujo y el Tz de la
    // instantánea: si un tramo anterior en serie los cambió, no vale.
    if (b->texto_cambiado &&
        (it->estado.modo_render >= 4 || it->estado.escala_h != s->escala_h))
        return 0;
    if (b->tf_usado && (it->cache_tf_ptr != s->tf_ptr || it->cache_tf_len != s->tf_len ||
                        it->cache_tf_rec != s->tf_rec || it->cache_tf_obj != s->tf_obj))
        return 0;
    if (it->limite_operaciones > 0 &&
        (uint64_t)it->operaciones + (uint64_t)b->total_ops >
            (uint64_t)it->limite_operaciones)
        return 0;
    return 1;
}

// Segmentos que llegarán a reservar las órdenes de camino del tramo: el máximo
// entre dos pintados (no la suma), porque pinta() vacía el camino y su búfer se
// reutiliza. Así un abismo con un millón de edificios sueltos reserva lo que
// ocupa el edificio mayor, no lo de todos juntos.
static size_t segmentos_del_tramo(const Bloque *b) {
    size_t max_c = 0, cur = 0;
    for (size_t i = 0; i < b->n_cmds; i++) {
        switch (b->cmds[i].op) {
        case CR_MOVER:
        case CR_LINEA:
        case CR_CURVA:
        case CR_CERRAR: cur += 1; break;
        case CR_PUNTO_TRAZO:
        case CR_TRAMO_SERIE: break;
        case CR_RECT: cur += 5; break;
        case CR_FILL:
        case CR_FILL_PAR:
        case CR_STROKE:
        case CR_STROKE_CLOSE:
        case CR_ENDPATH:
        case CR_NADA:
            if (cur > max_c) max_c = cur;
            cur = 0;
            break;
        default: break;
        }
    }
    if (cur > max_c) max_c = cur;
    return max_c;
}

// Anexo rápido de `re` con la CTM en la identidad (millones de rectángulos del
// abismo): escribe los 5 segmentos de camino_rect() sin transformar. Devuelve 0
// si no aplica (valores no finitos o sin capacidad) y entonces se usa
// camino_rect(), que además actualiza actual/inicio aunque no reserve.
static int camino_rect_identidad(Interprete *it, double x, double y, double w,
                                 double h) {
    if (!isfinite(x) || !isfinite(y) || !isfinite(w) || !isfinite(h) ||
        !isfinite(x + w) || !isfinite(y + h))
        return 0;
    if (!it->camino.seg || it->camino.n + 5 > it->camino.cap) return 0;
    Punto p0 = {x, y}, p1 = {x + w, y}, p2 = {x + w, y + h}, p3 = {x, y + h};
    Segmento *s = it->camino.seg + it->camino.n;
    s[0] = (Segmento){SEG_MOVER, p0, p0, p0};
    s[1] = (Segmento){SEG_LINEA, p1, p1, p1};
    s[2] = (Segmento){SEG_LINEA, p2, p2, p2};
    s[3] = (Segmento){SEG_LINEA, p3, p3, p3};
    s[4] = (Segmento){SEG_CERRAR, p0, p0, p0};
    it->camino.caja =
        rect_union(it->camino.caja, (Rect){fmin(x, x + w), fmin(y, y + h),
                                           fmax(x, x + w), fmax(y, y + h)});
    it->actual = it->inicio = p0;
    it->camino.n += 5;
    return 1;
}

// Ejecuta las órdenes del tramo sobre el intérprete real, en orden.
static void reproduce(Interprete *it, const Bloque *b) {
    Estado *e = &it->estado;
    // La CTM no cambia dentro de un tramo (no hay cm en la gramática rápida y
    // pinta() no la toca): se comprueba una vez si es la identidad.
    const int ctm_id = e->ctm.a == 1.0 && e->ctm.b == 0.0 && e->ctm.c == 0.0 &&
                       e->ctm.d == 1.0 && e->ctm.e == 0.0 && e->ctm.f == 0.0;
    // Reserva de una vez los segmentos del tramo; si falla, cada orden vuelve
    // a intentarlo y decide como siempre.
    size_t segs = segmentos_del_tramo(b);
    if (segs > 0) {
        AEstado antes = it->error;
        if (!camino_reservar_n(it, segs)) it->error = antes;
    }
    Clip clip_cache;
    int clip_valido = 0;
    memset(&clip_cache, 0, sizeof clip_cache);
    for (size_t i = 0; i < b->n_cmds; i++) {
        const CmdRapido *c = &b->cmds[i];
        switch (c->op) {
        case CR_MOVER:
            // Anexo rápido: la reserva de arriba ya dio sitio para todo el
            // tramo, así que casi siempre sobra capacidad y el helper solo
            // repetiría sus comprobaciones.
            if (it->camino.seg && it->camino.n < it->camino.cap) {
                it->actual = (Punto){c->v[0], c->v[1]};
                it->inicio = it->actual;
                Segmento *sg = it->camino.seg + it->camino.n;
                Punto p = ctm_id ? it->actual
                                 : matriz_aplica(it->estado.ctm, it->actual);
                sg->tipo = SEG_MOVER;
                sg->p0 = sg->p1 = sg->p2 = p;
                camino_extiende(it, p);
                it->camino.n++;
            } else {
                camino_mover(it, c->v[0], c->v[1]);
            }
            break;
        case CR_LINEA:
            if (it->camino.seg && it->camino.n < it->camino.cap) {
                it->actual = (Punto){c->v[0], c->v[1]};
                Segmento *sg = it->camino.seg + it->camino.n;
                Punto p = ctm_id ? it->actual
                                 : matriz_aplica(it->estado.ctm, it->actual);
                sg->tipo = SEG_LINEA;
                sg->p0 = sg->p1 = sg->p2 = p;
                camino_extiende(it, p);
                it->camino.n++;
            } else {
                camino_linea(it, c->v[0], c->v[1]);
            }
            break;
        case CR_CURVA:
            camino_curva(it, c->v[0], c->v[1], c->v[2], c->v[3], c->v[4], c->v[5], 0);
            break;
        case CR_RECT: {
            // re seguido de relleno con estado neutro: se pinta directamente,
            // sin pasar por pinta() (sin patrón, W, grupo ni capa oculta).
            const CmdRapido *sig = i + 1 < b->n_cmds ? &b->cmds[i + 1] : NULL;
            // Rectángulo minúsculo ya filtrado por el analizador: no se
            // construye el camino ni se pinta; CR_NADA solo limpiaría.
            if (sig && sig->op == CR_NADA && it->camino.n == 0 && !e->hay_w) {
                i++;
                break;
            }
            if (sig && (sig->op == CR_FILL || sig->op == CR_FILL_PAR) &&
                it->camino.n == 0 && !e->hay_patron_r && !e->hay_w && !e->smask &&
                (!e->fusion || strcmp(e->fusion, "Normal") == 0) &&
                it->oc_oculto == 0 && it->disp->rellenar) {
                if (!(ctm_id && camino_rect_identidad(it, c->v[0], c->v[1],
                                                     c->v[2], c->v[3])))
                    camino_rect(it, c->v[0], c->v[1], c->v[2], c->v[3]);
                if (it->camino.n > 0) {
                    int regla = sig->op == CR_FILL_PAR ? REGLA_PAR : REGLA_NO_CERO;
                    Clip clip = clip_actual(it);
                    it->paint_seq++;
                    it->disp->rellenar(it->ctx, &it->camino, regla, e->relleno,
                                       e->opacidad_r, &clip);
                }
                it->camino.n = 0;
                it->camino.caja = rect_vacio();
                it->actual = it->inicio = (Punto){0, 0};
                i++;  // el relleno ya está hecho
                break;
            }
            if (!(ctm_id && camino_rect_identidad(it, c->v[0], c->v[1], c->v[2],
                                                 c->v[3])))
                camino_rect(it, c->v[0], c->v[1], c->v[2], c->v[3]);
            break;
        }
        case CR_CERRAR:
            // Mismo anexo rápido, pero respetando los dos casos en que
            // camino_cerrar() no añade nada: camino vacío o ya cerrado.
            if (!it->camino.seg || it->camino.n == 0 ||
                it->camino.n >= it->camino.cap ||
                it->camino.seg[it->camino.n - 1].tipo == SEG_CERRAR) {
                camino_cerrar(it);
                break;
            }
            {
                Segmento *sg = it->camino.seg + it->camino.n;
                Punto p = ctm_id ? it->inicio
                                 : matriz_aplica(it->estado.ctm, it->inicio);
                sg->tipo = SEG_CERRAR;
                sg->p0 = sg->p1 = sg->p2 = p;
                camino_extiende(it, p);
                it->camino.n++;
                it->actual = it->inicio;
            }
            break;
        case CR_FILL:
            pinta(it, 1, 0, 0, REGLA_NO_CERO);
            clip_valido = 0;
            break;
        case CR_FILL_PAR:
            pinta(it, 1, 0, 0, REGLA_PAR);
            clip_valido = 0;
            break;
        case CR_STROKE:
            pinta(it, 0, 1, 0, REGLA_NO_CERO);
            clip_valido = 0;
            break;
        case CR_STROKE_CLOSE:
            pinta(it, 0, 1, 1, REGLA_NO_CERO);
            clip_valido = 0;
            break;
        case CR_ENDPATH:
            pinta(it, 0, 0, 0, REGLA_NO_CERO);
            clip_valido = 0;
            break;
        case CR_PUNTO_TRAZO:
            if (it->camino.n == 0 && !e->hay_w && !e->esp_trazo.patron && !e->smask &&
                (!e->fusion || strcmp(e->fusion, "Normal") == 0) &&
                it->oc_oculto == 0 && it->disp->trazar) {
                if (!clip_valido) {
                    clip_cache = clip_actual(it);
                    clip_valido = 1;
                }
                Punto p = ctm_id ? (Punto){c->v[0], c->v[1]}
                                 : matriz_aplica(e->ctm, (Punto){c->v[0], c->v[1]});
                Segmento segs_p[2] = {
                    {SEG_MOVER, p, p, p},
                    {SEG_LINEA, p, p, p},
                };
                RutaContenido rc;
                rc.seg = segs_p;
                rc.n = 2;
                rc.cap = 2;
                rc.caja = (Rect){p.x, p.y, p.x, p.y};
                double sc = ctm_id ? 1.0 : escala_ctm_trazo(e->ctm);
                const double *gp_r = estado_guion_ptr(e);
                it->paint_seq++;
                it->disp->trazar(it->ctx, &rc, e->trazo, e->opacidad_t,
                                 e->grosor * sc, e->extremo, e->union_, e->inglete,
                                 gp_r, gp_r ? e->n_guion : 0,
                                 e->fase * sc, &clip_cache);
            } else {
                camino_mover(it, c->v[0], c->v[1]);
                camino_linea(it, c->v[0], c->v[1]);
                pinta(it, 0, 1, 0, REGLA_NO_CERO);
                clip_valido = 0;
            }
            break;
        case CR_NADA:
            // Relleno minúsculo: si el camino es exactamente el rectángulo que
            // acaba de añadirse (5 segmentos) se limpia sin pintar; si venía
            // abierto de antes, se pinta como un relleno normal.
            if (it->camino.n == 5 && !e->hay_w)
                pinta(it, 0, 0, 0, REGLA_NO_CERO);
            else
                pinta(it, 1, 0, 0, c->v[0] != 0 ? REGLA_PAR : REGLA_NO_CERO);
            clip_valido = 0;
            break;
        case CR_GROSOR:
            e->grosor = c->v[0];
            e->ultimo_eg = NULL;
            break;
        case CR_COLOR_R:
            e->relleno = c->n_v == 1 ? color_gris(c->v[0])
                                    : color_de_rgb(c->v[0], c->v[1], c->v[2]);
            e->hay_patron_r = 0;
            memset(&e->esp_relleno, 0, sizeof e->esp_relleno);
            e->esp_relleno.tipo = c->n_v == 1 ? ESP_GRIS : ESP_RGB;
            e->esp_relleno.componentes = c->n_v == 1 ? 1 : 3;
            break;
        case CR_COLOR_T:
            e->trazo = c->n_v == 1 ? color_gris(c->v[0])
                                   : color_de_rgb(c->v[0], c->v[1], c->v[2]);
            e->hay_patron_t = 0;
            memset(&e->esp_trazo, 0, sizeof e->esp_trazo);
            e->esp_trazo.tipo = c->n_v == 1 ? ESP_GRIS : ESP_RGB;
            e->esp_trazo.componentes = c->n_v == 1 ? 1 : 3;
            break;
        case CR_CS_R:
            memset(&e->esp_relleno, 0, sizeof e->esp_relleno);
            e->esp_relleno.tipo = ESP_RGB;
            e->esp_relleno.componentes = 3;
            e->relleno = (Color){0, 0, 0, 1};
            e->hay_patron_r = 0;
            break;
        case CR_CS_T:
            memset(&e->esp_trazo, 0, sizeof e->esp_trazo);
            e->esp_trazo.tipo = ESP_RGB;
            e->esp_trazo.componentes = 3;
            e->trazo = (Color){0, 0, 0, 1};
            e->hay_patron_t = 0;
            break;
        case CR_GUION: {
            int nd = (int)c->n_v - 1;
            if (nd < 0) nd = 0;
            if (nd > 4) nd = 4;
            e->fase = c->v[0];
            estado_fijar_guion(e, nd > 0 ? c->v + 1 : NULL, nd);
            e->ultimo_eg = NULL;
            break;
        }
        case CR_CLIP:
            e->hay_w = 1;
            e->regla_w = REGLA_NO_CERO;
            clip_valido = 0;
            break;
        case CR_CLIP_PAR:
            e->hay_w = 1;
            e->regla_w = REGLA_PAR;
            clip_valido = 0;
            break;
        case CR_TRAMO_SERIE: {
            size_t bt_ini = (size_t)c->v[0];
            size_t bt_fin = (size_t)c->v[1];
            if (it->n_marcos == 1 && bt_fin > bt_ini) {
                it->marcos[0].lex.pos = bt_ini;
                bucle_hasta(it, bt_fin);
                it->marcos[0].lex.pos = bt_fin;
            }
            clip_valido = 0;
            break;
        }
        }
        if (it->error != A_OK) break;
    }
    it->operaciones += b->total_ops;
    if (it->error != A_OK) return;
    if (b->texto_cambiado) {
        // tm/tlm los fija el propio bloque (BT los reinicia), así que valen
        // aunque el tramo no haya fijado fuente. tam_fuente y la fuente solo
        // si hubo Tf: si no, se conservan los vivos (otro tramo pudo fijarlos).
        e->tm = b->tm;
        e->tlm = b->tlm;
        if (b->tf_usado) {
            e->tam_fuente = b->tam_fuente;
            memcpy(e->fuente, it->cache_tf_nombre, it->cache_tf_len + 1);
            e->fuente_obj = it->cache_tf_obj;
            e->ultimo_eg = NULL;
        }
    }
}

// Reparte una ola desde ola_ini en tramos cortando en límites de sentencia, los
// interpreta en paralelo y los reproduce en orden. Todo lo que no sea rápido
// se rehace en serie con bucle_hasta(). Devuelve el final real de la ola (el
// corte seguro del último tramo), ya reproducido.
static size_t procesa_ola(Interprete *it, const uint8_t *datos, size_t ola_ini, size_t n,
                          ContPool *pool, Bloque *bs, size_t *n_ok, size_t *n_fb) {
    Instantanea s;
    memset(&s, 0, sizeof s);
    s.ctm = it->estado.ctm;
    s.tm = it->estado.tm;
    s.tlm = it->estado.tlm;
    s.modo_render = it->estado.modo_render;
    s.tam_fuente = it->estado.tam_fuente;
    s.escala_h = it->estado.escala_h;
    s.tf_ptr = it->cache_tf_ptr;
    s.tf_len = it->cache_tf_len;
    s.tf_obj = it->cache_tf_obj;
    s.tf_rec = it->cache_tf_rec;
    if (it->cache_tf_ptr) memcpy(s.tf_nombre, it->cache_tf_nombre, sizeof s.tf_nombre);
    s.escala_disp = escala_disp_de(it);
    s.hay_w = it->estado.hay_w;
    s.hay_camino = it->camino.n > 0;
    s.extremo = it->estado.extremo;
    s.ctm_esc = fmax(hypot(s.ctm.a, s.ctm.b), hypot(s.ctm.c, s.ctm.d)) * s.escala_disp;

    int n_hilos = pool->n_trab + 1;
    int n_tram = n_hilos > 1 ? n_hilos * 3 : 1;
    if (n_tram > MAX_TRAMOS_OLA) n_tram = MAX_TRAMOS_OLA;
    int real = 0;
    size_t pos = ola_ini;
    size_t ola_bytes = (size_t)n_tram * OLA_TRAMO_BYTES;
    size_t ola_tope = ola_ini + ola_bytes;
    if (ola_tope < ola_ini || ola_tope > n) ola_tope = n;
    size_t paso = (ola_tope - ola_ini) / (size_t)n_tram;
    if (paso == 0) paso = 1;
    for (int k = 0; k < n_tram && pos < ola_tope; k++) {
        size_t objetivo = (k == n_tram - 1) ? ola_tope : pos + paso;
        if (objetivo < pos || objetivo > ola_tope) objetivo = ola_tope;
        size_t op_end = 0;
        size_t fin_k = corte_local(datos, objetivo, n, &op_end);
        int usado_local = (fin_k > pos && fin_k <= n);
        if (!usado_local) {
            fin_k = corte_seguro(datos, pos, objetivo, n);
            op_end = fin_k;
        }
        if (fin_k <= pos || fin_k > n) {
            fin_k = n;
            op_end = n;
            usado_local = 0;
        }
        Bloque *b = &bs[real++];
        CmdRapido *cmds_keep = b->cmds;
        size_t cap_keep = b->cap_cmds;
        memset(b, 0, sizeof *b);
        b->cmds = cmds_keep;
        b->cap_cmds = cap_keep;
        b->datos = datos;
        b->snap = &s;
        b->ini = pos;
        b->fin = fin_k;
        b->fin_op_end = op_end;
        b->corte_local_usado = usado_local;
        b->tm = s.tm;
        b->tlm = s.tlm;
        b->tam_fuente = s.tam_fuente;
        pos = fin_k;
    }

    if (pool->n_trab > 0 && real > 1) {
        int activos = real - 1;
        if (activos > pool->n_trab) activos = pool->n_trab;
        pthread_mutex_lock(&pool->mutex);
        pool->bs = bs;
        pool->real = real;
        pool->activos = activos;
        pool->terminados = 0;
        atomic_store_explicit(&pool->siguiente, 0, memory_order_relaxed);
        pool->gen++;
        pthread_cond_broadcast(&pool->cv_ini);
        pthread_mutex_unlock(&pool->mutex);
        // El hilo principal roba tramos junto a los trabajadores hasta vaciar la ola.
        for (;;) {
            int k = atomic_fetch_add_explicit(&pool->siguiente, 1, memory_order_relaxed);
            if (k >= real) break;
            if (analiza_tramo(datos, &bs[k], &s) != 0) bs[k].fallback = 1;
        }
        pthread_mutex_lock(&pool->mutex);
        while (pool->terminados < pool->activos)
            pthread_cond_wait(&pool->cv_fin, &pool->mutex);
        pthread_mutex_unlock(&pool->mutex);
    } else {
        // Sin trabajadores (o un solo tramo) todo se hace aquí, en orden: el
        // resultado nunca depende del reparto.
        for (int k = 0; k < real; k++)
            if (analiza_tramo(datos, &bs[k], &s) != 0) bs[k].fallback = 1;
    }

    // Reproduce en orden verificando por inducción cada frontera local.
    size_t cursor = ola_ini;
    for (int k = 0; k < real; k++) {
        if (it->error != A_OK || it->n_marcos != 1) break;
        if (bs[k].ini == cursor && bloque_rapido_ok(it, &bs[k], &s)) {
            (*n_ok)++;
            reproduce(it, &bs[k]);
            cursor = bs[k].fin;
            if (it->error == A_OK) it->marcos[0].lex.pos = cursor;
        } else {
            (*n_fb)++;
            size_t fin_real = bs[k].fin;
            int desinc = 0;
            if (bs[k].corte_local_usado) {
                size_t obj_chk = bs[k].fin_op_end > cursor ? bs[k].fin_op_end - 1 : cursor;
                size_t check = corte_seguro(datos, cursor, obj_chk, n);
                if (check != bs[k].fin_op_end) {
                    fin_real = (check > cursor && check <= n) ? check : n;
                    desinc = 1;
                }
            }
            if (fin_real <= cursor || fin_real > n) fin_real = n;
            bucle_hasta(it, fin_real);
            cursor = fin_real;
            if (it->error == A_OK) it->marcos[0].lex.pos = cursor;
            if (desinc) break;
        }
    }
    return cursor;
}

// Recorre el flujo en olas paralelas mientras el marco de página siga siendo el
// único abierto; luego el intérprete general termina el resto y cierra.
static void bucle_paralelo(Interprete *it, const uint8_t *datos, size_t n, int nucleos,
                           size_t pos_ini) {
    ContPool pool;
    int nt = nucleos > MAX_TRABAJADORES ? MAX_TRABAJADORES : nucleos;
    pool_inicia(&pool, nt);
    Bloque bs[MAX_TRAMOS_OLA];
    memset(bs, 0, sizeof bs);
    size_t pos = pos_ini;
    size_t n_olas = 0, n_ok = 0, n_fb = 0, olas_fb = 0;
    while (pos < n && it->error == A_OK && it->n_marcos == 1) {
        size_t ok_antes = n_ok, fb_antes = n_fb;
        size_t fin = procesa_ola(it, datos, pos, n, &pool, bs, &n_ok, &n_fb);
        if (fin <= pos) fin = n;  // nunca debería: evita un bucle sin avance
        pos = fin;
        n_olas++;
        // Una ola entera al camino lento (cebolla, puentes del ovillo) no dice
        // nada de la siguiente: hay flujos con tramos mixtos (el abismo alterna
        // manzanas rápidas y rótulos de texto). Solo se abandona el paralelo
        // tras tres olas seguidas sin ningún tramo rápido y sin haber tenido
        // nunca uno, para que el resto lo haga bucle() en serie.
        if (n_ok == ok_antes && n_fb > fb_antes)
            olas_fb++;
        else
            olas_fb = 0;
        if (n_ok == 0 && olas_fb >= 3) break;
    }
    for (int k = 0; k < MAX_TRAMOS_OLA; k++) {
        free(bs[k].cmds);
        bs[k].cmds = NULL;
    }
    pool_cierra(&pool);
    if (it->n_marcos == 1) {
        if (it->error == A_OK) it->marcos[0].lex.pos = pos;
        bucle(it);
    }
    if (getenv("ANACLETO_TRAZA") != NULL)
        fprintf(stderr, "contenido_par: bytes=%zu olas=%zu ok=%zu fb=%zu\n", n, n_olas,
                n_ok, n_fb);
}

// ------------------------------------------------------------------ ciclo de vida

// Evaluador de funciones tipo 4 para color.c. Se decodifica el flujo, se
// interpreta con el JIT de respaldo y se libera; color.c lo llama al construir
// sus tablas de 256 entradas, no por píxel.
static int eval_func4_color(void *ctx, const PdfObj *funcion, int nin, const float *in,
                            int nout, float *out) {
    (void)ctx;
    if (!funcion || nin < 0 || nout < 0 || nin > 64 || nout > 64) return 0;
    size_t n = 0;
    uint8_t *codigo = pdf_stream(funcion, &n);
    if (!codigo) return 0;
    double entrada[64], salida[64];
    for (int i = 0; i < nin; i++) entrada[i] = in[i];
    for (int i = 0; i < nout; i++) salida[i] = 0.0;
    int ok = jit_interpretar(codigo, n, entrada, nin, salida, nout) == 0;
    free(codigo);
    if (!ok) return 0;
    for (int i = 0; i < nout; i++) out[i] = (float)salida[i];
    return 1;
}

static void inicia(Interprete *it, PdfDoc *doc, const Dispositivo *disp, void *ctx,
                   const AjustesContenido *ajustes) {
    memset(it, 0, sizeof *it);
    it->doc = doc;
    it->disp = disp;
    it->ctx = ctx;
    it->estado.ctm = matriz_identidad();
    it->estado.tm = matriz_identidad();
    it->estado.tlm = matriz_identidad();
    it->estado.patron_r_ctm = matriz_identidad();
    it->estado.patron_t_ctm = matriz_identidad();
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
    it->estado.tk = 1;
    it->camino.caja = rect_vacio();
    it->caja_clip = (Rect){-INFINITY, -INFINITY, INFINITY, INFINITY};
    it->limite_operaciones = ajustes && ajustes->limite_operaciones > 0
                                 ? ajustes->limite_operaciones
                                 : CONTENIDO_OPERACIONES_POR_DEFECTO;
    it->profundidad_maxima = ajustes && ajustes->profundidad_maxima > 0
                                 ? ajustes->profundidad_maxima
                                 : CONTENIDO_PROFUNDIDAD_POR_DEFECTO;
    // color.c necesita el evaluador de funciones tipo 4 antes de construir
    // cualquier espacio (Separation, DeviceN, Lab...).
    color_funcion4(eval_func4_color, NULL);
    it->error = A_OK;
}

static void termina(Interprete *it) {
    it->cerrando = 1;
    cierra_bt_ko(it);
    while (it->n_marcos > 0) cierra_marco(it);
    estado_restaurar_hasta(it, 0);
    guion_largo_unref(it->estado.guion_largo);
    it->estado.guion_largo = NULL;
    free(it->clip_texto_buf);
    it->clip_texto_buf = NULL;
    it->clip_texto_cap = 0;
    it->clip_texto.seg = NULL;
    it->clip_texto.cap = 0;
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
    // Los espacios de color y las capas opcionales viven hasta aquí: q/Q pudo
    // restaurar estados que los referencian y no deben soltarse antes.
    for (int i = 0; i < it->n_colores; i++) color_espacio_libre(it->colores[i].cs);
    free(it->colores);
    it->colores = NULL;
    it->n_colores = it->cap_colores = 0;
    for (int i = 0; i < it->n_cmaps; i++)
        if (it->cmaps[i].cmap) cmap_libre(it->cmaps[i].cmap);
    free(it->cmaps);
    it->cmaps = NULL;
    it->n_cmaps = it->cap_cmaps = 0;
    free((void *)it->oc_ocultos);
    free((void *)it->oc_visibles);
    it->oc_ocultos = it->oc_visibles = NULL;
    it->n_oc_ocultos = it->cap_oc_ocultos = 0;
    it->n_oc_visibles = it->cap_oc_visibles = 0;
    free(it->marcos);
    free(it->pila_estado);
    free(it->form_memo);
    it->marcos = NULL;
    it->pila_estado = NULL;
    it->form_memo = NULL;
    it->form_memo_cap = 0;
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
    carga_ocg(&it, documento);
    Rect caja = pdf_pagina_caja(pagina);
    if (!rect_vacio_p(caja)) it.caja_clip = caja;
    const PdfObj *recursos = resuelve(&it, pdf_pagina_recursos(pagina));
    size_t n_contenido = 0;
    uint8_t *contenido = pdf_pagina_contenido(pagina, &n_contenido);
    if (contenido && n_contenido)
        empuja_marco(&it, contenido, n_contenido, recursos, 0, 0, 0, 0, 0, 0);
    if (contenido && n_contenido >= ((size_t)4 << 20) && it.n_marcos == 1 &&
        !it.marcos[0].tiene_default_cs) {
        int nucleos = cont_nucleos();
        if (nucleos > 1 && it.n_marcos == 1) {
            // Calentar el estado antes de la primera ola: ejecuta en serie un
            // trozo corto (1 J 1 j, relleno de fondo, un BT ... Tf ... ET) para
            // que la caché de Tf y el espacio de relleno ya estén fijados y los
            // trabajadores no fallen por un estado que aún no existía.
            size_t pos_ini = 0;
            size_t warm_end = corte_seguro(contenido, 0, 4096, n_contenido);
            if (warm_end > 0 && warm_end < n_contenido) {
                bucle_hasta(&it, warm_end);
                // Pase lo que pase, lo anterior ya se ejecutó: no se puede
                // volver a empezar en 0.
                pos_ini = warm_end;
                if (it.error == A_OK && it.n_marcos == 1)
                    it.marcos[0].lex.pos = warm_end;
            }
            bucle_paralelo(&it, contenido, n_contenido, nucleos, pos_ini);
        } else {
            bucle(&it);
        }
    } else {
        bucle(&it);
    }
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
