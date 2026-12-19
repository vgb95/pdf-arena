// pdf.c: núcleo del documento PDF de Anacleto.
//
// Abre el fichero con mmap y nunca lo copia entero: el gigapixel pesa 2,5 GB y
// solo se leen los trozos que se piden. Resuelve objetos por la tabla xref
// (clásica, en flujo o encadenada por /Prev), repara lo básico si la tabla está
// rota, decodifica los filtros habituales y da acceso a las páginas.
//
// Ataca a los monstruos por donde más duele:
// - gigapixel: mmap del fichero y decodificación solo cuando se pide el flujo.
// - infinito: millones de objetos en object streams (índice /N /First) y un
//   árbol de páginas recorrido con pila propia, nunca con la del proceso.
// - babel: object streams y cadenas de xref con /Prev.
//
// Todo lo que puede ser enorme es de 64 bits (desplazamientos, longitudes y
// contadores). La profundidad de anidamiento está limitada y los objetos se
// leen con una pila explícita, no con recursión. Los objetos viven en una arena
// del documento y solo se liberan en pdf_cerrar.

#if defined(__APPLE__)
#ifndef _DARWIN_C_SOURCE
#define _DARWIN_C_SOURCE 1
#endif
#else
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#endif

#include "pdf.h"

#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <sys/sysctl.h>
#endif

#include "inflar.h"

// ------------------------------------------------------------------ límites

// Cotas de cordura contra ficheros hostiles; no son parámetros de la arena.
#define PDF_PROFUNDIDAD_MAX 256              // anidamiento de arrays y diccionarios
#define PDF_OBJETOS_MAX ((size_t)16 << 20)   // entradas de la tabla xref (16 M)
#ifdef ANACLETO_PRUEBAS
// En las pruebas el tope baja: así se puede provocar sin reservar gigabytes.
#define PDF_DESCOMPRIMIDO_MAX ((size_t)1 << 20)  // bytes de un flujo decodificado
#else
#define PDF_DESCOMPRIMIDO_MAX ((size_t)8 << 30)  // bytes de un flujo decodificado
#endif
#define PDF_OBJSTM_BYTES_MAX ((size_t)48 << 20)   // caché LRU de object streams
#define PDF_OBJSTM_ENTRADAS_MAX 1024
#define PDF_OBJSTM_HASH 2048  // potencia de 2 >= 2 * PDF_OBJSTM_ENTRADAS_MAX
#define PDF_SECCIONES_XREF_MAX 256
#define PDF_PASOS_RESOLVER_MAX 64
#define PDF_ANCESTROS_MAX ((size_t)4 << 20)
#define PDF_BUSQUEDA_ENDSTREAM ((size_t)64 << 20)
#define PDF_DECODIFICANDO_MAX 16

// Índice plano del árbol de páginas: se construye cuando localizar una página
// ya ha decodificado más de PDF_INDICE_UMBRAL object streams. Sus cotas son de
// 64 bits donde pueden crecer con el documento.
#define PDF_INDICE_UMBRAL 32
#define PDF_INDICE_BYTES_MAX ((uint64_t)256 << 20)   // memoria del índice
#define PDF_INDICE_NODOS_MAX ((uint32_t)8 << 20)     // nodos /Pages indexados
#define PDF_INDICE_ESTADOS_MAX ((uint32_t)1 << 18)   // estados heredados distintos
#define PDF_INDICE_DIRECTOS_MAX ((size_t)1 << 20)    // nodos directos visitados
#define PDF_DESCENSO_ENTRADAS_MAX ((size_t)4 << 20)  // entradas de la caché de descenso

// ------------------------------------------------------------------ arena

// Arena por documento: bloques grandes, sin liberar nada hasta el final. Los
// PdfObj, sus arrays, diccionarios, nombres y cadenas se reservan aquí; así no
// hay propiedad compartida que romper ni liberaciones por objeto.
typedef struct Bloque {
    struct Bloque *siguiente;
    size_t capacidad;
    size_t usado;
} Bloque;

typedef struct {
    Bloque *primero;
    Bloque *ultimo;
} Arena;

#define ARENA_ALINEACION ((size_t)16)

static size_t arena_cabecera(void) {
    return (sizeof(Bloque) + ARENA_ALINEACION - 1) & ~(ARENA_ALINEACION - 1);
}

static void *arena_alloc(Arena *a, size_t n) {
    if (n == 0) n = 1;
    if (n > SIZE_MAX - ARENA_ALINEACION) return NULL;
    n = (n + ARENA_ALINEACION - 1) & ~(ARENA_ALINEACION - 1);
    Bloque *b = a->ultimo;
    if (!b || n > b->capacidad - b->usado) {
        if (n > SIZE_MAX - arena_cabecera()) return NULL;
        size_t capacidad = n > ((size_t)64 << 10) ? n : ((size_t)64 << 10);
        Bloque *nuevo = malloc(arena_cabecera() + capacidad);
        if (!nuevo) return NULL;
        nuevo->siguiente = NULL;
        nuevo->capacidad = capacidad;
        nuevo->usado = 0;
        if (a->ultimo) a->ultimo->siguiente = nuevo;
        else a->primero = nuevo;
        a->ultimo = nuevo;
        b = nuevo;
    }
    void *p = (uint8_t *)b + arena_cabecera() + b->usado;
    b->usado += n;
    memset(p, 0, n);
    return p;
}

static void arena_liberar(Arena *a) {
    Bloque *b = a->primero;
    while (b) {
        Bloque *siguiente = b->siguiente;
        free(b);
        b = siguiente;
    }
    a->primero = a->ultimo = NULL;
}

// ------------------------------------------------------------------ tipos

typedef struct {
    char *clave;
    size_t n_clave;
    PdfObj *valor;
} PdfPar;

struct PdfObj {
    PdfDoc *doc;  // documento al que pertenece: permite resolver sin PdfDoc
    uint8_t tipo;
    union {
        int booleano;
        double numero;
        struct {
            char *p;
            size_t n;
        } nombre;
        struct {
            uint8_t *p;
            size_t n;
        } cadena;
        struct {
            PdfObj **v;
            size_t n, cap;
        } array;
        struct {
            PdfPar *v;
            size_t n, cap;
        } dic;
        struct {
            PdfObj *dic;
            size_t inicio, largo;
        } flujo;
        struct {
            int num, gen;
        } ref;
    } u;
};

// Una entrada de la tabla xref. tipo 0xFF es "sin fijar" mientras se leen las
// secciones: la primera sección (la más nueva) que la fija manda.
typedef struct {
    uint64_t desplazamiento;
    uint32_t objstm;
    uint32_t indice;
    uint16_t generacion;
    uint8_t tipo;  // 0 libre, 1 directo, 2 comprimido en object stream
} XrefEntrada;

// Entrada de la caché LRU de object streams ya decodificados.
typedef struct EntradaStm {
    uint32_t num;
    uint8_t *datos;
    size_t n;
    struct EntradaStm *ant, *sig;
    struct EntradaStm *h_sig;  // cadena en tabla hash lru_hash
} EntradaStm;

// Conjunto de punteros con sondeo lineal: corta ciclos y subárboles repetidos
// del árbol de páginas. Vive en el montón y se puede trasladar entre el
// recorrido y la caché del documento.
typedef struct {
    const PdfObj **claves;
    size_t capacidad;  // potencia de dos, o 0
    size_t ocupados;
} Conjunto;

// Atributos heredables ya reunidos al subir por /Parent: un campo a NULL (o su
// valor por defecto) significa que ningún ancestro lo ha fijado.
typedef struct {
    const PdfObj *media, *crop, *recursos;
    int rotacion, hay_rotacion;
    double userunit;
    int hay_userunit;
} Heredado;

struct PdfDoc {
    int fd;
    const uint8_t *datos;
    size_t tam;

    XrefEntrada *xref;
    size_t xref_n;

    PdfObj **objetos;     // caché por número de objeto
    uint8_t *resolviendo;  // 1 mientras se resuelve: corta ciclos
    int profundidad;      // anidamiento de resoluciones en curso

    size_t cabecera_pdf;  // desplazamiento del %PDF- si no está al principio
    PdfObj *raiz_ref;     // referencia (o dict) del catálogo
    PdfObj *catalogo;
    PdfObj *raiz;         // /Pages del catálogo

    int cifrado;
    int reparado;
    int xref_permite_libre;  // un /XRefStm híbrido puede rellenar entradas libres

    Arena arena;

    EntradaStm *lru_cabeza, *lru_cola;
    EntradaStm *lru_hash[PDF_OBJSTM_HASH];
    size_t lru_bytes;
    int lru_cuenta;

    // Object streams que se están decodificando: si /Length depende de un
    // objeto del mismo stream, la segunda decodificación se corta.
    uint32_t decodificando[PDF_DECODIFICANDO_MAX];
    int n_decodificando;
    uint64_t objstm_decodificados;  // object streams decodificados (64 bits)

    // Última página localizada: al pedir páginas crecientes el recorrido
    // continúa desde aquí en vez de volver a la raíz. `vistos` se conserva
    // para no contar dos veces un subárbol repetido al reanudar.
    int descenso_valido;
    int descenso_pagina;
    const PdfObj **descenso_pila;
    size_t descenso_n, descenso_cap;
    Conjunto descenso_vistos;
    int paginas_total;  // total de un recorrido completo, -1 si no se sabe

    // Índice plano del árbol de páginas: paginas[i] es el objeto de la página
    // i+1. Solo se construye si localizar una página decodifica demasiados
    // object streams (ver indice_construir).
    int indice_estado;  // 0 sin intentar, 1 construido, 2 descartado
    uint32_t *indice_paginas;
    int indice_n;
    // Herencia ya resuelta por página del índice: estado_pagina[i] indexa en
    // indice_estados y padre_pagina[i] es el /Parent con el que se calculó (se
    // valida al abrir la página). Nulos si no hay índice o no cupo.
    Heredado *indice_estados;
    uint32_t indice_n_estados;
    uint32_t *indice_pagina_padre;
    uint32_t *indice_pagina_estado;
    uint32_t raiz_num;  // objeto de /Pages en el catálogo (0 si directo)
};

// ------------------------------------------------------------------ utilidades

static const uint8_t *buscar_bytes(const uint8_t *p, size_t n, const uint8_t *aguja, size_t m) {
    size_t i = 0;
    if (m == 0) return p;
    while (i + m <= n) {
        const uint8_t *q = memchr(p + i, aguja[0], n - i - m + 1);
        if (!q) return NULL;
        i = (size_t)(q - p);
        if (memcmp(q, aguja, m) == 0) return q;
        i++;
    }
    return NULL;
}

static const uint8_t *buscar_bytes_atras(const uint8_t *p, size_t n, const char *aguja, size_t m) {
    if (n < m) return NULL;
    for (size_t i = n - m + 1; i > 0; i--) {
        if (memcmp(p + i - 1, aguja, m) == 0) return p + i - 1;
    }
    return NULL;
}

// ------------------------------------------------------------------ objetos

static PdfObj *obj_nuevo(PdfDoc *d, PdfTipo tipo) {
    PdfObj *o = arena_alloc(&d->arena, sizeof *o);
    if (!o) return NULL;
    o->doc = d;
    o->tipo = (uint8_t)tipo;
    return o;
}

static PdfObj *obj_bool(PdfDoc *d, int v) {
    PdfObj *o = obj_nuevo(d, PDF_BOOL);
    if (o) o->u.booleano = v ? 1 : 0;
    return o;
}

static PdfObj *obj_num(PdfDoc *d, double v) {
    PdfObj *o = obj_nuevo(d, PDF_NUM);
    if (o) o->u.numero = v;
    return o;
}

// Referencia indirecta. NULL si el número no es válido (el analizador lo
// convierte en null) o si no hay memoria.
static PdfObj *obj_ref(PdfDoc *d, long long num, long long gen) {
    if (num <= 0 || num > INT_MAX) return NULL;
    if (gen < 0) gen = 0;
    if (gen > 65535) gen = 65535;  // la generación no se usa al resolver
    PdfObj *o = obj_nuevo(d, PDF_REF);
    if (o) {
        o->u.ref.num = (int)num;
        o->u.ref.gen = (int)gen;
    }
    return o;
}

static int array_agregar(PdfDoc *d, PdfObj *a, PdfObj *x) {
    if (a->u.array.n == a->u.array.cap) {
        size_t cap = a->u.array.cap ? a->u.array.cap * 2 : 8;
        if (cap < a->u.array.cap || cap > SIZE_MAX / sizeof(PdfObj *)) return 0;
        PdfObj **v = arena_alloc(&d->arena, cap * sizeof *v);
        if (!v) return 0;
        if (a->u.array.n) memcpy(v, a->u.array.v, a->u.array.n * sizeof *v);
        a->u.array.v = v;
        a->u.array.cap = cap;
    }
    a->u.array.v[a->u.array.n++] = x;
    return 1;
}

static int dict_poner(PdfDoc *d, PdfObj *o, char *clave, size_t n_clave, PdfObj *valor) {
    if (o->u.dic.n == o->u.dic.cap) {
        size_t cap = o->u.dic.cap ? o->u.dic.cap * 2 : 8;
        if (cap < o->u.dic.cap || cap > SIZE_MAX / sizeof(PdfPar)) return 0;
        PdfPar *v = arena_alloc(&d->arena, cap * sizeof *v);
        if (!v) return 0;
        if (o->u.dic.n) memcpy(v, o->u.dic.v, o->u.dic.n * sizeof *v);
        o->u.dic.v = v;
        o->u.dic.cap = cap;
    }
    o->u.dic.v[o->u.dic.n++] = (PdfPar){clave, n_clave, valor};
    return 1;
}

// Busca una clave sin resolver referencias (para trailer, /Length y /Prev,
// donde la resolución aún no está disponible).
static const PdfObj *dict_buscar(const PdfObj *dic, const char *clave, size_t n_clave) {
    if (dic && dic->tipo == PDF_STREAM) dic = dic->u.flujo.dic;
    if (!dic || dic->tipo != PDF_DIC) return NULL;
    const PdfObj *v = NULL;
    for (size_t i = 0; i < dic->u.dic.n; i++) {
        if (dic->u.dic.v[i].n_clave == n_clave &&
            memcmp(dic->u.dic.v[i].clave, clave, n_clave) == 0)
            v = dic->u.dic.v[i].valor;  // la última aparición manda
    }
    return v;
}

static const PdfObj *dict_buscar_texto(const PdfObj *dic, const char *clave) {
    return dict_buscar(dic, clave, strlen(clave));
}

static long long numero_directo(const PdfObj *dic, const char *clave) {
    const PdfObj *o = dict_buscar_texto(dic, clave);
    if (!o || o->tipo != PDF_NUM) return -1;
    double v = o->u.numero;
    if (!(v >= 0 && isfinite(v) && v < 9e18)) return -1;
    return (long long)v;
}

// ------------------------------------------------------------------ tokenizador

typedef struct {
    PdfDoc *doc;
    const uint8_t *p;
    size_t n;
    size_t pos;
} Lector;

typedef enum {
    TK_FIN = 0,
    TK_NUM,
    TK_NOMBRE,
    TK_CADENA,
    TK_HEX,
    TK_ARRAY_ABRE,
    TK_ARRAY_CIERRA,
    TK_DICT_ABRE,
    TK_DICT_CIERRA,
    TK_PALABRA
} TipoToken;

typedef struct {
    TipoToken tipo;
    const uint8_t *p;
    size_t n;
    double numero;
    int entero;
    long long ent;
} Token;

static int es_blanco(uint8_t c) {
    return c == 0 || c == 9 || c == 10 || c == 12 || c == 13 || c == 32;
}

static int es_delimitador(uint8_t c) {
    return es_blanco(c) || c == '(' || c == ')' || c == '<' || c == '>' || c == '[' ||
           c == ']' || c == '{' || c == '}' || c == '/' || c == '%';
}

static void saltar_blancos(Lector *l) {
    while (l->pos < l->n) {
        uint8_t c = l->p[l->pos];
        if (es_blanco(c)) {
            l->pos++;
        } else if (c == '%') {
            while (l->pos < l->n && l->p[l->pos] != '\n' && l->p[l->pos] != '\r') l->pos++;
        } else {
            break;
        }
    }
}

static int analizar_numero(const uint8_t *p, size_t n, Token *t) {
    if (n == 0 || n >= 64) return 0;
    char tmp[64];
    memcpy(tmp, p, n);
    tmp[n] = 0;
    size_t i = 0;
    if (tmp[i] == '+' || tmp[i] == '-') i++;
    size_t digitos = 0;
    int punto = 0, exponente = 0;
    while (tmp[i] >= '0' && tmp[i] <= '9') {
        i++;
        digitos++;
    }
    if (tmp[i] == '.') {
        punto = 1;
        i++;
        while (tmp[i] >= '0' && tmp[i] <= '9') {
            i++;
            digitos++;
        }
    }
    if (digitos == 0) return 0;
    if (tmp[i] == 'e' || tmp[i] == 'E') {
        exponente = 1;
        i++;
        if (tmp[i] == '+' || tmp[i] == '-') i++;
        size_t e = 0;
        while (tmp[i] >= '0' && tmp[i] <= '9') {
            i++;
            e++;
        }
        if (e == 0) return 0;
    }
    if (tmp[i] != 0) return 0;
    char *fin = NULL;
    t->numero = strtod(tmp, &fin);
    if (!fin || *fin) return 0;
    t->entero = 0;
    if (!punto && !exponente) {
        fin = NULL;
        long long v = strtoll(tmp, &fin, 10);
        if (fin && *fin == 0) {
            t->entero = 1;
            t->ent = v;
        }
    }
    return isfinite(t->numero);
}

static int leer_token(Lector *l, Token *t) {
    for (;;) {
        memset(t, 0, sizeof *t);
        saltar_blancos(l);
        if (l->pos >= l->n) {
            t->tipo = TK_FIN;
            return 0;
        }
        const uint8_t *p = l->p;
        size_t i = l->pos;
        uint8_t c = p[i];
        if (c == '[') {
            l->pos = i + 1;
            t->tipo = TK_ARRAY_ABRE;
            return 1;
        }
        if (c == ']') {
            l->pos = i + 1;
            t->tipo = TK_ARRAY_CIERRA;
            return 1;
        }
        if (c == '<') {
            if (i + 1 < l->n && p[i + 1] == '<') {
                l->pos = i + 2;
                t->tipo = TK_DICT_ABRE;
                return 1;
            }
            size_t j = i + 1;
            while (j < l->n && p[j] != '>') j++;
            t->tipo = TK_HEX;
            t->p = p + i + 1;
            t->n = j - (i + 1);
            l->pos = j < l->n ? j + 1 : j;
            return 1;
        }
        if (c == '>') {
            l->pos = (i + 1 < l->n && p[i + 1] == '>') ? i + 2 : i + 1;
            t->tipo = TK_DICT_CIERRA;
            return 1;
        }
        if (c == '(') {
            size_t j = i + 1;
            int nivel = 1;
            while (j < l->n) {
                uint8_t x = p[j];
                if (x == '\\') {
                    j += (j + 1 < l->n) ? 2 : 1;
                    continue;
                }
                if (x == '(') nivel++;
                else if (x == ')') {
                    nivel--;
                    if (nivel == 0) break;
                }
                j++;
            }
            t->tipo = TK_CADENA;
            t->p = p + i + 1;
            t->n = j - (i + 1);
            l->pos = j < l->n ? j + 1 : j;
            return 1;
        }
        if (c == '/') {
            size_t j = i + 1;
            while (j < l->n && !es_delimitador(p[j])) j++;
            t->tipo = TK_NOMBRE;
            t->p = p + i + 1;
            t->n = j - (i + 1);
            l->pos = j;
            return 1;
        }
        if (c == ')' || c == '{' || c == '}') {  // basura suelta: se salta
            l->pos = i + 1;
            continue;
        }
        size_t j = i;
        while (j < l->n && !es_delimitador(p[j])) j++;
        t->p = p + i;
        t->n = j - i;
        l->pos = j;
        if (analizar_numero(t->p, t->n, t)) {
            t->tipo = TK_NUM;
            return 1;
        }
        t->tipo = TK_PALABRA;
        return 1;
    }
}

static int palabra_es(const Token *t, const char *s) {
    size_t n = strlen(s);
    return t->tipo == TK_PALABRA && t->n == n && memcmp(t->p, s, n) == 0;
}

// ------------------------------------------------------------------ cadenas y nombres

static int hex_digito(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static char *nombre_decodificar(Arena *a, const uint8_t *p, size_t n, size_t *largo) {
    char *s = arena_alloc(a, n + 1);
    if (!s) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        int h1 = p[i] == '#' && i + 2 < n ? hex_digito(p[i + 1]) : -1;
        int h2 = h1 >= 0 ? hex_digito(p[i + 2]) : -1;
        if (h1 >= 0 && h2 >= 0) {
            s[k++] = (char)(h1 * 16 + h2);
            i += 2;
        } else {
            s[k++] = (char)p[i];
        }
    }
    s[k] = 0;
    if (largo) *largo = k;
    return s;
}

static uint8_t *cadena_decodificar(Arena *a, const uint8_t *p, size_t n, size_t *largo) {
    uint8_t *s = arena_alloc(a, n + 1);
    if (!s) return NULL;
    size_t k = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = p[i];
        if (c != '\\') {
            s[k++] = c;
            continue;
        }
        if (++i >= n) break;
        c = p[i];
        switch (c) {
            case 'n': s[k++] = '\n'; break;
            case 'r': s[k++] = '\r'; break;
            case 't': s[k++] = '\t'; break;
            case 'b': s[k++] = '\b'; break;
            case 'f': s[k++] = '\f'; break;
            case '(':
            case ')':
            case '\\': s[k++] = c; break;
            case '\r':
                if (i + 1 < n && p[i + 1] == '\n') i++;
                break;
            case '\n': break;
            default:
                if (c >= '0' && c <= '7') {
                    int v = c - '0';
                    for (int j = 0; j < 2 && i + 1 < n && p[i + 1] >= '0' && p[i + 1] <= '7'; j++)
                        v = v * 8 + (p[++i] - '0');
                    s[k++] = (uint8_t)v;
                } else {
                    s[k++] = c;
                }
        }
    }
    if (largo) *largo = k;
    return s;
}

static uint8_t *cadena_hex_decodificar(Arena *a, const uint8_t *p, size_t n, size_t *largo) {
    uint8_t *s = arena_alloc(a, n / 2 + 1);
    if (!s) return NULL;
    size_t k = 0;
    int alto = -1;
    for (size_t i = 0; i < n; i++) {
        if (es_blanco(p[i])) continue;
        int v = hex_digito(p[i]);
        if (v < 0) continue;  // basura entre los dígitos: se ignora
        if (alto < 0) {
            alto = v;
        } else {
            s[k++] = (uint8_t)(alto * 16 + v);
            alto = -1;
        }
    }
    if (alto >= 0) s[k++] = (uint8_t)(alto * 16);
    if (largo) *largo = k;
    return s;
}

// ------------------------------------------------------------------ lectura de valores

static PdfObj *obj_nombre(PdfDoc *d, const uint8_t *p, size_t n) {
    size_t largo = 0;
    char *s = nombre_decodificar(&d->arena, p, n, &largo);
    if (!s) return NULL;
    PdfObj *o = obj_nuevo(d, PDF_NOMBRE);
    if (!o) return NULL;
    o->u.nombre.p = s;
    o->u.nombre.n = largo;
    return o;
}

static PdfObj *obj_cadena(PdfDoc *d, const uint8_t *p, size_t n) {
    size_t largo = 0;
    uint8_t *s = cadena_decodificar(&d->arena, p, n, &largo);
    if (!s) return NULL;
    PdfObj *o = obj_nuevo(d, PDF_CADENA);
    if (!o) return NULL;
    o->u.cadena.p = s;
    o->u.cadena.n = largo;
    return o;
}

static PdfObj *obj_cadena_hex(PdfDoc *d, const uint8_t *p, size_t n) {
    size_t largo = 0;
    uint8_t *s = cadena_hex_decodificar(&d->arena, p, n, &largo);
    if (!s) return NULL;
    PdfObj *o = obj_nuevo(d, PDF_CADENA);
    if (!o) return NULL;
    o->u.cadena.p = s;
    o->u.cadena.n = largo;
    return o;
}

// Un marco de la pila del analizador: el contenedor abierto y, si es un
// diccionario, la clave pendiente de valor.
typedef struct {
    PdfObj *contenedor;
    char *clave;
    size_t n_clave;
} Marco;

static int adjuntar(PdfDoc *d, Marco *m, PdfObj *o) {
    if (m->contenedor->tipo == PDF_ARRAY) return array_agregar(d, m->contenedor, o);
    if (!m->clave) {
        if (o->tipo != PDF_NOMBRE) return 0;
        m->clave = o->u.nombre.p;
        m->n_clave = o->u.nombre.n;
        return 1;
    }
    int r = dict_poner(d, m->contenedor, m->clave, m->n_clave, o);
    m->clave = NULL;
    m->n_clave = 0;
    return r;
}

// Lee un valor completo. Los contenedores se llevan en una pila explícita:
// nada de recursión, y un fichero hostil no puede desbordar la pila del proceso.
static PdfObj *leer_valor(Lector *l) {
    Marco pila[PDF_PROFUNDIDAD_MAX];
    int prof = 0;
    for (;;) {
        Token t;
        if (leer_token(l, &t) != 1) return NULL;
        PdfObj *o = NULL;
        switch (t.tipo) {
            case TK_ARRAY_ABRE:
                if (prof >= PDF_PROFUNDIDAD_MAX) return NULL;
                o = obj_nuevo(l->doc, PDF_ARRAY);
                if (!o) return NULL;
                pila[prof++] = (Marco){o, NULL, 0};
                continue;
            case TK_DICT_ABRE:
                if (prof >= PDF_PROFUNDIDAD_MAX) return NULL;
                o = obj_nuevo(l->doc, PDF_DIC);
                if (!o) return NULL;
                pila[prof++] = (Marco){o, NULL, 0};
                continue;
            case TK_ARRAY_CIERRA:
            case TK_DICT_CIERRA: {
                if (prof == 0) return NULL;
                Marco *m = &pila[prof - 1];
                int es_array = m->contenedor->tipo == PDF_ARRAY;
                if ((t.tipo == TK_ARRAY_CIERRA) != es_array) return NULL;
                if (!es_array && m->clave) return NULL;
                prof--;
                o = m->contenedor;
                break;
            }
            case TK_NOMBRE:
                o = obj_nombre(l->doc, t.p, t.n);
                break;
            case TK_CADENA:
                o = obj_cadena(l->doc, t.p, t.n);
                break;
            case TK_HEX:
                o = obj_cadena_hex(l->doc, t.p, t.n);
                break;
            case TK_NUM:
                if (t.entero) {
                    size_t guardado = l->pos;
                    Token t2;
                    if (leer_token(l, &t2) == 1 && t2.tipo == TK_NUM && t2.entero) {
                        Token t3;
                        if (leer_token(l, &t3) == 1 && palabra_es(&t3, "R")) {
                            o = obj_ref(l->doc, t.ent, t2.ent);
                            // Una referencia imposible (0 0 R, número fuera de
                            // rango) vale null: no se descarta el contenedor
                            // entero por un solo elemento.
                            if (!o) o = obj_nuevo(l->doc, PDF_NULL);
                            break;
                        }
                    }
                    l->pos = guardado;
                }
                o = obj_num(l->doc, t.numero);
                break;
            case TK_PALABRA:
                if (palabra_es(&t, "null")) o = obj_nuevo(l->doc, PDF_NULL);
                else if (palabra_es(&t, "true")) o = obj_bool(l->doc, 1);
                else if (palabra_es(&t, "false")) o = obj_bool(l->doc, 0);
                else return NULL;
                break;
            default:
                return NULL;
        }
        if (!o) return NULL;
        if (prof == 0) return o;
        if (!adjuntar(l->doc, &pila[prof - 1], o)) return NULL;
    }
}

// ------------------------------------------------------------------ flujos

static const PdfObj *resolver_numero(PdfDoc *d, int num);

static int hay_endstream(const PdfDoc *d, size_t pos, size_t fin) {
    for (int k = 0; k < 16 && pos < fin; k++) {
        uint8_t c = d->datos[pos];
        if (es_blanco(c)) pos++;
        else break;
    }
    return fin >= pos && fin - pos >= 9 && memcmp(d->datos + pos, "endstream", 9) == 0;
}

// Envuelve un diccionario ya leído en un objeto stream. La longitud sale de
// /Length si es creíble (número, cabe y le siguen endstream); si no, se busca
// endstream a partir de los datos.
static PdfObj *crear_flujo(PdfDoc *d, PdfObj *dic, size_t inicio, size_t fin_max) {
    if (inicio > fin_max || fin_max > d->tam) return NULL;
    size_t largo = 0;
    int conocida = 0;
    const PdfObj *lo = dict_buscar_texto(dic, "Length");
    if (lo && lo->tipo == PDF_REF) lo = pdf_resolver(d, lo);
    if (lo && lo->tipo == PDF_NUM) {
        double v = lo->u.numero;
        if (v >= 0 && isfinite(v) && v <= (double)(fin_max - inicio)) {
            size_t l = (size_t)v;
            if (hay_endstream(d, inicio + l, fin_max)) {
                largo = l;
                conocida = 1;
            }
        }
    }
    if (!conocida) {
        size_t disponible = fin_max - inicio;
        size_t tope = disponible > PDF_BUSQUEDA_ENDSTREAM ? inicio + PDF_BUSQUEDA_ENDSTREAM : fin_max;
        const uint8_t *q = buscar_bytes(d->datos + inicio, tope - inicio,
                                       (const uint8_t *)"endstream", 9);
        if (!q) return NULL;
        size_t fin = (size_t)(q - d->datos);
        while (fin > inicio && (d->datos[fin - 1] == '\n' || d->datos[fin - 1] == '\r')) fin--;
        largo = fin - inicio;
    }
    PdfObj *f = obj_nuevo(d, PDF_STREAM);
    if (!f) return NULL;
    f->u.flujo.dic = dic;
    f->u.flujo.inicio = inicio;
    f->u.flujo.largo = largo;
    return f;
}

// Lee un objeto indirecto en `desplazamiento`. Si `esperado` es >= 0, la
// cabecera "N G obj" debe ser de ese número. Prueba el desplazamiento tal cual
// y sumando la cabecera %PDF- (ficheros con basura delante).
static PdfObj *leer_objeto_en(PdfDoc *d, size_t desplazamiento, int esperado) {
    for (int intento = 0; intento < 2; intento++) {
        if (intento == 1 && d->cabecera_pdf == 0) break;
        if (intento && desplazamiento > SIZE_MAX - d->cabecera_pdf) continue;
        size_t o = desplazamiento + (intento ? d->cabecera_pdf : 0);
        if (o >= d->tam) continue;
        Lector l = {d, d->datos, d->tam, o};
        Token t;
        if (leer_token(&l, &t) != 1 || t.tipo != TK_NUM || !t.entero) continue;
        long long num = t.ent;
        if (leer_token(&l, &t) != 1 || t.tipo != TK_NUM || !t.entero) continue;
        if (leer_token(&l, &t) != 1 || !palabra_es(&t, "obj")) continue;
        if (esperado >= 0 && num != esperado) continue;
        PdfObj *obj = leer_valor(&l);
        if (!obj) return NULL;
        if (obj->tipo == PDF_DIC) {
            size_t guardado = l.pos;
            if (leer_token(&l, &t) == 1 && palabra_es(&t, "stream")) {
                size_t inicio = l.pos;
                if (inicio < l.n && d->datos[inicio] == '\r') {
                    inicio++;
                    if (inicio < l.n && d->datos[inicio] == '\n') inicio++;
                } else if (inicio < l.n && d->datos[inicio] == '\n') {
                    inicio++;
                }
                PdfObj *flujo = crear_flujo(d, obj, inicio, d->tam);
                return flujo;  // NULL si el flujo está roto
            }
            l.pos = guardado;
        }
        return obj;
    }
    return NULL;
}

// ------------------------------------------------------------------ búfer dinámico

typedef struct {
    uint8_t *p;
    size_t n, cap;
} Buffer;

static int buffer_reservar(Buffer *b, size_t extra) {
    if (extra > SIZE_MAX - b->n) return 0;
    size_t necesitado = b->n + extra;
    // Tope común de todo lo que se acumula: un flujo decodificado (LZW puede
    // expandir un flujo pequeño sin límite) o la concatenación de /Contents.
    if (necesitado > PDF_DESCOMPRIMIDO_MAX) return 0;
    if (necesitado <= b->cap) return 1;
    size_t cap = b->cap ? b->cap : 1024;
    while (cap < necesitado) {
        if (cap > PDF_DESCOMPRIMIDO_MAX / 2) {
            cap = necesitado;
            break;
        }
        cap *= 2;
    }
    uint8_t *p = a_realloc(b->p, cap);
    if (!p) return 0;
    b->p = p;
    b->cap = cap;
    return 1;
}

static int buffer_agregar(Buffer *b, const uint8_t *d, size_t n) {
    if (!buffer_reservar(b, n)) return 0;
    if (n) memcpy(b->p + b->n, d, n);
    b->n += n;
    return 1;
}

// ------------------------------------------------------------------ filtros

// Definida más abajo (junto al reparto del índice); aquí solo se usa para
// decidir si el inflado de un flujo grande merece repartirse.
static int pdf_nucleos_sistema(void);

static int filtro_flate_nucleo(const uint8_t *src, size_t n, Buffer *salida) {
    size_t cap;
    size_t mult = n >= (8u * 1024u * 1024u) ? 5u : 3u;
    if (n > (SIZE_MAX - 1024) / mult) cap = PDF_DESCOMPRIMIDO_MAX;
    else cap = n * mult + 1024;
    if (cap < 1024) cap = 1024;
    if (cap > PDF_DESCOMPRIMIDO_MAX) cap = PDF_DESCOMPRIMIDO_MAX;

    // Cabecera zlib válida (método 8, módulo 31 y sin diccionario): si no lo
    // es, no tiene sentido reintentar con búferes mayores.
    int cabecera_ok = 0;
    if (n >= 2) {
        unsigned cmf = src[0], flg = src[1];
        cabecera_ok = (cmf & 0x0Fu) == 8 && ((cmf << 8) | flg) % 31 == 0 && !(flg & 0x20);
    }
    // Un flujo de 256 KiB o más ya compensa repartirse (los /XRef de los
    // ficheros con millones de objetos pasan de ahí); inflar_paralelo() cae
    // solo a inflar() si el reparto no le sirve.
    int hilos = n >= (256u * 1024u) ? pdf_nucleos_sistema() : 1;
    if (hilos > 16) hilos = 16;
    for (int intento = 0; intento < 32; intento++) {
        uint8_t *dst = a_malloc(cap);
        if (!dst) return 0;
        ptrdiff_t r = (n >= (256u * 1024u) && hilos > 1)
                          ? inflar_paralelo(src, n, dst, cap, 0, hilos)
                          : inflar(src, n, dst, cap, 0);
        if (r >= 0) {
            size_t usado = (size_t)r;
            if (usado > 0 && cap > usado + (1024u * 1024u)) {
                uint8_t *rec = a_realloc(dst, usado);
                if (rec) { dst = rec; cap = usado; }
            }
            salida->p = dst;
            salida->n = usado;
            salida->cap = cap;
            return 1;
        }
        free(dst);
        if (!cabecera_ok) return 0;
        if (cap >= PDF_DESCOMPRIMIDO_MAX) return 0;
        cap = cap > PDF_DESCOMPRIMIDO_MAX / 2 ? PDF_DESCOMPRIMIDO_MAX : cap * 2;
    }
    return 0;
}

// Traza opcional (ANACLETO_TRAZA) de los flujos Flate grandes: una línea por
// flujo con lo que entró, lo que salió y lo que tardó. Sin la variable de
// entorno, o con flujos pequeños, se llama directamente al núcleo.
static int filtro_flate(const uint8_t *src, size_t n, Buffer *salida) {
    if (n < (4u << 20) || getenv("ANACLETO_TRAZA") == NULL)
        return filtro_flate_nucleo(src, n, salida);
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    int ok = filtro_flate_nucleo(src, n, salida);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double ms = (double)(t1.tv_sec - t0.tv_sec) * 1e3 +
                (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    fprintf(stderr, "flate: in=%zu out=%zu ms=%.1f\n", n,
            ok ? salida->n : (size_t)0, ms);
    return ok;
}

static int filtro_asciihex(const uint8_t *src, size_t n, Buffer *b) {
    int alto = -1;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = src[i];
        if (c == '>') break;
        if (es_blanco(c)) continue;
        int v = hex_digito(c);
        if (v < 0) return 0;
        if (alto < 0) {
            alto = v;
        } else {
            uint8_t byte = (uint8_t)(alto * 16 + v);
            if (!buffer_agregar(b, &byte, 1)) return 0;
            alto = -1;
        }
    }
    if (alto >= 0) {
        uint8_t byte = (uint8_t)(alto * 16);
        if (!buffer_agregar(b, &byte, 1)) return 0;
    }
    return 1;
}

static int filtro_ascii85(const uint8_t *src, size_t n, Buffer *b) {
    uint64_t grupo = 0;
    int cuenta = 0;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = src[i];
        if (es_blanco(c)) continue;
        if (c == '~') break;
        if (c == 'z' && cuenta == 0) {
            uint8_t cero[4] = {0, 0, 0, 0};
            if (!buffer_agregar(b, cero, 4)) return 0;
            continue;
        }
        if (c < '!' || c > 'u') return 0;
        grupo = grupo * 85 + (uint64_t)(c - '!');
        if (++cuenta == 5) {
            uint8_t bytes[4];
            for (int k = 3; k >= 0; k--) {
                bytes[k] = (uint8_t)grupo;
                grupo >>= 8;
            }
            if (!buffer_agregar(b, bytes, 4)) return 0;
            grupo = 0;
            cuenta = 0;
        }
    }
    if (cuenta == 1) return 0;
    if (cuenta > 1) {
        for (int k = cuenta; k < 5; k++) grupo = grupo * 85 + 84;
        uint8_t bytes[4];
        for (int k = 3; k >= 0; k--) {
            bytes[k] = (uint8_t)grupo;
            grupo >>= 8;
        }
        if (!buffer_agregar(b, bytes, (size_t)(cuenta - 1))) return 0;
    }
    return 1;
}

static int filtro_runlength(const uint8_t *src, size_t n, Buffer *b) {
    size_t i = 0;
    while (i < n) {
        uint8_t l = src[i++];
        if (l == 128) break;
        if (l < 128) {
            size_t k = (size_t)l + 1;
            if (k > n - i) k = n - i;
            if (!buffer_agregar(b, src + i, k)) return 0;
            i += k;
        } else {
            if (i >= n) break;
            size_t k = 257u - l;
            if (!buffer_reservar(b, k)) return 0;
            memset(b->p + b->n, src[i], k);
            b->n += k;
            i++;
        }
    }
    return 1;
}

// LZW del PDF (códigos de 9 a 12 bits, MSB primero, /EarlyChange).
static int filtro_lzw(const uint8_t *src, size_t n, const PdfObj *parms, Buffer *b) {
    int temprano = 1;
    if (parms) {
        const PdfObj *e = pdf_dict_get(parms, "EarlyChange");
        if (e && pdf_tipo(e) == PDF_NUM) temprano = pdf_num(e, 1) != 0;
    }
    enum { MAXIMO = 4096 };
    uint16_t prefijo[MAXIMO];
    uint8_t sufijo[MAXIMO];
    uint8_t primero[MAXIMO];
    uint8_t pila[MAXIMO];
    for (int i = 0; i < MAXIMO; i++) {
        prefijo[i] = 0xFFFF;
        sufijo[i] = (uint8_t)i;
        primero[i] = (uint8_t)i;
    }
    int siguiente = 258;
    int bits = 9;
    int anterior = -1;
    uint32_t acumulado = 0;
    int n_bits = 0;
    size_t pos = 0;
    int limite = (1 << bits) - (temprano ? 1 : 0);
    for (;;) {
        while (n_bits < bits && pos < n) {
            acumulado = (acumulado << 8) | src[pos++];
            n_bits += 8;
        }
        if (n_bits < bits) break;  // truncado
        int codigo = (int)((acumulado >> (n_bits - bits)) & ((1u << bits) - 1));
        n_bits -= bits;
        if (codigo == 256) {  // limpiar tabla
            siguiente = 258;
            bits = 9;
            anterior = -1;
            limite = (1 << bits) - (temprano ? 1 : 0);
            continue;
        }
        if (codigo == 257) break;  // fin de datos
        int entrada;
        int especial = 0;
        if (codigo < siguiente) {
            entrada = codigo;
        } else if (codigo == siguiente && anterior >= 0) {
            entrada = anterior;
            especial = 1;
        } else {
            break;  // código imposible
        }
        int k = 0;
        int c = entrada;
        while (k < MAXIMO) {
            pila[k++] = sufijo[c];
            if (prefijo[c] == 0xFFFF) break;
            c = prefijo[c];
        }
        if (!buffer_reservar(b, (size_t)k + 1)) return 0;
        while (k > 0) b->p[b->n++] = pila[--k];
        if (especial) b->p[b->n++] = primero[entrada];
        if (anterior >= 0 && siguiente < MAXIMO) {
            prefijo[siguiente] = (uint16_t)anterior;
            sufijo[siguiente] = primero[entrada];
            primero[siguiente] = primero[anterior];
            siguiente++;
            if (bits < 12 && siguiente == limite) {
                bits++;
                limite = (1 << bits) - (temprano ? 1 : 0);
            }
        }
        anterior = codigo;
    }
    return 1;
}

// ------------------------------------------------------------------ predictores

static unsigned leer_muestra_bits(const uint8_t *fila, size_t indice, int bits) {
    size_t bit = indice * (size_t)bits;
    unsigned v = 0;
    for (int k = 0; k < bits; k++) {
        size_t pos = bit + (size_t)k;
        v = (v << 1) | ((fila[pos / 8] >> (7 - pos % 8)) & 1u);
    }
    return v;
}

static void escribir_muestra_bits(uint8_t *fila, size_t indice, int bits, unsigned v) {
    size_t bit = indice * (size_t)bits;
    for (int k = 0; k < bits; k++) {
        size_t pos = bit + (size_t)k;
        unsigned mascara = 1u << (7 - pos % 8);
        if (v & (1u << (bits - 1 - k))) fila[pos / 8] |= (uint8_t)mascara;
        else fila[pos / 8] &= (uint8_t)~mascara;
    }
}

static unsigned paeth(unsigned a, unsigned b, unsigned c) {
    int p = (int)a + (int)b - (int)c;
    int pa = p > (int)a ? p - (int)a : (int)a - p;
    int pb = p > (int)b ? p - (int)b : (int)b - p;
    int pc = p > (int)c ? p - (int)c : (int)c - p;
    if (pa <= pb && pa <= pc) return a;
    if (pb <= pc) return b;
    return c;
}

static int predictor_png(Buffer *b, size_t fila, int colores, int bits) {
    size_t bpp = ((size_t)colores * (size_t)bits + 7) / 8;
    if (bpp < 1) bpp = 1;
    size_t entrada = fila + 1;
    size_t n_filas = b->n / entrada;
    if (n_filas == 0) return 0;
    if (n_filas > SIZE_MAX / fila) return 0;
    uint8_t *salida = a_malloc(n_filas * fila);
    if (!salida) return 0;
    const uint8_t *src = b->p;
    const uint8_t *anterior = NULL;
    for (size_t f = 0; f < n_filas; f++) {
        int tipo = src[0];
        const uint8_t *ent = src + 1;
        uint8_t *dst = salida + f * fila;
        if (tipo == 0) {
            memcpy(dst, ent, fila);
        } else if (tipo == 2) {
            if (anterior) {
                // Up: sin ramas por píxel, autovectorizable.
                for (size_t i = 0; i < fila; i++) dst[i] = (uint8_t)(ent[i] + anterior[i]);
            } else {
                memcpy(dst, ent, fila);  // sin fila previa, Up equivale a None
            }
        } else {
            for (size_t i = 0; i < fila; i++) {
                unsigned x = ent[i];
                unsigned a = i >= bpp ? dst[i - bpp] : 0;
                unsigned arriba = anterior ? anterior[i] : 0;
                unsigned c = (anterior && i >= bpp) ? anterior[i - bpp] : 0;
                switch (tipo) {
                    case 1: x += a; break;
                    case 3: x += (a + arriba) / 2; break;
                    case 4: x += paeth(a, arriba, c); break;
                    default:
                        free(salida);
                        return 0;
                }
                dst[i] = (uint8_t)x;
            }
        }
        anterior = dst;
        src += entrada;
    }
    free(b->p);
    b->p = salida;
    b->n = n_filas * fila;
    b->cap = b->n;
    return 1;
}

static int predictor_tiff(Buffer *b, size_t fila, int columnas, int colores, int bits) {
    size_t n_filas = b->n / fila;
    size_t muestras = (size_t)columnas * (size_t)colores;
    for (size_t f = 0; f < n_filas; f++) {
        uint8_t *r = b->p + f * fila;
        if (bits == 8) {
            for (size_t i = (size_t)colores; i < muestras; i++)
                r[i] = (uint8_t)(r[i] + r[i - (size_t)colores]);
        } else if (bits == 16) {
            for (size_t i = (size_t)colores; i < muestras; i++) {
                size_t a = 2 * i, p = 2 * (i - (size_t)colores);
                unsigned v = ((unsigned)r[a] << 8 | r[a + 1]) + ((unsigned)r[p] << 8 | r[p + 1]);
                r[a] = (uint8_t)(v >> 8);
                r[a + 1] = (uint8_t)v;
            }
        } else {
            unsigned mascara = (1u << bits) - 1;
            for (size_t i = (size_t)colores; i < muestras; i++) {
                unsigned v = leer_muestra_bits(r, i, bits) +
                             leer_muestra_bits(r, i - (size_t)colores, bits);
                escribir_muestra_bits(r, i, bits, v & mascara);
            }
        }
    }
    return 1;
}

static int aplicar_predictor(Buffer *b, const PdfObj *parms) {
    if (!b->p || b->n == 0) return 1;
    double predictor_d = pdf_num(pdf_dict_get(parms, "Predictor"), 1);
    if (!(predictor_d >= 1 && predictor_d <= 15)) return 0;
    int predictor = (int)predictor_d;
    if (predictor <= 1) return 1;
    double columnas_d = pdf_num(pdf_dict_get(parms, "Columns"), 1);
    double colores_d = pdf_num(pdf_dict_get(parms, "Colors"), 1);
    double bits_d = pdf_num(pdf_dict_get(parms, "BitsPerComponent"), 8);
    if (!(columnas_d >= 1 && columnas_d <= (1 << 22))) return 0;
    if (!(colores_d >= 1 && colores_d <= 64)) return 0;
    if (!(bits_d >= 1 && bits_d <= 16)) return 0;
    int columnas = (int)columnas_d;
    int colores = (int)colores_d;
    int bits = (int)bits_d;
    if (bits != 1 && bits != 2 && bits != 4 && bits != 8 && bits != 16) return 0;
    size_t muestras = (size_t)columnas * (size_t)colores;
    if (muestras > (SIZE_MAX - 7) / 16) return 0;
    size_t fila = (muestras * (size_t)bits + 7) / 8;
    if (fila == 0) return 0;
    if (predictor == 2) return predictor_tiff(b, fila, columnas, colores, bits);
    if (predictor >= 10) return predictor_png(b, fila, colores, bits);
    return 0;
}

// ------------------------------------------------------------------ decodificación

static const char *nombre_de_obj(const PdfObj *o) {
    return o && o->tipo == PDF_NOMBRE ? o->u.nombre.p : NULL;
}

static int nombre_es(const char *n, const char *largo, const char *corto) {
    if (!n) return 0;
    if (strcmp(n, largo) == 0) return 1;
    return corto && strcmp(n, corto) == 0;
}

static const PdfObj *parms_de(const PdfObj *dic, int i) {
    const PdfObj *p = pdf_dict_get(dic, "DecodeParms");
    if (!p) p = pdf_dict_get(dic, "DP");
    if (!p) return NULL;
    if (pdf_tipo(p) == PDF_ARRAY) return pdf_array_get(p, i);
    return i == 0 ? p : NULL;
}

// Decodifica la cadena de filtros de un flujo. Lo que no entiende (DCT, JPX o
// un filtro raro) se devuelve en bruto a partir de ese punto: decide quien
// dibuja. El resultado lo libera quien llama con free().
static uint8_t *decodificar_flujo(PdfDoc *d, const PdfObj *f, size_t *n_out) {
    if (n_out) *n_out = 0;
    if (!d || !f || f->tipo != PDF_STREAM) return NULL;
    if (f->u.flujo.inicio > d->tam || f->u.flujo.largo > d->tam - f->u.flujo.inicio) return NULL;
    if (f->u.flujo.largo == 0) {
        // Un flujo vacío da cero bytes aunque declare filtros.
        uint8_t *vacio = a_malloc(1);
        return vacio;
    }
    const uint8_t *actual = d->datos + f->u.flujo.inicio;
    size_t actual_n = f->u.flujo.largo;
    const PdfObj *dic = f->u.flujo.dic;

    const PdfObj *fs = pdf_dict_get(dic, "Filter");
    const PdfObj *lista[8];
    int nf = 0;
    if (fs) {
        if (pdf_tipo(fs) == PDF_NOMBRE) {
            lista[nf++] = fs;
        } else if (pdf_tipo(fs) == PDF_ARRAY) {
            int k = pdf_array_len(fs);
            if (k > 8) k = 8;
            for (int i = 0; i < k; i++) lista[nf++] = pdf_array_get(fs, i);
        }
    }

    Buffer b = {0};
    for (int i = 0; i < nf; i++) {
        const char *nombre = nombre_de_obj(lista[i]);
        if (!nombre) continue;
        const PdfObj *parms = parms_de(dic, i);
        Buffer salida = {0};
        int r;
        if (nombre_es(nombre, "FlateDecode", "Fl")) {
            r = filtro_flate(actual, actual_n, &salida);
            if (r) r = aplicar_predictor(&salida, parms);
        } else if (nombre_es(nombre, "ASCIIHexDecode", "AHx")) {
            r = filtro_asciihex(actual, actual_n, &salida);
        } else if (nombre_es(nombre, "ASCII85Decode", "A85")) {
            r = filtro_ascii85(actual, actual_n, &salida);
        } else if (nombre_es(nombre, "RunLengthDecode", "RL")) {
            r = filtro_runlength(actual, actual_n, &salida);
        } else if (nombre_es(nombre, "LZWDecode", "LZW")) {
            r = filtro_lzw(actual, actual_n, parms, &salida);
            if (r) r = aplicar_predictor(&salida, parms);
        } else {
            break;  // imagen ya codificada o filtro desconocido
        }
        free(b.p);
        b = salida;
        if (!r) {
            free(b.p);
            return NULL;
        }
        actual = b.p;
        actual_n = b.n;
    }
    if (!b.p) {
        uint8_t *copia = a_malloc(actual_n ? actual_n : 1);
        if (!copia) return NULL;
        if (actual_n) memcpy(copia, actual, actual_n);
        b.p = copia;
        b.n = actual_n;
        b.cap = actual_n;
    }
    if (n_out) *n_out = b.n;
    return b.p;
}

// ------------------------------------------------------------------ object streams

static inline size_t lru_bucket(uint32_t num) {
    uint32_t x = num * 2654435761u;
    return (size_t)(x >> 19) & (PDF_OBJSTM_HASH - 1);
}

static void lru_hash_quitar(PdfDoc *d, EntradaStm *victima) {
    EntradaStm **pp = &d->lru_hash[lru_bucket(victima->num)];
    while (*pp) {
        if (*pp == victima) {
            *pp = victima->h_sig;
            victima->h_sig = NULL;
            return;
        }
        pp = &(*pp)->h_sig;
    }
}

static int lru_insertar(PdfDoc *d, uint32_t num, uint8_t *datos, size_t n) {
    EntradaStm *e = a_malloc(sizeof *e);
    if (!e) return 0;
    e->num = num;
    e->datos = datos;
    e->n = n;
    e->ant = NULL;
    e->sig = d->lru_cabeza;
    if (d->lru_cabeza) d->lru_cabeza->ant = e;
    else d->lru_cola = e;
    d->lru_cabeza = e;
    size_t b = lru_bucket(num);
    e->h_sig = d->lru_hash[b];
    d->lru_hash[b] = e;
    d->lru_bytes += n;
    d->lru_cuenta++;
    // Se expulsa por la cola; la entrada recién metida solo cae si es la única.
    while (d->lru_cuenta > 1 &&
           (d->lru_cuenta > PDF_OBJSTM_ENTRADAS_MAX || d->lru_bytes > PDF_OBJSTM_BYTES_MAX)) {
        EntradaStm *victima = d->lru_cola;
        if (!victima) break;
        d->lru_cola = victima->ant;
        if (d->lru_cola) d->lru_cola->sig = NULL;
        else d->lru_cabeza = NULL;
        lru_hash_quitar(d, victima);
        d->lru_bytes -= victima->n;
        d->lru_cuenta--;
        free(victima->datos);
        free(victima);
    }
    return 1;
}

static uint8_t *lru_buscar(PdfDoc *d, uint32_t num, size_t *n) {
    for (EntradaStm *e = d->lru_hash[lru_bucket(num)]; e; e = e->h_sig) {
        if (e->num != num) continue;
        if (e->ant) {  // mover al frente
            e->ant->sig = e->sig;
            if (e->sig) e->sig->ant = e->ant;
            else d->lru_cola = e->ant;
            e->ant = NULL;
            e->sig = d->lru_cabeza;
            d->lru_cabeza->ant = e;
            d->lru_cabeza = e;
        }
        *n = e->n;
        return e->datos;
    }
    return NULL;
}

// Datos decodificados de un object stream, en la caché LRU. El puntero vale
// hasta la siguiente inserción en la caché: se usa solo para leer un objeto.
static const uint8_t *objstm_datos(PdfDoc *d, uint32_t num, size_t *n, const PdfObj **dic_out) {
    size_t cache_n = 0;
    uint8_t *cache = lru_buscar(d, num, &cache_n);
    const PdfObj *stm = resolver_numero(d, (int)num);
    if (!stm || stm->tipo != PDF_STREAM) return NULL;
    if (dic_out) *dic_out = stm->u.flujo.dic;
    if (cache) {
        if (n) *n = cache_n;
        return cache;
    }
    for (int i = 0; i < d->n_decodificando; i++)
        if (d->decodificando[i] == num) return NULL;
    if (d->n_decodificando >= PDF_DECODIFICANDO_MAX) return NULL;
    d->decodificando[d->n_decodificando++] = num;
    size_t sn = 0;
    uint8_t *datos = decodificar_flujo(d, stm, &sn);
    d->n_decodificando--;
    if (!datos) return NULL;
    d->objstm_decodificados++;
    if (!lru_insertar(d, num, datos, sn)) {
        free(datos);
        return NULL;
    }
    if (n) *n = sn;
    return datos;
}

static PdfObj *leer_de_objstm(PdfDoc *d, uint32_t numstm, uint32_t indice, int numobjeto) {
    // /N y /First se leen ANTES de tomar el búfer de la caché: resolver sus
    // referencias podría decodificar otro object stream y expulsar el nuestro.
    const PdfObj *stm = resolver_numero(d, (int)numstm);
    if (!stm || stm->tipo != PDF_STREAM) return NULL;
    const PdfObj *dic = stm->u.flujo.dic;
    double n_d = pdf_num(pdf_dict_get(dic, "N"), 0);
    double first_d = pdf_num(pdf_dict_get(dic, "First"), -1);
    if (!(n_d >= 0 && n_d <= (double)(1 << 24))) return NULL;
    if (!(first_d >= 0)) return NULL;
    size_t total = (size_t)n_d;
    size_t primero = (size_t)first_d;
    if (total > primero) return NULL;  // cada par necesita al menos un byte

    // A partir de aquí no se resuelve nada más: solo se lee del búfer.
    size_t n = 0;
    const uint8_t *datos = objstm_datos(d, numstm, &n, NULL);
    if (!datos || primero > n) return NULL;

    Lector l = {d, datos, primero, 0};
    long long num = -1, off = -1, off_sig = -1;
    for (size_t i = 0; i < total; i++) {
        Token t1, t2;
        if (leer_token(&l, &t1) != 1 || t1.tipo != TK_NUM || !t1.entero) return NULL;
        if (leer_token(&l, &t2) != 1 || t2.tipo != TK_NUM || !t2.entero) return NULL;
        if (i == (size_t)indice) {
            num = t1.ent;
            off = t2.ent;
        }
        if (i == (size_t)indice + 1) off_sig = t2.ent;
    }
    if (num != numobjeto) {
        // El índice de la xref no cuadra: se busca el número en la cabecera.
        l.pos = 0;
        off = -1;
        off_sig = -1;
        long long previsto = -1;
        for (size_t i = 0; i < total; i++) {
            Token t1, t2;
            if (leer_token(&l, &t1) != 1 || t1.tipo != TK_NUM || !t1.entero) return NULL;
            if (leer_token(&l, &t2) != 1 || t2.tipo != TK_NUM || !t2.entero) return NULL;
            if (previsto == numobjeto) {
                off_sig = t2.ent;
                break;
            }
            if (t1.ent == numobjeto) {
                off = t2.ent;
                previsto = numobjeto;
            }
        }
        if (off < 0) return NULL;
    }
    if (off < 0 || (uint64_t)off > (uint64_t)(n - primero)) return NULL;
    size_t inicio = primero + (size_t)off;
    size_t fin = n;
    if (off_sig >= 0 && (uint64_t)off_sig <= (uint64_t)(n - primero)) fin = primero + (size_t)off_sig;
    if (fin < inicio || fin > n) fin = n;
    Lector lv = {d, datos, fin, inicio};
    PdfObj *o = leer_valor(&lv);
    if (!o || o->tipo == PDF_STREAM) return NULL;  // la especificación lo prohíbe
    return o;
}

// ------------------------------------------------------------------ resolución

// Resuelve el objeto `num` y lo cachea. La generación de la referencia no se
// comprueba: muchos ficheros la tienen mal y el número de objeto basta.
static const PdfObj *resolver_numero(PdfDoc *d, int num) {
    if (!d || num <= 0 || (size_t)num >= d->xref_n) return NULL;
    if (d->objetos[num]) return d->objetos[num];
    XrefEntrada *e = &d->xref[num];
    if (e->tipo != 1 && e->tipo != 2) return NULL;
    if (d->resolviendo[num] || d->profundidad >= PDF_PASOS_RESOLVER_MAX) return NULL;
    d->resolviendo[num] = 1;
    d->profundidad++;
    PdfObj *o = NULL;
    if (e->tipo == 1) o = leer_objeto_en(d, (size_t)e->desplazamiento, num);
    else o = leer_de_objstm(d, e->objstm, e->indice, num);
    d->profundidad--;
    d->resolviendo[num] = 0;
    if (o) d->objetos[num] = o;
    return o;
}

const PdfObj *pdf_resolver(const PdfDoc *dc, const PdfObj *o) {
    PdfDoc *d = (PdfDoc *)dc;
    for (int pasos = 0; o && o->tipo == PDF_REF && pasos < PDF_PASOS_RESOLVER_MAX; pasos++) {
        PdfDoc *dd = d ? d : o->doc;
        o = resolver_numero(dd, o->u.ref.num);
    }
    return o && o->tipo == PDF_REF ? NULL : o;
}

// 1 si `o` se resuelve a algo distinto de NULL y del objeto null.
static int referencia_util(PdfDoc *d, const PdfObj *o) {
    if (!o) return 0;
    const PdfObj *r = pdf_resolver(d, o);
    return r && pdf_tipo(r) != PDF_NULL;
}

// ------------------------------------------------------------------ tabla xref

static int xref_asegurar(PdfDoc *d, size_t minimo) {
    if (minimo <= d->xref_n) return 1;
    if (minimo > PDF_OBJETOS_MAX) return 0;
    size_t n = d->xref_n ? d->xref_n : 64;
    while (n < minimo) {
        if (n > PDF_OBJETOS_MAX / 2) {
            n = PDF_OBJETOS_MAX;
            break;
        }
        n *= 2;
    }
    XrefEntrada *xe = a_realloc(d->xref, n * sizeof *xe);
    if (!xe) return 0;
    d->xref = xe;
    PdfObj **ob = a_realloc(d->objetos, n * sizeof *ob);
    if (!ob) return 0;
    d->objetos = ob;
    uint8_t *re = a_realloc(d->resolviendo, n);
    if (!re) return 0;
    d->resolviendo = re;
    for (size_t i = d->xref_n; i < n; i++) {
        d->xref[i].desplazamiento = 0;
        d->xref[i].objstm = 0;
        d->xref[i].indice = 0;
        d->xref[i].generacion = 0;
        d->xref[i].tipo = 0xFF;
        d->objetos[i] = NULL;
        d->resolviendo[i] = 0;
    }
    d->xref_n = n;
    return 1;
}

// Reserva inicial de la tabla xref de un documento recién abierto. objetos y
// resolviendo van con calloc: el SO solo toca las páginas que se usan de
// verdad. xref va con malloc; con `init_xref` a 0, quien llama se compromete a
// escribir todas las entradas 0..exacto-1.
static int xref_reservar_fresco(PdfDoc *d, size_t exacto, int init_xref) {
    if (exacto == 0) return 1;
    if (exacto > PDF_OBJETOS_MAX) return 0;
    XrefEntrada *xe = a_malloc(exacto * sizeof *xe);
    if (!xe) return 0;
    PdfObj **ob = a_calloc(exacto, sizeof *ob);
    if (!ob) {
        free(xe);
        return 0;
    }
    uint8_t *re = a_calloc(exacto, 1);
    if (!re) {
        free(xe);
        free(ob);
        return 0;
    }
    if (init_xref) {
        for (size_t i = 0; i < exacto; i++) {
            xe[i].desplazamiento = 0;
            xe[i].objstm = 0;
            xe[i].indice = 0;
            xe[i].generacion = 0;
            xe[i].tipo = 0xFF;
        }
    }
    d->xref = xe;
    d->objetos = ob;
    d->resolviendo = re;
    d->xref_n = exacto;
    return 1;
}

static int xref_reservar_exacto(PdfDoc *d, size_t exacto) {
    if (exacto <= d->xref_n) return 1;
    if (exacto > PDF_OBJETOS_MAX) return 0;
    if (d->xref_n == 0) return xref_reservar_fresco(d, exacto, 1);
    XrefEntrada *xe = a_realloc(d->xref, exacto * sizeof *xe);
    if (!xe) return 0;
    d->xref = xe;
    PdfObj **ob = a_realloc(d->objetos, exacto * sizeof *ob);
    if (!ob) return 0;
    d->objetos = ob;
    uint8_t *re = a_realloc(d->resolviendo, exacto);
    if (!re) return 0;
    d->resolviendo = re;
    for (size_t i = d->xref_n; i < exacto; i++) {
        d->xref[i].desplazamiento = 0;
        d->xref[i].objstm = 0;
        d->xref[i].indice = 0;
        d->xref[i].generacion = 0;
        d->xref[i].tipo = 0xFF;
    }
    memset(d->objetos + d->xref_n, 0, (exacto - d->xref_n) * sizeof *d->objetos);
    memset(d->resolviendo + d->xref_n, 0, exacto - d->xref_n);
    d->xref_n = exacto;
    return 1;
}

// Fija una entrada solo si aún no la fijó una sección más nueva.
static void xref_poner(PdfDoc *d, size_t num, uint8_t tipo, uint64_t off, uint32_t objstm,
                       uint32_t indice, uint16_t generacion) {
    if (num >= PDF_OBJETOS_MAX) return;
    if (!xref_asegurar(d, num + 1)) return;
    XrefEntrada *e = &d->xref[num];
    if (e->tipo != 0xFF && !(d->xref_permite_libre && e->tipo == 0)) return;
    e->tipo = tipo;
    e->desplazamiento = off;
    e->objstm = objstm;
    e->indice = indice;
    e->generacion = generacion;
}

static int leer_xref_clasica(PdfDoc *d, size_t off, PdfObj **trailer) {
    Lector l = {d, d->datos, d->tam, off};
    Token t;
    if (leer_token(&l, &t) != 1 || !palabra_es(&t, "xref")) return 0;
    for (;;) {
        if (leer_token(&l, &t) != 1) return 0;
        if (palabra_es(&t, "trailer")) break;
        if (t.tipo != TK_NUM || !t.entero || t.ent < 0) return 0;
        long long inicio = t.ent;
        if (leer_token(&l, &t) != 1 || t.tipo != TK_NUM || !t.entero || t.ent < 0) return 0;
        long long cuenta = t.ent;
        for (long long k = 0; k < cuenta; k++) {
            Token t1, t2, t3;
            if (leer_token(&l, &t1) != 1 || t1.tipo != TK_NUM || !t1.entero) return 0;
            if (leer_token(&l, &t2) != 1 || t2.tipo != TK_NUM || !t2.entero) return 0;
            if (leer_token(&l, &t3) != 1 || t3.tipo != TK_PALABRA) return 0;
            if (t1.ent < 0 || t2.ent < 0) return 0;
            uint64_t num64 = (uint64_t)inicio + (uint64_t)k;
            if (num64 >= (uint64_t)PDF_OBJETOS_MAX) continue;  // fuera de cota: se consume y se ignora
            size_t num = (size_t)num64;
            if (palabra_es(&t3, "n"))
                xref_poner(d, num, 1, (uint64_t)t1.ent, 0, 0, (uint16_t)(t2.ent & 0xFFFF));
            else
                xref_poner(d, num, 0, 0, 0, 0, 0);
        }
    }
    *trailer = leer_valor(&l);
    return *trailer && (*trailer)->tipo == PDF_DIC;
}

static uint64_t campo_xref(const uint8_t *p, int ancho) {
    uint64_t v = 0;
    for (int i = 0; i < ancho; i++) v = (v << 8) | p[i];
    return v;
}

static void aplicar_entrada_xref(PdfDoc *d, const uint8_t *fila, const int ancho[3], size_t num) {
    uint64_t tipo = ancho[0] ? campo_xref(fila, ancho[0]) : 1;
    uint64_t campo2 = campo_xref(fila + ancho[0], ancho[1]);
    uint64_t campo3 = campo_xref(fila + ancho[0] + ancho[1], ancho[2]);
    if (tipo == 0) {
        xref_poner(d, num, 0, 0, 0, 0, 0);
    } else if (tipo == 1) {
        xref_poner(d, num, 1, campo2, 0, 0, (uint16_t)(campo3 & 0xFFFF));
    } else if (tipo == 2) {
        if (campo2 > UINT32_MAX || campo3 > UINT32_MAX) return;
        xref_poner(d, num, 2, 0, (uint32_t)campo2, (uint32_t)campo3, 0);
    }
}

// Fija una entrada ya extraída de un /W rápido. Con `fresco` la entrada es
// memoria recién reservada: hay que escribirla entera, pase lo que pase, para
// no dejar bytes sin inicializar. Sin él manda la misma prioridad que en
// xref_poner (la sección más nueva ya fijó la entrada).
static inline void xref_entrada_rapida(PdfDoc *d, size_t num, int fresco, uint8_t tp, uint64_t f1,
                                      uint32_t f2) {
    XrefEntrada *e = &d->xref[num];
    if (!fresco && e->tipo != 0xFF && !(d->xref_permite_libre && e->tipo == 0)) return;
    if (tp == 0) {
        e->tipo = 0;
        e->desplazamiento = 0;
        e->objstm = 0;
        e->indice = 0;
        e->generacion = 0;
    } else if (tp == 1) {
        e->tipo = 1;
        e->desplazamiento = f1;
        e->objstm = 0;
        e->indice = 0;
        e->generacion = (uint16_t)f2;
    } else if (tp == 2 && f1 <= UINT32_MAX) {
        e->tipo = 2;
        e->desplazamiento = 0;
        e->objstm = (uint32_t)f1;
        e->indice = f2;
        e->generacion = 0;
    } else if (fresco) {
        // Tipo inválido o fuera de cota: queda como "sin fijar", no basura.
        e->tipo = 0xFF;
        e->desplazamiento = 0;
        e->objstm = 0;
        e->indice = 0;
        e->generacion = 0;
    }
}

// Decodifica `count` filas de una xref stream con los /W más frecuentes. Cualquier
// otra combinación cae en el camino genérico aplicar_entrada_xref().
static void leer_xref_rango(PdfDoc *d, const uint8_t *datos, const int ancho[3], size_t base,
                            size_t count, int fresco) {
    if (base >= d->xref_n) return;
    if (count > d->xref_n - base) count = d->xref_n - base;
    if (ancho[0] == 1 && ancho[1] == 6 && ancho[2] == 2) {
        for (size_t j = 0; j < count; j++) {
            const uint8_t *p = datos + j * 9;
            uint64_t f1 = ((uint64_t)p[1] << 40) | ((uint64_t)p[2] << 32) |
                          ((uint64_t)p[3] << 24) | ((uint64_t)p[4] << 16) |
                          ((uint64_t)p[5] << 8) | (uint64_t)p[6];
            uint32_t f2 = ((uint32_t)p[7] << 8) | (uint32_t)p[8];
            xref_entrada_rapida(d, base + j, fresco, p[0], f1, f2);
        }
    } else if (ancho[0] == 1 && ancho[1] == 5 && ancho[2] == 2) {
        for (size_t j = 0; j < count; j++) {
            const uint8_t *p = datos + j * 8;
            uint64_t f1 = ((uint64_t)p[1] << 32) | ((uint64_t)p[2] << 24) |
                          ((uint64_t)p[3] << 16) | ((uint64_t)p[4] << 8) | (uint64_t)p[5];
            uint32_t f2 = ((uint32_t)p[6] << 8) | (uint32_t)p[7];
            xref_entrada_rapida(d, base + j, fresco, p[0], f1, f2);
        }
    } else if (ancho[0] == 1 && ancho[1] == 4 && ancho[2] == 2) {
        for (size_t j = 0; j < count; j++) {
            const uint8_t *p = datos + j * 7;
            uint64_t f1 = ((uint64_t)p[1] << 24) | ((uint64_t)p[2] << 16) |
                          ((uint64_t)p[3] << 8) | (uint64_t)p[4];
            uint32_t f2 = ((uint32_t)p[5] << 8) | (uint32_t)p[6];
            xref_entrada_rapida(d, base + j, fresco, p[0], f1, f2);
        }
    } else if (ancho[0] == 1 && ancho[1] == 4 && ancho[2] == 1) {
        for (size_t j = 0; j < count; j++) {
            const uint8_t *p = datos + j * 6;
            uint64_t f1 = ((uint64_t)p[1] << 24) | ((uint64_t)p[2] << 16) |
                          ((uint64_t)p[3] << 8) | (uint64_t)p[4];
            xref_entrada_rapida(d, base + j, fresco, p[0], f1, (uint32_t)p[5]);
        }
    } else if (ancho[0] == 1 && ancho[1] == 3 && ancho[2] == 2) {
        for (size_t j = 0; j < count; j++) {
            const uint8_t *p = datos + j * 6;
            uint64_t f1 = ((uint64_t)p[1] << 16) | ((uint64_t)p[2] << 8) | (uint64_t)p[3];
            uint32_t f2 = ((uint32_t)p[4] << 8) | (uint32_t)p[5];
            xref_entrada_rapida(d, base + j, fresco, p[0], f1, f2);
        }
    } else {
        size_t fila = (size_t)ancho[0] + (size_t)ancho[1] + (size_t)ancho[2];
        for (size_t j = 0; j < count; j++)
            aplicar_entrada_xref(d, datos + j * fila, ancho, base + j);
    }
}

static int leer_xref_stream(PdfDoc *d, size_t off, PdfObj **trailer) {
    PdfObj *o = leer_objeto_en(d, off, -1);
    if (!o || o->tipo != PDF_STREAM) return 0;
    const PdfObj *dic = o->u.flujo.dic;
    const PdfObj *tipo = dict_buscar_texto(dic, "Type");
    if (tipo && tipo->tipo == PDF_REF) tipo = pdf_resolver(d, tipo);
    if (!tipo || tipo->tipo != PDF_NOMBRE) return 0;
    if (tipo->u.nombre.n != 4 || memcmp(tipo->u.nombre.p, "XRef", 4) != 0) return 0;

    const PdfObj *w = dict_buscar_texto(dic, "W");
    if (w && w->tipo == PDF_REF) w = pdf_resolver(d, w);
    if (!w || w->tipo != PDF_ARRAY || pdf_array_len(w) < 3) return 0;
    int ancho[3];
    for (int i = 0; i < 3; i++) {
        const PdfObj *x = pdf_array_get(w, i);
        double v = pdf_num(x, -1);
        if (!(v >= 0 && v <= 8)) return 0;
        ancho[i] = (int)v;
    }
    if (ancho[0] + ancho[1] + ancho[2] <= 0) return 0;

    size_t n_datos = 0;
    uint8_t *datos = decodificar_flujo(d, o, &n_datos);
    if (!datos) return 0;
    size_t fila = (size_t)ancho[0] + (size_t)ancho[1] + (size_t)ancho[2];
    size_t filas = n_datos / fila;
    size_t k = 0;

    const PdfObj *ind = dict_buscar_texto(dic, "Index");
    if (ind && ind->tipo == PDF_REF) ind = pdf_resolver(d, ind);
    if (ind && ind->tipo == PDF_ARRAY) {
        int pares = pdf_array_len(ind) / 2;
        // Primera pasada, ligera: validar y simular qué entradas se van a
        // escribir de verdad (sin decodificar), para reservar una sola vez.
        uint64_t max_num = 0;
        uint64_t k_sim = 0;
        for (int i = 0; i < pares; i++) {
            double inicio = pdf_num(pdf_array_get(ind, 2 * i), -1);
            double cuenta = pdf_num(pdf_array_get(ind, 2 * i + 1), -1);
            if (!(inicio >= 0 && inicio <= 9e18) || !(cuenta >= 0 && cuenta <= 9e18)) {
                free(datos);
                return 0;
            }
            if (k_sim >= (uint64_t)filas) continue;  // ya no se escribe nada más
            uint64_t base = (uint64_t)inicio;
            uint64_t total = (uint64_t)cuenta;
            uint64_t efectivas = (uint64_t)filas - k_sim;
            if (total < efectivas) efectivas = total;
            if (base < (uint64_t)PDF_OBJETOS_MAX) {
                uint64_t cupo = (uint64_t)PDF_OBJETOS_MAX - base;
                if (efectivas > cupo) efectivas = cupo;
                if (efectivas > UINT64_MAX - base) efectivas = UINT64_MAX - base;
                if (efectivas > 0 && base + efectivas > max_num) max_num = base + efectivas;
            } else {
                efectivas = 0;  // fuera de cota: se consume sin escribir
            }
            k_sim += efectivas;
        }
        if (max_num > d->xref_n && !xref_reservar_exacto(d, (size_t)max_num)) {
            free(datos);
            return 0;
        }
        // Segunda pasada: decodificar, acotando a las filas que quedan.
        for (int i = 0; i < pares && k < filas; i++) {
            uint64_t base = (uint64_t)pdf_num(pdf_array_get(ind, 2 * i), 0);
            uint64_t total = (uint64_t)pdf_num(pdf_array_get(ind, 2 * i + 1), 0);
            uint64_t total_ef = (uint64_t)filas - k;
            if (total < total_ef) total_ef = total;
            if (base < (uint64_t)PDF_OBJETOS_MAX) {
                uint64_t cupo = (uint64_t)PDF_OBJETOS_MAX - base;
                if (total_ef > cupo) total_ef = cupo;
                if (total_ef > UINT64_MAX - base) total_ef = UINT64_MAX - base;
                if (total_ef > 0)
                    leer_xref_rango(d, datos + k * fila, ancho, (size_t)base, (size_t)total_ef, 0);
            } else {
                total_ef = 0;  // fuera de cota: se consume sin escribir
            }
            k += (size_t)total_ef;
        }
    } else {
        long long tam = numero_directo(dic, "Size");
        if (tam < 0) {
            free(datos);
            return 0;
        }
        size_t n_lim = (size_t)tam < filas ? (size_t)tam : filas;
        if (n_lim > (size_t)PDF_OBJETOS_MAX) n_lim = (size_t)PDF_OBJETOS_MAX;
        int rapido = ancho[0] == 1 &&
                     ((ancho[1] == 6 && ancho[2] == 2) || (ancho[1] == 5 && ancho[2] == 2) ||
                      (ancho[1] == 4 && ancho[2] == 2) || (ancho[1] == 4 && ancho[2] == 1) ||
                      (ancho[1] == 3 && ancho[2] == 2));
        int fresco = 0;
        if (n_lim > 0 && d->xref_n == 0) {
            if (rapido) {
                // Todas las entradas 0..n_lim-1 se escriben: xref no se inicializa.
                if (!xref_reservar_fresco(d, n_lim, 0)) {
                    free(datos);
                    return 0;
                }
                fresco = 1;
            } else if (!xref_reservar_exacto(d, n_lim)) {
                free(datos);
                return 0;
            }
        } else if (n_lim > d->xref_n && !xref_reservar_exacto(d, n_lim)) {
            free(datos);
            return 0;
        }
        leer_xref_rango(d, datos, ancho, 0, n_lim, fresco);
        k = n_lim;
    }
    free(datos);
    *trailer = o;
    return 1;
}

static int leer_seccion(PdfDoc *d, size_t off, PdfObj **trailer) {
    for (int intento = 0; intento < 2; intento++) {
        if (intento == 1 && d->cabecera_pdf == 0) break;
        if (intento && off > SIZE_MAX - d->cabecera_pdf) continue;
        size_t o = off + (intento ? d->cabecera_pdf : 0);
        if (o >= d->tam) continue;
        if (leer_xref_clasica(d, o, trailer)) return 1;
        if (leer_xref_stream(d, o, trailer)) return 1;
    }
    return 0;
}

// Lee la cadena de secciones xref desde `inicio` (la más nueva) siguiendo
// /Prev y /XRefStm. La primera sección que fija una entrada manda.
static int leer_xref(PdfDoc *d, size_t inicio) {
    size_t visitadas[PDF_SECCIONES_XREF_MAX];
    int n_visitadas = 0;
    size_t off = inicio;
    while (off != 0 && n_visitadas < PDF_SECCIONES_XREF_MAX) {
        int repetida = 0;
        for (int i = 0; i < n_visitadas; i++)
            if (visitadas[i] == off) repetida = 1;
        if (repetida) break;
        visitadas[n_visitadas++] = off;

        PdfObj *trailer = NULL;
        if (!leer_seccion(d, off, &trailer) || !trailer) break;
        if (!d->raiz_ref) d->raiz_ref = (PdfObj *)dict_buscar_texto(trailer, "Root");
        if (dict_buscar_texto(trailer, "Encrypt")) d->cifrado = 1;

        // PDF híbrido: la tabla clásica se completa con un xref stream.
        long long xrefstm = numero_directo(trailer, "XRefStm");
        if (xrefstm > 0 && (uint64_t)xrefstm < (uint64_t)d->tam) {
            PdfObj *otro = NULL;
            // En un PDF híbrido la tabla clásica marca libres los objetos
            // comprimidos: el xref stream puede rellenar esas entradas.
            d->xref_permite_libre = 1;
            (void)leer_xref_stream(d, (size_t)xrefstm, &otro);
            d->xref_permite_libre = 0;
        }
        long long prev = numero_directo(trailer, "Prev");
        off = prev > 0 ? (size_t)prev : 0;
    }
    return n_visitadas > 0;
}

// ------------------------------------------------------------------ reparación

// Última aparición de "startxref" y el desplazamiento que indica.
static size_t buscar_startxref(PdfDoc *d) {
    size_t desde = d->tam > ((size_t)64 << 10) ? d->tam - ((size_t)64 << 10) : 0;
    const uint8_t *q = buscar_bytes_atras(d->datos + desde, d->tam - desde, "startxref", 9);
    if (!q) return SIZE_MAX;
    Lector l = {d, d->datos, d->tam, (size_t)(q - d->datos)};
    Token t;
    if (leer_token(&l, &t) != 1 || !palabra_es(&t, "startxref")) return SIZE_MAX;
    if (leer_token(&l, &t) != 1 || t.tipo != TK_NUM || !t.entero || t.ent < 0) return SIZE_MAX;
    return (size_t)t.ent;
}

// Número y generación escritos justo antes de "obj" en la posición j.
static int cabecera_atras(const PdfDoc *d, size_t j, long long *num, long long *gen) {
    size_t k = j;
    while (k > 0 && es_blanco(d->datos[k - 1])) k--;
    size_t fin_gen = k;
    while (k > 0 && d->datos[k - 1] >= '0' && d->datos[k - 1] <= '9') k--;
    if (k == fin_gen || fin_gen - k > 18) return 0;
    long long g = 0;
    for (size_t i = k; i < fin_gen; i++) g = g * 10 + (d->datos[i] - '0');
    while (k > 0 && es_blanco(d->datos[k - 1])) k--;
    size_t fin_num = k;
    while (k > 0 && d->datos[k - 1] >= '0' && d->datos[k - 1] <= '9') k--;
    if (k == fin_num || fin_num - k > 18) return 0;
    if (k > 0 && !es_delimitador(d->datos[k - 1])) return 0;
    long long nn = 0;
    for (size_t i = k; i < fin_num; i++) nn = nn * 10 + (d->datos[i] - '0');
    *num = nn;
    *gen = g;
    return 1;
}

// Reparación básica: se recorren las cabeceras "N G obj" y los trailer del
// fichero, se recuperan los objetos de los object streams y se busca /Catalog
// si no hay /Root. No pretende arreglar un PDF arbitrariamente roto.
static int reparar(PdfDoc *d) {
    if (d->reparado) return d->raiz_ref != NULL;
    d->reparado = 1;

    // 1. Cabeceras de objeto; la última aparición manda (actualizaciones).
    for (size_t i = 0; i + 3 <= d->tam;) {
        const uint8_t *q = buscar_bytes(d->datos + i, d->tam - i, (const uint8_t *)"obj", 3);
        if (!q) break;
        size_t j = (size_t)(q - d->datos);
        i = j + 3;
        if (j + 3 < d->tam && !es_delimitador(d->datos[j + 3])) continue;
        long long num = 0, gen = 0;
        if (!cabecera_atras(d, j, &num, &gen)) continue;
        if (num <= 0 || (uint64_t)num >= (uint64_t)PDF_OBJETOS_MAX) continue;
        if (!xref_asegurar(d, (size_t)num + 1)) continue;
        XrefEntrada *e = &d->xref[num];
        e->tipo = 1;
        e->desplazamiento = 0;
        // El desplazamiento es el del primer dígito del número.
        size_t k = j;
        while (k > 0 && es_blanco(d->datos[k - 1])) k--;
        while (k > 0 && d->datos[k - 1] >= '0' && d->datos[k - 1] <= '9') k--;
        while (k > 0 && es_blanco(d->datos[k - 1])) k--;
        while (k > 0 && d->datos[k - 1] >= '0' && d->datos[k - 1] <= '9') k--;
        e->desplazamiento = (uint64_t)k;
        e->generacion = (uint16_t)(gen & 0xFFFF);
        e->objstm = 0;
        e->indice = 0;
    }

    // 2. Trailer con /Root (el último del fichero es el más nuevo).
    for (size_t i = 0; i + 7 <= d->tam;) {
        const uint8_t *q = buscar_bytes(d->datos + i, d->tam - i, (const uint8_t *)"trailer", 7);
        if (!q) break;
        size_t j = (size_t)(q - d->datos) + 7;
        i = j;
        Lector l = {d, d->datos, d->tam, j};
        PdfObj *t = leer_valor(&l);
        if (t && t->tipo == PDF_DIC) {
            const PdfObj *root = dict_buscar_texto(t, "Root");
            if (root) d->raiz_ref = (PdfObj *)root;
            if (dict_buscar_texto(t, "Encrypt")) d->cifrado = 1;
        }
    }

    // 3. Objetos escondidos en object streams: se registran sus números.
    size_t n_directos = d->xref_n;
    for (size_t num = 1; num < n_directos; num++) {
        if (d->xref[num].tipo != 1) continue;
        const PdfObj *o = resolver_numero(d, (int)num);
        if (!o || o->tipo != PDF_STREAM) continue;
        const PdfObj *tipo = pdf_dict_get(o, "Type");
        if (!tipo || pdf_tipo(tipo) != PDF_NOMBRE || strcmp(pdf_nombre(tipo), "ObjStm") != 0)
            continue;
        double n_d = pdf_num(pdf_dict_get(o, "N"), 0);
        double first_d = pdf_num(pdf_dict_get(o, "First"), -1);
        if (!(n_d >= 0 && n_d <= (double)(1 << 24)) || !(first_d >= 0)) continue;
        size_t sn = 0;
        uint8_t *datos = decodificar_flujo(d, o, &sn);
        if (!datos) continue;
        size_t primero = (size_t)first_d;
        if (primero <= sn) {
            Lector l = {d, datos, primero, 0};
            for (size_t idx = 0; idx < (size_t)n_d; idx++) {
                Token t1, t2;
                if (leer_token(&l, &t1) != 1 || t1.tipo != TK_NUM || !t1.entero) break;
                if (leer_token(&l, &t2) != 1 || t2.tipo != TK_NUM || !t2.entero) break;
                if (t1.ent <= 0 || (uint64_t)t1.ent >= (uint64_t)PDF_OBJETOS_MAX) continue;
                xref_poner(d, (size_t)t1.ent, 2, 0, (uint32_t)num, (uint32_t)idx, 0);
            }
        }
        free(datos);
    }

    // 4. Sin /Root utilizable: el objeto que contenga /Catalog.
    if (!referencia_util(d, d->raiz_ref)) {
        size_t cursor = 0;             // hasta dónde se ha buscado "obj"
        size_t ultimo_obj = SIZE_MAX;  // inicio del último "obj" visto
        for (size_t i = 0; i + 8 <= d->tam;) {
            const uint8_t *q = buscar_bytes(d->datos + i, d->tam - i, (const uint8_t *)"/Catalog", 8);
            if (!q) break;
            size_t j = (size_t)(q - d->datos);
            i = j + 8;
            // "obj" más cercano por delante de j. El barrido solo avanza: con
            // muchos /Catalog no se repite el retroceso desde j (antes O(tam²)).
            while (cursor < j) {
                const uint8_t *r =
                    buscar_bytes(d->datos + cursor, j - cursor, (const uint8_t *)"obj", 3);
                if (!r) {
                    // Nada más antes de j: el siguiente barrido sigue aquí (dos
                    // bytes atrás, por si un "obj" cruza el borde).
                    cursor = j > 2 ? j - 2 : 0;
                    break;
                }
                ultimo_obj = (size_t)(r - d->datos);
                cursor = ultimo_obj + 3;
            }
            if (ultimo_obj == SIZE_MAX) continue;
            long long num = 0, gen = 0;
            if (!cabecera_atras(d, ultimo_obj, &num, &gen)) continue;
            if (num <= 0 || num > INT_MAX) continue;
            const PdfObj *o = resolver_numero(d, (int)num);
            if (!o) continue;
            const PdfObj *tipo = pdf_dict_get(o, "Type");
            if (tipo && pdf_tipo(tipo) == PDF_NOMBRE && strcmp(pdf_nombre(tipo), "Catalog") == 0) {
                d->raiz_ref = obj_ref(d, num, gen);
                break;
            }
        }
    }
    return d->raiz_ref != NULL;
}

// ------------------------------------------------------------------ páginas

static size_t mezcla_puntero(const void *p) {
    uint64_t x = (uint64_t)(uintptr_t)p;
    x ^= x >> 33;
    x *= UINT64_C(0xff51afd7ed558ccd);
    x ^= x >> 33;
    x *= UINT64_C(0xc4ceb9fe1a85ec53);
    x ^= x >> 33;
    return (size_t)x;
}

static void conjunto_liberar(Conjunto *c) {
    free(c->claves);
    c->claves = NULL;
    c->capacidad = 0;
    c->ocupados = 0;
}

static int conjunto_crecer(Conjunto *c) {
    if (c->capacidad > SIZE_MAX / 2 / sizeof(PdfObj *)) return 0;
    size_t capacidad = c->capacidad ? c->capacidad * 2 : 64;
    const PdfObj **nuevas = a_calloc(capacidad, sizeof *nuevas);
    if (!nuevas) return 0;
    size_t mascara = capacidad - 1;
    for (size_t i = 0; i < c->capacidad; i++) {
        const PdfObj *o = c->claves[i];
        if (!o) continue;
        size_t j = mezcla_puntero(o) & mascara;
        while (nuevas[j]) j = (j + 1) & mascara;
        nuevas[j] = o;
    }
    free(c->claves);
    c->claves = nuevas;
    c->capacidad = capacidad;
    return 1;
}

// 1: nuevo, 0: ya estaba, -1: sin memoria.
static int conjunto_insertar(Conjunto *c, const PdfObj *o) {
    if (!c->capacidad || (c->ocupados + 1) * 10 > c->capacidad * 7) {
        if (!conjunto_crecer(c)) return -1;
    }
    size_t mascara = c->capacidad - 1;
    size_t i = mezcla_puntero(o) & mascara;
    while (c->claves[i]) {
        if (c->claves[i] == o) return 0;
        i = (i + 1) & mascara;
    }
    c->claves[i] = o;
    c->ocupados++;
    return 1;
}

typedef struct {
    const PdfObj **pila;
    size_t n, cap;
    Conjunto vistos;
} Recorrido;

static void recorrido_liberar(Recorrido *r) {
    free(r->pila);
    conjunto_liberar(&r->vistos);
}

static int recorrido_empujar(Recorrido *r, const PdfObj *o) {
    if (r->n == r->cap) {
        if (r->cap > (SIZE_MAX - 64) / 3) return 0;
        size_t cap = r->cap ? r->cap + r->cap / 2 + 64 : 256;
        if (cap > SIZE_MAX / sizeof *r->pila) return 0;
        const PdfObj **nueva = a_realloc(r->pila, cap * sizeof *nueva);
        if (!nueva) return 0;
        r->pila = nueva;
        r->cap = cap;
    }
    r->pila[r->n++] = o;
    return 1;
}

// ------------------------------------------------------------------ herencia

static int normalizar_rotacion(double r) {
    if (!isfinite(r) || r < -1e9 || r > 1e9) return 0;
    long cuartos = lround(r / 90.0);
    return (int)(((cuartos % 4) + 4) % 4) * 90;
}

// Como pdf_dict_get, pero un valor null cuenta como ausente (la especificación
// dice que null equivale a no tener la entrada): importa para la herencia.
static const PdfObj *dict_get_util(const PdfObj *o, const char *clave) {
    const PdfObj *v = pdf_dict_get(o, clave);
    return v && pdf_tipo(v) != PDF_NULL ? v : NULL;
}

// Aplica al estado los atributos heredables que fija un nodo: la primera
// aparición manda, así que lo ya reunido no se toca.
static void heredado_aplicar(const PdfObj *nodo, Heredado *h) {
    if (!h->media) h->media = dict_get_util(nodo, "MediaBox");
    if (!h->crop) h->crop = dict_get_util(nodo, "CropBox");
    if (!h->recursos) h->recursos = dict_get_util(nodo, "Resources");
    if (!h->hay_rotacion) {
        const PdfObj *o = dict_get_util(nodo, "Rotate");
        if (o) {
            h->hay_rotacion = 1;
            h->rotacion = normalizar_rotacion(pdf_num(o, 0));
        }
    }
    if (!h->hay_userunit) {
        const PdfObj *o = dict_get_util(nodo, "UserUnit");
        if (o) {
            h->hay_userunit = 1;
            double v = pdf_num(o, 0);
            h->userunit = (v > 0 && isfinite(v)) ? v : 1;
        }
    }
}

// Fija en el estado los atributos del nodo: al bajar por el árbol, el nodo es
// más cercano a la página que nada de lo que venga de arriba, así que manda.
static void heredado_fijar(const PdfObj *nodo, Heredado *h) {
    const PdfObj *v = dict_get_util(nodo, "MediaBox");
    if (v) h->media = v;
    v = dict_get_util(nodo, "CropBox");
    if (v) h->crop = v;
    v = dict_get_util(nodo, "Resources");
    if (v) h->recursos = v;
    v = dict_get_util(nodo, "Rotate");
    if (v) {
        h->hay_rotacion = 1;
        h->rotacion = normalizar_rotacion(pdf_num(v, 0));
    }
    v = dict_get_util(nodo, "UserUnit");
    if (v) {
        h->hay_userunit = 1;
        double u = pdf_num(v, 0);
        h->userunit = (u > 0 && isfinite(u)) ? u : 1;
    }
}

// Completa `h` con lo que falte de `arriba`, que es el estado de un ancestro.
static void heredado_unir(Heredado *h, const Heredado *arriba) {
    if (!h->media) h->media = arriba->media;
    if (!h->crop) h->crop = arriba->crop;
    if (!h->recursos) h->recursos = arriba->recursos;
    if (!h->hay_rotacion && arriba->hay_rotacion) {
        h->hay_rotacion = 1;
        h->rotacion = arriba->rotacion;
    }
    if (!h->hay_userunit && arriba->hay_userunit) {
        h->hay_userunit = 1;
        h->userunit = arriba->userunit;
    }
}

static int heredado_igual(const Heredado *a, const Heredado *b) {
    return a->media == b->media && a->crop == b->crop && a->recursos == b->recursos &&
           a->rotacion == b->rotacion && a->hay_rotacion == b->hay_rotacion &&
           a->userunit == b->userunit && a->hay_userunit == b->hay_userunit;
}

// ------------------------------------------------------------------ índice plano

// El árbol de páginas del infinito es una cadena de un millón de nodos /Pages
// metidos en object streams: localizar una página obliga a resolver la cadena
// entera, decodificando casi un object stream por nodo.
//
// Cuando localizar una página ya ha decodificado más de PDF_INDICE_UMBRAL
// object streams, se leen todos de una vez y se guarda solo el esqueleto de
// nodos /Pages: nunca los objetos enteros, que se analizan sin construir
// PdfObj. Un recorrido en memoria reparte después los números de página y
// queda una tabla plana, paginas[i] = objeto de la página i+1: pedir una
// página pasa a ser resolver un objeto.
//
// Ese mismo recorrido arrastra la herencia efectiva (/MediaBox, /CropBox,
// /Rotate, /UserUnit, /Resources) y la guarda por página: abrir una página
// honda tampoco sube su cadena /Parent.
//
// El índice solo se usa si cuadra con la xref activa: cada objeto encontrado
// dentro de un object stream debe ser el que la xref sitúa ahí, y todo objeto
// que la xref da por comprimido debe aparecer en su stream. Si algo no cuadra,
// se descarta y se sigue con el recorrido normal.

typedef struct {
    uint32_t num;        // número de objeto del nodo /Pages
    uint32_t hijos;      // índice del primer hijo en `hijos`
    uint32_t n_hijos;
    uint32_t referencia;  // si el objeto era una referencia, a qué apunta
    uint16_t attrs;       // atributos heredables que fija (máscara INDICE_ATTR_*)
} NodoIndice;

// Atributos heredables que puede fijar un nodo, en la máscara de NodoIndice.
#define INDICE_ATTR_MEDIA 1u
#define INDICE_ATTR_CROP 2u
#define INDICE_ATTR_RECURSOS 4u
#define INDICE_ATTR_ROTACION 8u
#define INDICE_ATTR_USERUNIT 16u

// Esqueleto /Pages mientras se construye el índice.
typedef struct {
    NodoIndice *nodos;
    uint32_t n_nodos, cap_nodos;
    uint32_t *hijos;
    uint32_t n_hijos, cap_hijos;
    uint32_t *nodo_de;   // por número de objeto: índice de nodo + 1 (0: no es nodo)
    uint32_t nodo_de_n;  // tamaño de nodo_de (el de la xref)
    uint64_t bytes;      // memoria viva del esqueleto (64 bits)
} Esqueleto;

// Lo que interesa de un objeto leído sin construirlo.
typedef struct {
    uint32_t *hijos;
    uint32_t n_hijos, cap_hijos;
    uint16_t attrs;  // atributos heredables que fija (INDICE_ATTR_*)
    int es_dict;
    int es_ref;
    uint32_t referencia;
    int tiene_kids;
    int raro;  // /Kids no es un array de referencias simples
} NodoCrudo;

// Entrada de la pila del recorrido del esqueleto: un número de objeto o un
// objeto directo, con el /Parent que lo empujó y el estado heredado de este.
typedef struct {
    uint32_t num;
    uint32_t padre;
    uint32_t estado;
    const PdfObj *obj;
} EntradaIndice;

// ¿Caben `nuevo` bytes quitando `viejo`? Memoria en 64 bits, sin desbordar.
static int indice_cabe(uint64_t actuales, uint64_t viejo, uint64_t nuevo) {
    if (actuales < viejo || nuevo > PDF_INDICE_BYTES_MAX) return 0;
    return actuales - viejo <= PDF_INDICE_BYTES_MAX - nuevo;
}

static int esqueleto_reservar_nodos(Esqueleto *e, uint32_t necesita) {
    if (necesita <= e->cap_nodos) return 1;
    uint64_t cap = e->cap_nodos ? e->cap_nodos : 1024;
    while (cap < necesita) {
        if (cap > (uint64_t)PDF_INDICE_NODOS_MAX / 2) {
            cap = PDF_INDICE_NODOS_MAX;
            break;
        }
        cap *= 2;
    }
    if (cap < necesita) return 0;
    uint64_t viejo = (uint64_t)e->cap_nodos * sizeof(NodoIndice);
    uint64_t nuevo = cap * sizeof(NodoIndice);
    if (!indice_cabe(e->bytes, viejo, nuevo)) return 0;
    NodoIndice *p = a_realloc(e->nodos, (size_t)nuevo);
    if (!p) return 0;
    e->nodos = p;
    e->cap_nodos = (uint32_t)cap;
    e->bytes = e->bytes - viejo + nuevo;
    return 1;
}

static int esqueleto_reservar_hijos(Esqueleto *e, uint32_t necesita) {
    if (necesita <= e->cap_hijos) return 1;
    uint64_t cap = e->cap_hijos ? e->cap_hijos : 1024;
    while (cap < necesita) {
        if (cap > (uint64_t)PDF_INDICE_NODOS_MAX / 2) {
            cap = PDF_INDICE_NODOS_MAX;
            break;
        }
        cap *= 2;
    }
    if (cap < necesita) return 0;
    uint64_t viejo = (uint64_t)e->cap_hijos * sizeof(uint32_t);
    uint64_t nuevo = cap * sizeof(uint32_t);
    if (!indice_cabe(e->bytes, viejo, nuevo)) return 0;
    uint32_t *p = a_realloc(e->hijos, (size_t)nuevo);
    if (!p) return 0;
    e->hijos = p;
    e->cap_hijos = (uint32_t)cap;
    e->bytes = e->bytes - viejo + nuevo;
    return 1;
}

static int esqueleto_agregar(Esqueleto *e, uint32_t num, const NodoCrudo *nc) {
    if (num >= e->nodo_de_n || e->n_nodos >= PDF_INDICE_NODOS_MAX) return 0;
    if (!esqueleto_reservar_nodos(e, e->n_nodos + 1)) return 0;
    if (nc->n_hijos > 0) {
        if (nc->n_hijos > UINT32_MAX - e->n_hijos) return 0;
        if (!esqueleto_reservar_hijos(e, e->n_hijos + nc->n_hijos)) return 0;
        memcpy(e->hijos + e->n_hijos, nc->hijos, nc->n_hijos * sizeof *nc->hijos);
    }
    NodoIndice *nd = &e->nodos[e->n_nodos];
    nd->num = num;
    nd->hijos = e->n_hijos;
    nd->n_hijos = nc->n_hijos;
    nd->referencia = nc->referencia;
    nd->attrs = nc->attrs;
    e->n_hijos += nc->n_hijos;
    e->nodo_de[num] = e->n_nodos + 1;
    e->n_nodos++;
    return 1;
}

static int esqueleto_agregar_ref(Esqueleto *e, uint32_t num, uint32_t referencia) {
    NodoCrudo nc = {0};
    nc.referencia = referencia;
    return esqueleto_agregar(e, num, &nc);
}

static uint32_t esqueleto_buscar(const Esqueleto *e, uint32_t num) {
    if (num >= e->nodo_de_n || e->nodo_de[num] == 0) return UINT32_MAX;
    return e->nodo_de[num] - 1;
}

static void esqueleto_liberar(Esqueleto *e) {
    free(e->nodos);
    free(e->hijos);
    free(e->nodo_de);
    memset(e, 0, sizeof *e);
}

static int crudo_agregar_hijo(NodoCrudo *nc, uint32_t num) {
    if (nc->n_hijos == nc->cap_hijos) {
        if (nc->cap_hijos >= ((uint32_t)1 << 20)) return 0;
        uint32_t cap = nc->cap_hijos ? nc->cap_hijos * 2 : 8;
        uint32_t *p = a_realloc(nc->hijos, (size_t)cap * sizeof *p);
        if (!p) return 0;
        nc->hijos = p;
        nc->cap_hijos = cap;
    }
    nc->hijos[nc->n_hijos++] = num;
    return 1;
}

// Siguiente token crudo desde *pos, saltando blancos y comentarios: deja su
// extensión en [*ini, *fin) y avanza *pos. Devuelve 0 al final del flujo.
static int token_crudo(const uint8_t *p, size_t n, size_t *pos, size_t *ini, size_t *fin) {
    while (*pos < n) {
        uint8_t c = p[*pos];
        if (es_blanco(c)) {
            (*pos)++;
        } else if (c == '%') {
            while (*pos < n && p[*pos] != '\n' && p[*pos] != '\r') (*pos)++;
        } else {
            break;
        }
    }
    if (*pos >= n) return 0;
    *ini = *pos;
    uint8_t c = p[*pos];
    if (es_delimitador(c)) {
        (*pos)++;  // delimitador suelto: un byte
    } else {
        while (*pos < n && !es_delimitador(p[*pos])) (*pos)++;
    }
    *fin = *pos;
    return 1;
}

// ¿El token [ini, fin) es un entero decimal (con signo opcional)?
static int token_entero(const uint8_t *p, size_t ini, size_t fin) {
    size_t i = ini;
    if (i < fin && (p[i] == '+' || p[i] == '-')) i++;
    if (i == fin) return 0;
    for (; i < fin; i++)
        if (p[i] < '0' || p[i] > '9') return 0;
    return 1;
}

// Consume un valor PDF completo (escalar, cadena, array o diccionario) sin
// construir Token ni tocar la arena ni el documento. Lo usan los diccionarios de
// nivel superior para saltarse las claves que el índice no mira (p. ej. los
// millones de /Outlines de `infinito`). Devuelve 0 si el flujo está truncado o
// mal formado, para que decida el camino secuencial.
static int saltar_valor_crudo(Lector *l) {
    size_t pos = l->pos;
    const uint8_t *p = l->p;
    size_t n = l->n;
    uint8_t pila[PDF_PROFUNDIDAD_MAX];  // 0: array, 1: diccionario
    int prof = 0;
    for (;;) {
        while (pos < n) {
            uint8_t c = p[pos];
            if (es_blanco(c)) {
                pos++;
            } else if (c == '%') {
                while (pos < n && p[pos] != '\n' && p[pos] != '\r') pos++;
            } else {
                break;
            }
        }
        if (pos >= n) return 0;
        uint8_t c = p[pos];
        if (c == '[' || (c == '<' && pos + 1 < n && p[pos + 1] == '<')) {
            if (prof >= PDF_PROFUNDIDAD_MAX) return 0;
            pila[prof++] = c == '[' ? 0 : 1;
            pos += c == '[' ? 1 : 2;
            continue;
        }
        if (c == ']' || c == '>') {
            if (prof == 0 || pila[prof - 1] != (c == ']' ? 0 : 1)) return 0;
            if (c == '>') {
                // Un diccionario cierra con ">>"; un ">" suelto está mal formado.
                if (pos + 1 >= n || p[pos + 1] != '>') return 0;
                pos += 2;
            } else {
                pos++;
            }
            prof--;
            if (prof == 0) {
                l->pos = pos;
                return 1;
            }
            continue;
        }
        if (c == '<') {  // cadena hexadecimal (<< ya se trató arriba)
            size_t j = pos + 1;
            while (j < n && p[j] != '>') j++;
            if (j >= n) return 0;
            pos = j + 1;
            if (prof == 0) {
                l->pos = pos;
                return 1;
            }
            continue;
        }
        if (c == '(') {
            int nivel = 1;
            size_t j = pos + 1;
            while (j < n) {
                uint8_t x = p[j];
                if (x == '\\') {
                    j += (j + 1 < n) ? 2 : 1;
                    continue;
                }
                j++;
                if (x == '(') {
                    nivel++;
                } else if (x == ')') {
                    nivel--;
                    if (nivel == 0) break;
                }
            }
            if (nivel != 0) return 0;  // sin cerrar
            pos = j;
            if (prof == 0) {
                l->pos = pos;
                return 1;
            }
            continue;
        }
        if (c == ')' || c == '{' || c == '}') {  // basura suelta: como leer_token
            pos++;
            continue;
        }
        if (c == '/') {
            pos++;
            while (pos < n && !es_delimitador(p[pos])) pos++;
            if (prof == 0) {
                l->pos = pos;
                return 1;
            }
            continue;
        }
        // Token regular: número, booleano, null o palabra.
        size_t ini = pos;
        while (pos < n && !es_delimitador(p[pos])) pos++;
        if (token_entero(p, ini, pos)) {
            // ¿Sigue "G R"? Si no, el número es el valor y los tokens que vienen
            // detrás son del contenedor: se mira sin perder pos.
            size_t q = pos, a, b;
            if (token_crudo(p, n, &q, &a, &b) && token_entero(p, a, b)) {
                size_t q2 = q;
                if (token_crudo(p, n, &q2, &a, &b) && b - a == 1 && p[a] == 'R') pos = q2;
            }
        }
        if (prof == 0) {
            l->pos = pos;
            return 1;
        }
    }
}

// Consume un valor completo sin construir PdfObj: solo apunta si el objeto es
// un diccionario con /Kids (nodo /Pages) y cuáles son sus hijos. Así se puede
// mirar dentro de un object stream sin llenar la arena con todos sus objetos.
static int analizar_nodo_crudo(Lector *l, NodoCrudo *nc, uint32_t **buf_hijos, uint32_t *cap_hijos) {
    memset(nc, 0, sizeof *nc);
    if (buf_hijos && cap_hijos) {
        nc->hijos = *buf_hijos;
        nc->cap_hijos = *cap_hijos;
    }
    int prof = 0;
    int clave = 0;  // 1 mientras el valor en curso es /Kids
    int prof_kids = 0;
    for (;;) {
        Token t;
        if (leer_token(l, &t) != 1) return 0;
        switch (t.tipo) {
            case TK_ARRAY_ABRE:
            case TK_DICT_ABRE:
                if (prof == 0) nc->es_dict = t.tipo == TK_DICT_ABRE;
                prof++;
                if (prof > PDF_PROFUNDIDAD_MAX) return 0;
                if (prof == 2 && clave == 1) {
                    if (t.tipo == TK_ARRAY_ABRE) {
                        nc->tiene_kids = 1;
                        nc->n_hijos = 0;  // la última /Kids manda
                        prof_kids = 2;
                    } else {
                        nc->raro = 1;
                    }
                } else if (prof_kids == 2 && prof > 2) {
                    nc->raro = 1;  // contenedor anidado dentro de /Kids
                }
                break;
            case TK_ARRAY_CIERRA:
            case TK_DICT_CIERRA:
                if (prof == 0) return 0;
                prof--;
                if (prof == 0) return 1;
                if (prof == 1) {
                    if (prof_kids == 2) prof_kids = 0;
                    clave = 0;
                }
                break;
            case TK_NOMBRE:
                if (prof == 0) return 1;
                if (prof == 1) {
                    // Dentro de un array de nivel superior no hay claves: nombres
                    // como los de [/ICCBased 5 0 R] o [10 0 R /Fit] no lo son.
                    if (!nc->es_dict) break;
                    if (clave == 1) {  // /Kids seguido de un nombre: mal formado
                        nc->raro = 1;
                        clave = 0;
                        break;
                    }
                    if (t.n == 4 && memcmp(t.p, "Kids", 4) == 0) {
                        clave = 1;
                        break;
                    }
                    clave = 0;
                    if (t.n == 8 && memcmp(t.p, "MediaBox", 8) == 0)
                        nc->attrs |= INDICE_ATTR_MEDIA;
                    else if (t.n == 7 && memcmp(t.p, "CropBox", 7) == 0)
                        nc->attrs |= INDICE_ATTR_CROP;
                    else if (t.n == 9 && memcmp(t.p, "Resources", 9) == 0)
                        nc->attrs |= INDICE_ATTR_RECURSOS;
                    else if (t.n == 6 && memcmp(t.p, "Rotate", 6) == 0)
                        nc->attrs |= INDICE_ATTR_ROTACION;
                    else if (t.n == 8 && memcmp(t.p, "UserUnit", 8) == 0)
                        nc->attrs |= INDICE_ATTR_USERUNIT;
                    // Todo nombre en prof == 1 de un dict es una clave: se salta
                    // su valor (atributo o no) sin tokenizarlo.
                    if (!saltar_valor_crudo(l)) return 0;
                }
                break;
            case TK_NUM:
                if (prof == 0) {
                    // Una referencia suelta o un número: el valor acaba aquí.
                    if (t.entero) {
                        size_t guardado = l->pos;
                        Token t2, t3;
                        if (leer_token(l, &t2) == 1 && t2.tipo == TK_NUM && t2.entero &&
                            leer_token(l, &t3) == 1 && palabra_es(&t3, "R")) {
                            nc->es_ref = 1;
                            nc->referencia =
                                t.ent > 0 && (uint64_t)t.ent <= UINT32_MAX ? (uint32_t)t.ent : 0;
                            return 1;
                        }
                        l->pos = guardado;
                    }
                    return 1;
                }
                if (prof == 1) {
                    if (clave == 1) nc->raro = 1;  // /Kids no es un array
                    clave = 0;
                    break;
                }
                if (prof_kids == 2 && prof == 2) {
                    if (t.entero) {
                        size_t guardado = l->pos;
                        Token t2, t3;
                        if (leer_token(l, &t2) == 1 && t2.tipo == TK_NUM && t2.entero &&
                            leer_token(l, &t3) == 1 && palabra_es(&t3, "R")) {
                            uint32_t num =
                                t.ent > 0 && (uint64_t)t.ent <= UINT32_MAX ? (uint32_t)t.ent : 0;
                            if (!crudo_agregar_hijo(nc, num)) return 0;
                        } else {
                            l->pos = guardado;
                            nc->raro = 1;
                        }
                    } else {
                        nc->raro = 1;
                    }
                }
                break;
            default:
                if (prof == 0) return 1;  // valor escalar suelto
                if (prof == 1) {
                    if (clave == 1) nc->raro = 1;
                    clave = 0;
                } else if (prof_kids == 2 && prof == 2) {
                    nc->raro = 1;
                }
                break;
        }
    }
}

// Clasificación de cada objeto de la xref mientras se leen los object streams,
// en dos bits por objeto: visto y era diccionario. Así el recorrido del
// esqueleto sabe qué objetos comprimidos son hojas sin resolverlos.
static void clase_marcar(uint8_t *clase, size_t num, int es_dict) {
    uint8_t bit = (uint8_t)(1u << ((num & 3) * 2));
    clase[num >> 2] |= bit;
    if (es_dict) clase[num >> 2] |= (uint8_t)(bit << 1);
}

static int clase_tiene(const uint8_t *clase, size_t num, int dict) {
    return (clase[num >> 2] >> ((num & 3) * 2 + (dict ? 1 : 0))) & 1;
}

// Lee un object stream y anota sus nodos /Pages en el esqueleto.
static int indice_escanear(PdfDoc *d, Esqueleto *e, uint32_t numstm, uint8_t *clase) {
    const PdfObj *stm = resolver_numero(d, (int)numstm);
    if (!stm || stm->tipo != PDF_STREAM) return 0;
    const PdfObj *dic = stm->u.flujo.dic;
    const PdfObj *tipo = dict_buscar_texto(dic, "Type");
    if (tipo && (tipo->tipo != PDF_NOMBRE || tipo->u.nombre.n != 6 ||
                 memcmp(tipo->u.nombre.p, "ObjStm", 6) != 0))
        return 0;
    long long n_n = numero_directo(dic, "N");
    long long first = numero_directo(dic, "First");
    if (n_n <= 0 || first < 0) return 0;
    if ((uint64_t)n_n > (uint64_t)PDF_OBJETOS_MAX) return 0;
    size_t n = 0;
    const uint8_t *datos = objstm_datos(d, numstm, &n, NULL);
    if (!datos) return 0;
    if ((uint64_t)first > (uint64_t)n) return 0;
    Lector l = {d, datos, n, 0};
    uint32_t *buf_hijos = NULL;
    uint32_t cap_hijos = 0;
    int ok_scan = 1;
    for (long long i = 0; i < n_n; i++) {
        Token t1, t2;
        if (leer_token(&l, &t1) != 1 || t1.tipo != TK_NUM || !t1.entero) { ok_scan = 0; break; }
        if (leer_token(&l, &t2) != 1 || t2.tipo != TK_NUM || !t2.entero) { ok_scan = 0; break; }
        if (t1.ent <= 0 || (uint64_t)t1.ent >= (uint64_t)d->xref_n) { ok_scan = 0; break; }
        if (t2.ent < 0 || (uint64_t)t2.ent > (uint64_t)n - (uint64_t)first) { ok_scan = 0; break; }
        uint32_t num = (uint32_t)t1.ent;
        // Validación contra la xref activa: el objeto debe ser el que la xref
        // sitúa en este stream.
        if (d->xref[num].tipo != 2 || d->xref[num].objstm != numstm) { ok_scan = 0; break; }
        Lector lv = {d, datos, n, (size_t)first + (size_t)t2.ent};
        NodoCrudo nc;
        int parsed = analizar_nodo_crudo(&lv, &nc, &buf_hijos, &cap_hijos);
        buf_hijos = nc.hijos;
        cap_hijos = nc.cap_hijos;
        if (!parsed) { ok_scan = 0; break; }
        clase_marcar(clase, num, nc.es_dict);
        if (nc.es_dict && nc.tiene_kids) {
            if (nc.raro || !esqueleto_agregar(e, num, &nc)) { ok_scan = 0; break; }
        } else if (nc.es_ref && nc.referencia) {
            if (!esqueleto_agregar_ref(e, num, nc.referencia)) { ok_scan = 0; break; }
        }
    }
    free(buf_hijos);
    return ok_scan;
}

// Números distintos de object stream según la xref activa, en orden.
static int indice_object_streams(PdfDoc *d, uint32_t **lista_out, uint32_t *n_out,
                                 uint64_t *bytes) {
    *lista_out = NULL;
    *n_out = 0;
    size_t bytes_vistos = ((size_t)d->xref_n + 7) / 8;
    if (bytes_vistos == 0) return 0;
    if (*bytes + bytes_vistos > PDF_INDICE_BYTES_MAX) return 0;
    uint8_t *vistos = a_calloc(bytes_vistos, 1);
    if (!vistos) return 0;
    uint64_t total = 0;
    for (size_t i = 1; i < d->xref_n; i++) {
        if (d->xref[i].tipo != 2) continue;
        uint32_t s = d->xref[i].objstm;
        if ((size_t)s >= d->xref_n) {
            free(vistos);
            return 0;
        }
        if (vistos[s >> 3] & (1u << (s & 7))) continue;
        vistos[s >> 3] |= (uint8_t)(1u << (s & 7));
        total++;
    }
    if (total == 0 || total > UINT32_MAX) {
        free(vistos);
        return 0;
    }
    uint64_t bytes_lista = total * sizeof(uint32_t);
    if (bytes_lista > PDF_INDICE_BYTES_MAX - *bytes - bytes_vistos) {
        free(vistos);
        return 0;
    }
    uint32_t *lista = a_malloc((size_t)bytes_lista);
    if (!lista) {
        free(vistos);
        return 0;
    }
    uint32_t k = 0;
    for (size_t i = 1; i < d->xref_n; i++) {
        if (d->xref[i].tipo != 2) continue;
        uint32_t s = d->xref[i].objstm;
        if (!(vistos[s >> 3] & (1u << (s & 7)))) continue;
        vistos[s >> 3] &= (uint8_t)~(1u << (s & 7));
        lista[k++] = s;
    }
    free(vistos);
    *bytes += bytes_lista;
    *lista_out = lista;
    *n_out = (uint32_t)total;
    return 1;
}

static int indice_empujar(EntradaIndice **pila, size_t *n, size_t *cap, uint64_t *bytes,
                          uint32_t num, uint32_t padre, uint32_t estado, const PdfObj *obj) {
    if (*n == *cap) {
        if (*cap > (SIZE_MAX - 64) / 3) return 0;
        size_t nueva = *cap ? *cap + *cap / 2 + 64 : 256;
        if (nueva > SIZE_MAX / sizeof(EntradaIndice)) return 0;
        uint64_t viejo = (uint64_t)*cap * sizeof(EntradaIndice);
        uint64_t nuevo = (uint64_t)nueva * sizeof(EntradaIndice);
        if (!indice_cabe(*bytes, viejo, nuevo)) return 0;
        EntradaIndice *p = a_realloc(*pila, (size_t)nuevo);
        if (!p) return 0;
        *pila = p;
        *cap = nueva;
        *bytes = *bytes - viejo + nuevo;
    }
    (*pila)[(*n)++] = (EntradaIndice){num, padre, estado, obj};
    return 1;
}

// Lo que produce el recorrido del esqueleto: la tabla plana de páginas y, si
// cabe, el estado heredado de cada una.
typedef struct {
    uint32_t *paginas;  // objeto de la página i+1
    uint32_t *padres;   // /Parent con el que se calculó
    uint32_t *estados;  // índice en `tabla`
    Heredado *tabla;    // estados heredados distintos
    uint32_t n_tabla;
    int n_paginas;
} IndicePlano;

// Guarda un estado heredado y devuelve su índice. Deduplica con el anterior
// (el recorrido repite mucho) y respeta el tope de memoria.
static int estado_guardar(Heredado **tabla, uint32_t *n, uint32_t *cap, uint64_t *bytes,
                          const Heredado *h, uint32_t *id) {
    if (*n > 0 && heredado_igual(&(*tabla)[*n - 1], h)) {
        *id = *n - 1;
        return 1;
    }
    if (*n == *cap) {
        uint64_t nueva = *cap ? (uint64_t)*cap + (uint64_t)*cap / 2 + 16 : 64;
        if (nueva > PDF_INDICE_ESTADOS_MAX) return 0;
        uint64_t viejo = (uint64_t)*cap * sizeof(Heredado);
        uint64_t nuevo = nueva * sizeof(Heredado);
        if (!indice_cabe(*bytes, viejo, nuevo)) return 0;
        Heredado *p = a_realloc(*tabla, (size_t)nuevo);
        if (!p) return 0;
        *tabla = p;
        *cap = (uint32_t)nueva;
        *bytes = *bytes - viejo + nuevo;
    }
    (*tabla)[*n] = *h;
    *id = *n;
    (*n)++;
    return 1;
}

// Apunta la página: su objeto, el /Parent que la contenía y el estado heredado
// de ese padre.
static int indice_anotar_pagina(IndicePlano *plano, int *cap, uint64_t *bytes, uint32_t num,
                               uint32_t padre, uint32_t estado) {
    if (plano->n_paginas == INT_MAX) return 0;
    if (plano->n_paginas == *cap) {
        uint64_t nueva = *cap ? (uint64_t)*cap + (uint64_t)*cap / 2 + 64 : 256;
        if (nueva > INT_MAX) return 0;
        uint64_t viejo = (uint64_t)*cap * 3 * sizeof(uint32_t);
        uint64_t nuevo = nueva * 3 * sizeof(uint32_t);
        if (!indice_cabe(*bytes, viejo, nuevo)) return 0;
        uint32_t *p = a_realloc(plano->paginas, (size_t)nueva * sizeof *p);
        if (!p) return 0;
        plano->paginas = p;
        p = a_realloc(plano->padres, (size_t)nueva * sizeof *p);
        if (!p) return 0;
        plano->padres = p;
        p = a_realloc(plano->estados, (size_t)nueva * sizeof *p);
        if (!p) return 0;
        plano->estados = p;
        *cap = (int)nueva;
        *bytes = *bytes - viejo + nuevo;
    }
    plano->paginas[plano->n_paginas] = num;
    plano->padres[plano->n_paginas] = padre;
    plano->estados[plano->n_paginas] = estado;
    plano->n_paginas++;
    return 1;
}

// Apila los hijos de un array /Kids tal cual: las referencias como número y lo
// demás como objeto directo (que el recorrido resolverá o saltará como haría
// el normal).
static int indice_apilar_hijos(EntradaIndice **pila, size_t *n, size_t *cap, uint64_t *bytes,
                               const PdfObj *kids, uint32_t padre, uint32_t estado) {
    for (int i = pdf_array_len(kids) - 1; i >= 0; i--) {
        const PdfObj *h = kids->u.array.v[i];
        uint32_t hn = h && h->tipo == PDF_REF ? (uint32_t)h->u.ref.num : 0;
        if (!indice_empujar(pila, n, cap, bytes, hn, padre, estado, hn ? NULL : h)) return 0;
    }
    return 1;
}

// Recorre el esqueleto en orden de documento, como recorrer_paginas, apunta el
// objeto de cada hoja y arrastra por el camino la herencia efectiva: al llegar a
// una página ya se sabe su /Parent y el estado heredado de ese padre, sin subir
// la cadena al abrirla.
static int indice_recorrer(PdfDoc *d, Esqueleto *e, const uint8_t *clase, IndicePlano *plano,
                           uint64_t *bytes) {
    EntradaIndice *pila = NULL;
    size_t n_pila = 0, cap_pila = 0;
    Conjunto directos = {0};
    int cap_paginas = 0;
    uint32_t cap_tabla = 0;
    int herencia = 1;
    int ok = 0;
    memset(plano, 0, sizeof *plano);

    size_t bytes_visitados = ((size_t)d->xref_n + 7) / 8;
    if (bytes_visitados == 0) bytes_visitados = 1;
    if (*bytes + bytes_visitados > PDF_INDICE_BYTES_MAX) return 0;
    uint8_t *visitados = a_calloc(bytes_visitados, 1);
    if (!visitados) return 0;
    *bytes += bytes_visitados;
    if (d->raiz_num > 0 && (size_t)d->raiz_num < d->xref_n)
        visitados[d->raiz_num >> 3] |= (uint8_t)(1u << (d->raiz_num & 7));

    Heredado vacio;
    memset(&vacio, 0, sizeof vacio);
    uint32_t estado_raiz = 0;
    if (!estado_guardar(&plano->tabla, &plano->n_tabla, &cap_tabla, bytes, &vacio, &estado_raiz))
        herencia = 0;

    if (!indice_empujar(&pila, &n_pila, &cap_pila, bytes, 0, 0, estado_raiz, d->raiz)) goto fin;
    while (n_pila > 0) {
        EntradaIndice ent = pila[--n_pila];
        if (ent.num == 0) {
            const PdfObj *o = ent.obj ? pdf_resolver(d, ent.obj) : NULL;
            if (!o || pdf_tipo(o) != PDF_DIC) continue;
            int nuevo = conjunto_insertar(&directos, o);
            if (nuevo < 0 || directos.ocupados > PDF_INDICE_DIRECTOS_MAX) goto fin;
            if (nuevo == 0) continue;
            const PdfObj *kids = pdf_dict_get(o, "Kids");
            if (!kids || pdf_tipo(kids) != PDF_ARRAY) goto fin;  // hoja directa: sin número
            uint32_t estado = ent.estado;
            if (herencia) {
                Heredado h = plano->tabla[ent.estado];
                heredado_fijar(o, &h);
                if (!estado_guardar(&plano->tabla, &plano->n_tabla, &cap_tabla, bytes, &h, &estado))
                    herencia = 0;
            }
            uint32_t padre = o == d->raiz ? d->raiz_num : 0;
            if (!indice_apilar_hijos(&pila, &n_pila, &cap_pila, bytes, kids, padre, estado))
                goto fin;
            continue;
        }
        if ((size_t)ent.num >= d->xref_n) continue;
        const XrefEntrada *xe = &d->xref[ent.num];
        if (xe->tipo != 1 && xe->tipo != 2) continue;
        if (visitados[ent.num >> 3] & (1u << (ent.num & 7))) continue;
        visitados[ent.num >> 3] |= (uint8_t)(1u << (ent.num & 7));
        uint32_t idx = esqueleto_buscar(e, ent.num);
        if (idx != UINT32_MAX) {
            const NodoIndice *nd = &e->nodos[idx];
            uint32_t estado = ent.estado;
            if (herencia && nd->attrs) {
                // Solo se resuelven los nodos que fijan algún atributo.
                const PdfObj *o = pdf_resolver(d, resolver_numero(d, (int)ent.num));
                if (!o || pdf_tipo(o) != PDF_DIC) goto fin;
                Heredado h = plano->tabla[ent.estado];
                heredado_fijar(o, &h);
                if (!estado_guardar(&plano->tabla, &plano->n_tabla, &cap_tabla, bytes, &h, &estado))
                    herencia = 0;
            }
            if (nd->referencia) {
                if (!indice_empujar(&pila, &n_pila, &cap_pila, bytes, nd->referencia, ent.num,
                                    estado, NULL))
                    goto fin;
                continue;
            }
            for (uint32_t i = nd->n_hijos; i-- > 0;)
                if (!indice_empujar(&pila, &n_pila, &cap_pila, bytes, e->hijos[nd->hijos + i],
                                    ent.num, estado, NULL))
                    goto fin;
            continue;
        }
        if (xe->tipo == 2) {
            // Hoja comprimida: ya se vio en su stream y no tenía /Kids.
            if (!clase_tiene(clase, ent.num, 1)) continue;  // no era diccionario
            if (!indice_anotar_pagina(plano, &cap_paginas, bytes, ent.num, ent.padre, ent.estado))
                goto fin;
            continue;
        }
        // Objeto directo: hay que resolverlo para saber si es interior.
        const PdfObj *o = pdf_resolver(d, resolver_numero(d, (int)ent.num));
        if (!o || pdf_tipo(o) != PDF_DIC) continue;
        const PdfObj *kids = pdf_dict_get(o, "Kids");
        uint32_t estado = ent.estado;
        if (herencia) {
            Heredado h = plano->tabla[ent.estado];
            heredado_fijar(o, &h);
            if (!estado_guardar(&plano->tabla, &plano->n_tabla, &cap_tabla, bytes, &h, &estado))
                herencia = 0;
        }
        if (kids && pdf_tipo(kids) == PDF_ARRAY) {
            if (!indice_apilar_hijos(&pila, &n_pila, &cap_pila, bytes, kids, ent.num, estado))
                goto fin;
        } else if (!indice_anotar_pagina(plano, &cap_paginas, bytes, ent.num, ent.padre,
                                         ent.estado)) {
            goto fin;
        }
    }
    ok = 1;
fin:
    free(pila);
    conjunto_liberar(&directos);
    free(visitados);
    *bytes -= bytes_visitados;
    if (!ok) {
        free(plano->paginas);
        free(plano->padres);
        free(plano->estados);
        free(plano->tabla);
        memset(plano, 0, sizeof *plano);
        return 0;
    }
    if (!herencia) {
        // Sin tabla de herencia queda el índice de páginas, que sigue valiendo.
        free(plano->padres);
        free(plano->estados);
        free(plano->tabla);
        plano->padres = NULL;
        plano->estados = NULL;
        plano->tabla = NULL;
        plano->n_tabla = 0;
    }
    return 1;
}

// ------------------------------------------------------------------ índice en paralelo

// Un object stream de la lista del índice, preparado antes de lanzar los hilos.
// `raw` apunta al mmap del fichero (solo lectura) y `respaldo` solo lo escribe
// el trabajador dueño de ese rango: no hay datos compartidos mutables.
typedef struct {
    uint32_t numstm;
    uint32_t n_n;  // /N
    size_t first;  // /First
    const uint8_t *raw;
    size_t raw_n;
    uint8_t rapido;
    uint8_t respaldo;
} PlanStm;

// Resultados privados de un trabajador: solo se leen tras pthread_join.
typedef struct {
    uint32_t num;
    uint8_t es_dict;
} ClaseSalida;

typedef struct {
    uint32_t num;
    uint32_t referencia;
    uint32_t off_hijos;  // inicio en el pool `hijos`
    uint32_t n_hijos;
    uint8_t tiene_kids;
    uint8_t raro;
    uint8_t attrs;
} NodoSalida;

typedef struct {
    PlanStm *plan;
    const PdfDoc *d;             // solo lectura durante el trabajo: xref y xref_n
    _Atomic uint32_t *siguiente;  // cola compartida: lotes de 8 object streams
    _Atomic uint8_t *clase_at;    // clase compartida, un byte por objeto (o NULL)
    uint32_t n_lista;
    ClaseSalida *clase;
    size_t n_clase, cap_clase;
    NodoSalida *nodos;
    size_t n_nodos, cap_nodos;
    uint32_t *hijos;
    size_t n_hijos, cap_hijos;
    uint64_t decodificados;
    int error;
} SalidaTrabajador;

static int trabajador_clase(SalidaTrabajador *t, uint32_t num, int es_dict) {
    if (t->n_clase == t->cap_clase) {
        if (t->cap_clase >= (size_t)PDF_INDICE_NODOS_MAX) return 0;
        size_t cap = t->cap_clase ? t->cap_clase * 2 : 1024;
        if (cap > (size_t)PDF_INDICE_NODOS_MAX) cap = PDF_INDICE_NODOS_MAX;
        if (cap > SIZE_MAX / sizeof *t->clase) return 0;
        ClaseSalida *p = a_realloc(t->clase, cap * sizeof *p);
        if (!p) return 0;
        t->clase = p;
        t->cap_clase = cap;
    }
    t->clase[t->n_clase].num = num;
    t->clase[t->n_clase].es_dict = (uint8_t)(es_dict != 0);
    t->n_clase++;
    return 1;
}

// Anota un nodo del esqueleto. Los hijos se copian ya al pool privado porque
// `nc->hijos` es el búfer reutilizable del trabajador y cambiará en el
// siguiente objeto.
static int trabajador_nodo(SalidaTrabajador *t, uint32_t num, const NodoCrudo *nc, int tiene_kids) {
    if (t->n_nodos == t->cap_nodos) {
        if (t->cap_nodos >= (size_t)PDF_INDICE_NODOS_MAX) return 0;
        size_t cap = t->cap_nodos ? t->cap_nodos * 2 : 1024;
        if (cap > (size_t)PDF_INDICE_NODOS_MAX) cap = PDF_INDICE_NODOS_MAX;
        if (cap > SIZE_MAX / sizeof *t->nodos) return 0;
        NodoSalida *p = a_realloc(t->nodos, cap * sizeof *p);
        if (!p) return 0;
        t->nodos = p;
        t->cap_nodos = cap;
    }
    uint32_t off = 0;
    if (tiene_kids && nc->n_hijos > 0) {
        if (t->n_hijos > (size_t)UINT32_MAX - nc->n_hijos) return 0;
        size_t necesita = t->n_hijos + nc->n_hijos;
        if (necesita > (size_t)PDF_INDICE_NODOS_MAX) return 0;
        if (necesita > t->cap_hijos) {
            size_t cap = t->cap_hijos ? t->cap_hijos : 1024;
            while (cap < necesita) {
                if (cap > (size_t)PDF_INDICE_NODOS_MAX / 2) {
                    cap = PDF_INDICE_NODOS_MAX;
                    break;
                }
                cap *= 2;
            }
            if (cap < necesita || cap > SIZE_MAX / sizeof *t->hijos) return 0;
            uint32_t *p = a_realloc(t->hijos, cap * sizeof *p);
            if (!p) return 0;
            t->hijos = p;
            t->cap_hijos = cap;
        }
        off = (uint32_t)t->n_hijos;
        memcpy(t->hijos + t->n_hijos, nc->hijos, (size_t)nc->n_hijos * sizeof *t->hijos);
        t->n_hijos = necesita;
    }
    NodoSalida *nd = &t->nodos[t->n_nodos++];
    nd->num = num;
    nd->referencia = nc->referencia;
    nd->off_hijos = off;
    nd->n_hijos = tiene_kids ? nc->n_hijos : 0;
    nd->tiene_kids = (uint8_t)(tiene_kids != 0);
    nd->raro = (uint8_t)(nc->raro != 0);
    nd->attrs = (uint8_t)nc->attrs;
    return 1;
}

static void trabajador_liberar(SalidaTrabajador *t) {
    free(t->clase);
    free(t->nodos);
    free(t->hijos);
    memset(t, 0, sizeof *t);
}

// Lee un entero decimal sin signo del encabezado de un /ObjStm saltando
// blancos ASCII. Devuelve 0 ante comentarios, signos o cualquier byte raro
// para que el llamador caiga a leer_token() sin perder la posición.
static int leer_entero_rapido(const uint8_t *p, size_t n, size_t *pos, uint64_t *out) {
    size_t i = *pos;
    while (i < n && es_blanco(p[i])) i++;
    if (i >= n || p[i] < '0' || p[i] > '9') return 0;
    uint64_t v = 0;
    while (i < n && p[i] >= '0' && p[i] <= '9') {
        uint64_t d = (uint64_t)(p[i] - '0');
        if (v > (UINT64_MAX - d) / 10u) return 0;
        v = v * 10u + d;
        i++;
    }
    if (i < n && !es_blanco(p[i]) && !es_delimitador(p[i])) return 0;
    *pos = i;
    *out = v;
    return 1;
}

// Infla y analiza sus object streams. No toca PdfDoc (solo lee xref), ni la
// arena, ni la caché LRU: cada trabajador tiene su búfer de inflado y sus
// resultados, que el hilo principal fusiona al terminar.
static void *trabajador_indice(void *arg) {
    SalidaTrabajador *t = arg;
    uint8_t *dst = NULL;
    size_t cap = 0;
    // Con listas largas, pre-reserva lo que suele hacer falta: menos realloc y
    // menos desbalanceo entre hilos. Si falla, queda en NULL y crece como antes.
    if (t->n_lista >= 64) {
        if (!t->clase_at) {
            t->clase = a_malloc(4096 * sizeof *t->clase);
            if (t->clase) t->cap_clase = 4096;
        }
        t->nodos = a_malloc(1024 * sizeof *t->nodos);
        if (t->nodos) t->cap_nodos = 1024;
    }
    // Pre-reserva del búfer reutilizable de hijos: evita los realloc 1,2,4,8...
    // Si falla, se empieza en NULL y crudo_agregar_hijo crece como antes.
    uint32_t cap_hijos = 64;
    uint32_t *buf_hijos = a_malloc((size_t)cap_hijos * sizeof *buf_hijos);
    if (!buf_hijos) cap_hijos = 0;
    // Tope de memoria del búfer de inflado de un trabajador: 16 MiB (o el de
    // las pruebas, si es menor). Lo que no quepa lo hace el camino secuencial,
    // que no multiplica la memoria por el número de hilos.
    const size_t MAX_TRAB_DST = (size_t)16 << 20;
    const size_t tope_dst =
        MAX_TRAB_DST < PDF_DESCOMPRIMIDO_MAX ? MAX_TRAB_DST : PDF_DESCOMPRIMIDO_MAX;
    // Work-stealing: cada hilo reclama el siguiente lote de 8 object streams.
    // Cada índice tiene un único dueño, así que plan[i].respaldo y los
    // resultados privados del trabajador no se comparten.
    uint32_t i = 0, lote_fin = 0;
    for (;; i++) {
        if (i >= lote_fin) {
            i = atomic_fetch_add_explicit(t->siguiente, 8u, memory_order_relaxed);
            if (i >= t->n_lista) break;
            lote_fin = i + 8u;
            if (lote_fin > t->n_lista) lote_fin = t->n_lista;
        }
        PlanStm *ps = &t->plan[i];
        if (!ps->rapido) continue;
        size_t semilla = ps->raw_n > (SIZE_MAX - 4096) / 4 ? PDF_DESCOMPRIMIDO_MAX
                                                           : ps->raw_n * 4 + 4096;
        if (semilla < 65536) semilla = 65536;
        if (semilla > PDF_DESCOMPRIMIDO_MAX) semilla = PDF_DESCOMPRIMIDO_MAX;
        if (semilla > tope_dst) {
            ps->respaldo = 1;
            continue;
        }
        if (cap < semilla) {
            uint8_t *p = a_realloc(dst, semilla);
            if (!p) {
                t->error = 1;
                break;
            }
            dst = p;
            cap = semilla;
        }
        int cabecera_ok = 0;
        if (ps->raw_n >= 2) {
            unsigned cmf = ps->raw[0], flg = ps->raw[1];
            cabecera_ok = (cmf & 0x0Fu) == 8 && ((cmf << 8) | flg) % 31 == 0 && !(flg & 0x20);
        }
        ptrdiff_t r = -1;
        for (;;) {
            r = inflar(ps->raw, ps->raw_n, dst, cap, 0);
            if (r >= 0 || !cabecera_ok || cap >= tope_dst) break;
            size_t nueva = cap > tope_dst / 2 ? tope_dst : cap * 2;
            uint8_t *p = a_realloc(dst, nueva);
            if (!p) break;
            dst = p;
            cap = nueva;
        }
        if (r < 0) {  // que lo reintente el camino normal, con su caché
            ps->respaldo = 1;
            continue;
        }
        size_t n = (size_t)r;
        if (ps->first > n) {
            t->error = 1;
            break;
        }
        // Igual que indice_escanear, pero con doc a NULL: leer_token y
        // analizar_nodo_crudo no tocan el documento.
        Lector l = {NULL, dst, n, 0};
        int ok = 1;
        for (uint32_t k = 0; k < ps->n_n; k++) {
            uint64_t num_v = 0, off_v = 0;
            size_t pos_ini = l.pos;
            if (!leer_entero_rapido(dst, n, &l.pos, &num_v) ||
                !leer_entero_rapido(dst, n, &l.pos, &off_v)) {
                // El camino rápido no entiende este encabezado (signos,
                // comentarios...): se retrocede y decide el tokenizador.
                l.pos = pos_ini;
                Token t1, t2;
                if (leer_token(&l, &t1) != 1 || t1.tipo != TK_NUM || !t1.entero) {
                    ok = 0;
                    break;
                }
                if (leer_token(&l, &t2) != 1 || t2.tipo != TK_NUM || !t2.entero) {
                    ok = 0;
                    break;
                }
                num_v = (uint64_t)t1.ent;
                off_v = (uint64_t)t2.ent;
            }
            if (num_v == 0 || num_v >= (uint64_t)t->d->xref_n) {
                ok = 0;
                break;
            }
            if (off_v > (uint64_t)n - (uint64_t)ps->first) {
                ok = 0;
                break;
            }
            uint32_t num = (uint32_t)num_v;
            if (t->d->xref[num].tipo != 2 || t->d->xref[num].objstm != ps->numstm) {
                ok = 0;
                break;
            }
            Lector lv = {NULL, dst, n, ps->first + (size_t)off_v};
            NodoCrudo nc;
            int parsed = analizar_nodo_crudo(&lv, &nc, &buf_hijos, &cap_hijos);
            // Aunque falle, nc.hijos puede haber cambiado (a_realloc en
            // crudo_agregar_hijo): el búfer reutilizable es siempre el último.
            buf_hijos = nc.hijos;
            cap_hijos = nc.cap_hijos;
            if (!parsed) {
                ok = 0;
                break;
            }
            if (t->clase_at) {
                uint8_t bits = (uint8_t)(1u | (nc.es_dict ? 2u : 0u));
                (void)atomic_fetch_or_explicit(&t->clase_at[num], bits, memory_order_relaxed);
            } else if (!trabajador_clase(t, num, nc.es_dict)) {
                ok = 0;
                break;
            }
            if (nc.es_dict && nc.tiene_kids) {
                if (!trabajador_nodo(t, num, &nc, 1)) {
                    ok = 0;
                    break;
                }
            } else if (nc.es_ref && nc.referencia) {
                if (!trabajador_nodo(t, num, &nc, 0)) {
                    ok = 0;
                    break;
                }
            }
        }
        if (!ok) {
            t->error = 1;
            break;
        }
        t->decodificados++;
    }
    free(dst);
    free(buf_hijos);
    return NULL;
}

// Vuelca en el esqueleto lo que produjeron los trabajadores, en su orden (el
// mismo que el recorrido secuencial de la lista).
static int indice_fusionar(PdfDoc *d, Esqueleto *e, uint8_t *clase, SalidaTrabajador *trab,
                           int n_trab) {
    for (int k = 0; k < n_trab; k++)
        if (trab[k].error) return 0;
    for (int k = 0; k < n_trab; k++) {
        SalidaTrabajador *t = &trab[k];
        for (size_t j = 0; j < t->n_clase; j++)
            clase_marcar(clase, t->clase[j].num, t->clase[j].es_dict);
        for (size_t j = 0; j < t->n_nodos; j++) {
            const NodoSalida *nd = &t->nodos[j];
            if (nd->tiene_kids) {
                if (nd->raro) return 0;
                NodoCrudo nc = {0};
                nc.hijos = nd->n_hijos ? t->hijos + nd->off_hijos : NULL;
                nc.n_hijos = nd->n_hijos;
                nc.cap_hijos = nd->n_hijos;
                nc.attrs = nd->attrs;
                if (!esqueleto_agregar(e, nd->num, &nc)) return 0;
            } else if (nd->referencia) {
                if (!esqueleto_agregar_ref(e, nd->num, nd->referencia)) return 0;
            }
        }
        d->objstm_decodificados += t->decodificados;
    }
    return 1;
}

// Prepara el plan de cada stream en el hilo principal. Un stream es "rápido" si
// se puede inflar directamente de los bytes del mmap sin resolver nada más: es
// un /ObjStm con /N y /First directos y un único filtro Flate sin predictor.
static int indice_planificar(PdfDoc *d, const uint32_t *lista, uint32_t n_lista,
                             PlanStm **plan_out, uint32_t *n_rapidos) {
    *plan_out = NULL;
    *n_rapidos = 0;
    PlanStm *plan = a_calloc(n_lista, sizeof *plan);
    if (!plan) return 0;
    uint32_t rapidos = 0;
    for (uint32_t i = 0; i < n_lista; i++) {
        uint32_t numstm = lista[i];
        plan[i].numstm = numstm;
        const PdfObj *stm = resolver_numero(d, (int)numstm);
        if (!stm || stm->tipo != PDF_STREAM) continue;
        const PdfObj *dic = stm->u.flujo.dic;
        const PdfObj *tipo = dict_buscar_texto(dic, "Type");
        if (tipo && (tipo->tipo != PDF_NOMBRE || tipo->u.nombre.n != 6 ||
                     memcmp(tipo->u.nombre.p, "ObjStm", 6) != 0))
            continue;
        long long n_n = numero_directo(dic, "N");
        long long first = numero_directo(dic, "First");
        if (n_n <= 0 || first < 0) continue;
        if ((uint64_t)n_n > (uint64_t)PDF_OBJETOS_MAX) continue;
        size_t primero = (size_t)first;
        if ((long long)primero != first) continue;  // /First no cabe en size_t
        // Un único filtro FlateDecode (o su abreviatura /Fl), como decodificar_flujo.
        const PdfObj *fs = pdf_dict_get(dic, "Filter");
        const PdfObj *filtro = NULL;
        if (fs && pdf_tipo(fs) == PDF_NOMBRE) {
            filtro = fs;
        } else if (fs && pdf_tipo(fs) == PDF_ARRAY && pdf_array_len(fs) == 1) {
            filtro = pdf_array_get(fs, 0);
        }
        if (!filtro || !nombre_es(nombre_de_obj(filtro), "FlateDecode", "Fl")) continue;
        // Sin predictor (o con el 1, que no transforma nada).
        const PdfObj *parms = parms_de(dic, 0);
        if (parms && pdf_num(pdf_dict_get(parms, "Predictor"), 1) != 1) continue;
        // Mismo mecanismo de lectura cruda que decodificar_flujo.
        if (stm->u.flujo.inicio > d->tam || stm->u.flujo.largo > d->tam - stm->u.flujo.inicio)
            continue;
        if (stm->u.flujo.largo == 0) continue;
        plan[i].n_n = (uint32_t)n_n;
        plan[i].first = primero;
        plan[i].raw = d->datos + stm->u.flujo.inicio;
        plan[i].raw_n = stm->u.flujo.largo;
        plan[i].rapido = 1;
        rapidos++;
    }
    *plan_out = plan;
    *n_rapidos = rapidos;
    return 1;
}

// Si no se van a ejecutar trabajadores, ningún stream puede quedar marcado como
// rápido: indice_construir() se salta los rápidos porque ya están hechos.
static void plan_todo_serie(PlanStm *plan, uint32_t n_lista) {
    for (uint32_t i = 0; i < n_lista; i++) plan[i].rapido = 0;
}

// Núcleos disponibles, igual que hilos_nucleos_sistema() pero local: test_pdf
// enlaza este módulo sin hilos.c.
static int pdf_nucleos_sistema(void) {
#if defined(__APPLE__)
    int n = 0;
    size_t tam = sizeof n;
    if (sysctlbyname("hw.ncpu", &n, &tam, NULL, 0) == 0) return n > 0 ? n : 1;
#else
    long n = sysconf(_SC_NPROCESSORS_ONLN);
    if (n > 0 && n <= INT_MAX) return (int)n;
#endif
    return 1;
}

// Reparte la lista entre trabajadores si hay bastantes streams rápidos. Si no
// se puede crear algún hilo, se descarta lo hecho y se sigue en serie (deja
// plan[].rapido a 0). Devuelve 0 solo si el índice debe abandonarse.
static int indice_paralelo(PdfDoc *d, Esqueleto *e, uint8_t *clase, PlanStm *plan,
                           uint32_t n_lista, uint32_t n_rapidos) {
    if (n_rapidos < 16) {
        plan_todo_serie(plan, n_lista);
        return 1;
    }
    long nucleos = pdf_nucleos_sistema();
    int n_hilos = nucleos > 0 ? (nucleos > 16 ? 16 : (int)nucleos) : 1;
    if (n_hilos <= 1) {
        plan_todo_serie(plan, n_lista);
        return 1;
    }
    SalidaTrabajador *trab = a_calloc((size_t)n_hilos, sizeof *trab);
    pthread_t *hilos = a_malloc((size_t)n_hilos * sizeof *hilos);
    if (!trab || !hilos) {
        free(trab);
        free(hilos);
        plan_todo_serie(plan, n_lista);
        return 1;  // sin memoria para repartir: se sigue en serie
    }
    // Tabla de clase compartida y sin cerrojos: un byte por objeto, así que
    // cada trabajador marca su objeto con fetch_or sin pisar a los demás. Si
    // no cabe en el tope del índice (o no hay memoria), cada trabajador se
    // queda con su tabla privada como antes. calloc deja los bytes a cero,
    // que es el valor válido de partida de un _Atomic uint8_t.
    _Atomic uint8_t *clase_at = NULL;
    if ((size_t)d->xref_n > 0 && (size_t)d->xref_n <= PDF_INDICE_BYTES_MAX)
        clase_at = a_calloc((size_t)d->xref_n, sizeof *clase_at);
    _Atomic uint32_t siguiente = 0;
    int creados = 0;
    for (int k = 0; k < n_hilos; k++) {
        trab[k].plan = plan;
        trab[k].d = d;
        trab[k].siguiente = &siguiente;
        trab[k].n_lista = n_lista;
        trab[k].clase_at = clase_at;
        if (pthread_create(&hilos[k], NULL, trabajador_indice, &trab[k]) != 0) break;
        creados++;
    }
    for (int k = 0; k < creados; k++) (void)pthread_join(hilos[k], NULL);
    int ok = 1;
    if (creados < n_hilos) {
        // A medias no compensa: se tira lo hecho y se procesa todo en serie.
        plan_todo_serie(plan, n_lista);
    } else {
        // El join da la relación pasa-antes: volcar la tabla compartida en la
        // empaquetada antes de fusionar (indice_fusionar salta las tablas
        // privadas vacías).
        if (clase_at) {
            for (size_t i = 1; i < d->xref_n; i++) {
                uint8_t v = atomic_load_explicit(&clase_at[i], memory_order_relaxed);
                if (v) clase_marcar(clase, i, (v & 2u) != 0);
            }
        }
        ok = indice_fusionar(d, e, clase, trab, n_hilos);
    }
    for (int k = 0; k < creados; k++) trabajador_liberar(&trab[k]);
    free(clase_at);
    free(trab);
    free(hilos);
    return ok;
}

// Construye el índice plano si aún no se ha intentado. Devuelve 1 si quedó
// construido. Puede decodificar todos los object streams del documento: solo
// se llama cuando localizar una página ya decodificó unos cuantos.
static int indice_construir(PdfDoc *d) {
    if (!d) return 0;
    if (d->indice_estado == 1) return 1;
    if (d->indice_estado != 0) return 0;
    d->indice_estado = 3;  // construyendo
    uint64_t bytes = 0;
    uint32_t *lista = NULL;
    uint32_t n_lista = 0;
    PlanStm *plan = NULL;
    uint32_t n_rapidos = 0;
    Esqueleto e = {0};
    IndicePlano plano = {0};
    uint8_t *clase = NULL;
    int ok = 0;

    size_t bytes_clase = ((size_t)d->xref_n * 2 + 7) / 8;
    if (bytes_clase == 0) bytes_clase = 1;
    if (bytes_clase > PDF_INDICE_BYTES_MAX) goto fin;
    clase = a_calloc(bytes_clase, 1);
    if (!clase) goto fin;
    bytes += bytes_clase;

    e.nodo_de_n = (uint32_t)d->xref_n;
    uint64_t bytes_nodo_de = (uint64_t)d->xref_n * sizeof(uint32_t);
    if (bytes_nodo_de > PDF_INDICE_BYTES_MAX - bytes) goto fin;
    e.nodo_de = a_calloc((size_t)d->xref_n, sizeof(uint32_t));
    if (!e.nodo_de) goto fin;
    e.bytes = bytes_nodo_de;
    bytes += bytes_nodo_de;

    if (!indice_object_streams(d, &lista, &n_lista, &bytes)) goto fin;
    if ((uint64_t)n_lista <= (uint64_t)PDF_INDICE_BYTES_MAX / sizeof(PlanStm) &&
        indice_planificar(d, lista, n_lista, &plan, &n_rapidos)) {
        if (!indice_paralelo(d, &e, clase, plan, n_lista, n_rapidos)) goto fin;
        for (uint32_t i = 0; i < n_lista; i++)
            if ((!plan[i].rapido || plan[i].respaldo) &&
                !indice_escanear(d, &e, plan[i].numstm, clase))
                goto fin;
        free(plan);
        plan = NULL;
    } else {
        for (uint32_t i = 0; i < n_lista; i++)
            if (!indice_escanear(d, &e, lista[i], clase)) goto fin;
    }
    // Todo objeto que la xref da por comprimido debe haber salido en su stream.
    for (size_t i = 1; i < d->xref_n; i++) {
        if (d->xref[i].tipo != 2) continue;
        if (!clase_tiene(clase, i, 0)) goto fin;
    }
    if (!indice_recorrer(d, &e, clase, &plano, &bytes)) goto fin;
    // /Count de la raíz como contraste, no como verdad: si no cuadra, no se usa.
    {
        const PdfObj *cuenta = pdf_dict_get(d->raiz, "Count");
        if (cuenta && pdf_tipo(cuenta) == PDF_NUM) {
            double v = pdf_num(cuenta, -1);
            if (!(v >= 0 && v == (double)plano.n_paginas)) goto fin;
        }
    }
    ok = 1;
fin:
    free(plan);
    free(clase);
    free(lista);
    esqueleto_liberar(&e);
    if (ok) {
        d->indice_paginas = plano.paginas;
        d->indice_n = plano.n_paginas;
        d->indice_pagina_padre = plano.padres;
        d->indice_pagina_estado = plano.estados;
        d->indice_estados = plano.tabla;
        d->indice_n_estados = plano.n_tabla;
        d->indice_estado = 1;
    } else {
        free(plano.paginas);
        free(plano.padres);
        free(plano.estados);
        free(plano.tabla);
        d->indice_estado = 2;
    }
    return ok;
}

// Suelta el índice plano y la herencia que guardaba.
static void indice_liberar(PdfDoc *d) {
    free(d->indice_paginas);
    d->indice_paginas = NULL;
    d->indice_n = 0;
    free(d->indice_pagina_padre);
    d->indice_pagina_padre = NULL;
    free(d->indice_pagina_estado);
    d->indice_pagina_estado = NULL;
    free(d->indice_estados);
    d->indice_estados = NULL;
    d->indice_n_estados = 0;
}

// Página `n` por el índice plano. Si lo indexado no cuadra al resolverlo, se
// descarta el índice (estado 2) y devuelve NULL: decide el recorrido normal.
static const PdfObj *indice_buscar(PdfDoc *d, int n) {
    if (d->indice_estado != 1 || n < 1 || n > d->indice_n) return NULL;
    const PdfObj *o = resolver_numero(d, (int)d->indice_paginas[n - 1]);
    const PdfObj *kids = o && pdf_tipo(o) == PDF_DIC ? pdf_dict_get(o, "Kids") : NULL;
    if (!o || pdf_tipo(o) != PDF_DIC || (kids && pdf_tipo(kids) == PDF_ARRAY)) {
        indice_liberar(d);
        d->indice_estado = 2;
        return NULL;
    }
    return o;
}

// Tira la caché del último descenso.
static void descenso_limpiar(PdfDoc *d) {
    free(d->descenso_pila);
    d->descenso_pila = NULL;
    d->descenso_n = d->descenso_cap = 0;
    conjunto_liberar(&d->descenso_vistos);
    d->descenso_valido = 0;
    d->descenso_pagina = 0;
}

// Recorre el árbol en orden de documento con pila propia. Devuelve la página
// `objetivo` (si es > 0) y deja en `total` las hojas contadas.
//
// Pedir páginas crecientes no vuelve a empezar: al encontrar una página se
// guardan la pila pendiente, el conjunto de nodos vistos y el número de página,
// y la petición siguiente continúa desde ahí. Si localizar la página decodifica
// demasiados object streams, se construye el índice plano y se responde con él.
static const PdfObj *recorrer_paginas(PdfDoc *d, int objetivo, int *total) {
    if (total) *total = 0;
    if (!d || !d->raiz) return NULL;

    // Vía rápida: índice plano ya construido.
    if (d->indice_estado == 1) {
        if (objetivo == 0) {
            if (total) *total = d->indice_n;
            return NULL;
        }
        const PdfObj *p = indice_buscar(d, objetivo);
        if (p || d->indice_estado == 1) {
            if (total) *total = d->indice_n;
            return p;
        }
        // El índice se descartó al resolver la página: se sigue recorriendo.
    }
    if (objetivo == 0 && d->paginas_total >= 0) {
        if (total) *total = d->paginas_total;
        return NULL;
    }
    if (objetivo > 0 && d->paginas_total >= 0 && objetivo > d->paginas_total) {
        if (total) *total = d->paginas_total;
        return NULL;
    }

    Recorrido r = {0};
    const PdfObj *encontrada = NULL;
    int cuenta = 0;
    int reanudado = 0;
    if (d->descenso_valido && (objetivo == 0 || objetivo > d->descenso_pagina)) {
        r.pila = d->descenso_pila;
        r.n = d->descenso_n;
        r.cap = d->descenso_cap;
        r.vistos = d->descenso_vistos;
        cuenta = d->descenso_pagina;
        d->descenso_pila = NULL;
        d->descenso_n = d->descenso_cap = 0;
        memset(&d->descenso_vistos, 0, sizeof d->descenso_vistos);
        d->descenso_valido = 0;
        d->descenso_pagina = 0;
        reanudado = 1;
    }
    if (!reanudado) {
        descenso_limpiar(d);
        if (!recorrido_empujar(&r, d->raiz)) return NULL;
    }
    // Solo cuentan los object streams que decodifica esta localización: si el
    // árbol ya estaba resuelto (por ejemplo, por arbol.h), no se paga el índice.
    const uint64_t decod_inicio = d->objstm_decodificados;

    int roto = 0;
    while (r.n > 0) {
        const PdfObj *nodo = r.pila[--r.n];
        if (!nodo || pdf_tipo(nodo) != PDF_DIC) continue;  // hueco roto o null
        int nuevo = conjunto_insertar(&r.vistos, nodo);
        if (nuevo < 0) {
            roto = 1;
            break;
        }
        if (nuevo == 0) continue;  // ciclo o subárbol repetido
        const PdfObj *kids = pdf_dict_get(nodo, "Kids");
        if (kids && pdf_tipo(kids) == PDF_ARRAY) {
            int k = pdf_array_len(kids);
            int bien = 1;
            for (int i = k - 1; i >= 0; i--) {
                if (!recorrido_empujar(&r, pdf_array_get(kids, i))) {
                    bien = 0;
                    break;
                }
            }
            if (!bien) {
                roto = 1;
                break;
            }
        } else {
            cuenta++;
            if (objetivo > 0 && cuenta == objetivo) {
                encontrada = nodo;
                break;
            }
            if (cuenta == INT_MAX) {
                roto = 1;
                break;
            }
        }
        // Demasiados object streams decodificados (o cadena muy profunda):
        // se indexa de una vez en lugar de materializar miles de nodos.
        if (d->indice_estado == 0 &&
            (d->objstm_decodificados - decod_inicio > (uint64_t)PDF_INDICE_UMBRAL ||
             cuenta > 64)) {
            if (indice_construir(d)) {
                const PdfObj *p = objetivo > 0 ? indice_buscar(d, objetivo) : NULL;
                if (d->indice_estado == 1) {
                    recorrido_liberar(&r);
                    if (total) *total = d->indice_n;
                    return p;
                }
                // El índice se descartó al consultarlo: sigue el recorrido.
            }
        }
    }
    int completo = !roto && !encontrada && r.n == 0;

    if (encontrada) {
        if (r.n > 0 && r.n <= PDF_DESCENSO_ENTRADAS_MAX &&
            r.vistos.capacidad <= PDF_DESCENSO_ENTRADAS_MAX) {
            d->descenso_pila = r.pila;
            d->descenso_n = r.n;
            d->descenso_cap = r.cap;
            d->descenso_vistos = r.vistos;
            d->descenso_pagina = cuenta;
            d->descenso_valido = 1;
            r.pila = NULL;
            r.n = r.cap = 0;
            r.vistos = (Conjunto){0};
        } else if (r.n == 0) {
            d->paginas_total = cuenta;
        }
        recorrido_liberar(&r);
    } else {
        if (completo) d->paginas_total = cuenta;
        recorrido_liberar(&r);
    }
    if (total) *total = cuenta;
    return encontrada;
}

int pdf_paginas(const PdfDoc *d) {
    int total = 0;
    recorrer_paginas((PdfDoc *)d, 0, &total);
    return total;
}

// ------------------------------------------------------------------ herencia de página

// Recorre /Parent hacia arriba y se queda con la primera aparición de cada
// atributo heredable: la más cercana manda.
static void heredar(const PdfObj *pagina, Heredado *h) {
    memset(h, 0, sizeof *h);
    const PdfObj *nodo = pagina;
    for (size_t paso = 0; nodo && paso < PDF_ANCESTROS_MAX; paso++) {
        heredado_aplicar(nodo, h);
        nodo = dict_get_util(nodo, "Parent");
        // Lo que no ha aparecido hasta aquí no puede aparecer más arriba: la
        // primera aparición manda.
        if (h->media && h->crop && h->recursos && h->hay_rotacion && h->hay_userunit) break;
    }
    if (!h->hay_userunit) h->userunit = 1;
}

// Herencia de la página `n` por el índice plano: si el /Parent real de la
// página es el que se usó al calcular su estado, se toma el estado guardado en
// vez de subir la cadena. Devuelve 0 si hay que recorrerla.
//
// El estado se calculó bajando por /Kids, así que se comprueba el primer
// eslabón de /Parent. Un documento mal formado cuya cadena /Parent discrepe
// más arriba recibiría la herencia del árbol; con el recorrido normal,
// `heredar`, se sigue la cadena de verdad.
static int heredar_por_indice(PdfDoc *d, int n, const PdfObj *pagina, Heredado *h) {
    if (d->indice_estado != 1 || !d->indice_pagina_estado || n < 1 || n > d->indice_n)
        return 0;
    uint32_t estado = d->indice_pagina_estado[n - 1];
    if (estado >= d->indice_n_estados) return 0;
    uint32_t padre = d->indice_pagina_padre[n - 1];
    if (padre == 0) return 0;
    // /Parent crudo (sin resolver): basta comparar el número de objeto.
    const PdfObj *p = dict_buscar_texto(pagina, "Parent");
    if (!p || p->tipo != PDF_REF || (uint32_t)p->u.ref.num != padre) return 0;
    memset(h, 0, sizeof *h);
    heredado_aplicar(pagina, h);
    heredado_unir(h, &d->indice_estados[estado]);
    if (!h->hay_userunit) h->userunit = 1;
    return 1;
}

struct PdfPagina {
    PdfDoc *doc;
    const PdfObj *pagina;
    const PdfObj *recursos;
    Rect caja;  // /MediaBox normalizada, sin /UserUnit
    Rect crop;  // /CropBox efectiva recortada a `caja`, sin /UserUnit
    int rotacion;
    double userunit;
};

static int numeros_de_array(const PdfObj *o, double v[4]) {
    if (!o || pdf_tipo(o) != PDF_ARRAY || pdf_array_len(o) < 4) return 0;
    for (int i = 0; i < 4; i++) {
        const PdfObj *x = pdf_array_get(o, i);
        if (!x || pdf_tipo(x) != PDF_NUM) return 0;
        v[i] = pdf_num(x, NAN);
        if (isnan(v[i]) || !isfinite(v[i])) return 0;
    }
    return 1;
}

static Rect rect_de_array(const PdfObj *o, Rect por_defecto) {
    double v[4];
    if (!numeros_de_array(o, v)) return por_defecto;
    return (Rect){fmin(v[0], v[2]), fmin(v[1], v[3]), fmax(v[0], v[2]), fmax(v[1], v[3])};
}

PdfPagina *pdf_pagina(PdfDoc *d, int n) {
    if (!d || n < 1) return NULL;
    const PdfObj *pagina = recorrer_paginas(d, n, NULL);
    if (!pagina) return NULL;
    PdfPagina *p = a_calloc(1, sizeof *p);
    if (!p) return NULL;
    p->doc = d;
    p->pagina = pagina;
    Heredado h;
    if (!heredar_por_indice(d, n, pagina, &h)) heredar(pagina, &h);
    p->recursos = h.recursos;
    p->caja = rect_de_array(h.media, (Rect){0, 0, 612, 792});
    Rect crop = rect_de_array(h.crop, p->caja);
    Rect dentro = rect_interseca(crop, p->caja);
    p->crop = rect_vacio_p(dentro) ? p->caja : dentro;
    p->rotacion = h.hay_rotacion ? h.rotacion : 0;
    p->userunit = h.userunit;
    return p;
}

void pdf_pagina_libre(PdfPagina *p) {
    free(p);
}

Rect pdf_pagina_caja(const PdfPagina *p) {
    if (!p) return (Rect){0, 0, 0, 0};
    double u = (p->userunit > 0 && isfinite(p->userunit)) ? p->userunit : 1;
    return (Rect){p->crop.x0 * u, p->crop.y0 * u, p->crop.x1 * u, p->crop.y1 * u};
}

int pdf_pagina_rotacion(const PdfPagina *p) {
    return p ? p->rotacion : 0;
}

double pdf_pagina_userunit(const PdfPagina *p) {
    return p ? p->userunit : 1;
}

const PdfObj *pdf_pagina_recursos(const PdfPagina *p) {
    return p ? p->recursos : NULL;
}

uint8_t *pdf_pagina_contenido(const PdfPagina *p, size_t *n) {
    if (n) *n = 0;
    if (!p) return NULL;
    Buffer b = {0};
    const PdfObj *c = pdf_dict_get(p->pagina, "Contents");
    if (c && pdf_tipo(c) == PDF_ARRAY) {
        int k = pdf_array_len(c);
        int primera = 1;
        for (int i = 0; i < k; i++) {
            const PdfObj *parte = pdf_array_get(c, i);
            if (!parte || pdf_tipo(parte) != PDF_STREAM) continue;
            size_t m = 0;
            uint8_t *datos = pdf_stream(parte, &m);
            if (!datos) continue;
            int bien = primera || buffer_agregar(&b, (const uint8_t *)"\n", 1);
            if (bien) bien = buffer_agregar(&b, datos, m);
            free(datos);
            primera = 0;
            if (!bien) {
                // Se llegó al tope: mejor contenido vacío que medio contenido.
                free(b.p);
                b.p = NULL;
                b.n = b.cap = 0;
                break;
            }
        }
    } else if (c && pdf_tipo(c) == PDF_STREAM) {
        size_t m = 0;
        uint8_t *datos = pdf_stream(c, &m);
        if (datos) {
            b.p = datos;
            b.n = m;
            b.cap = m;
        }
    }
    if (!b.p) {
        b.p = a_malloc(1);
        if (!b.p) return NULL;
    }
    if (n) *n = b.n;
    return b.p;
}

// ------------------------------------------------------------------ accesores

int pdf_tipo(const PdfObj *o) {
    return o ? o->tipo : PDF_NULL;
}

double pdf_num(const PdfObj *o, double por_defecto) {
    return o && o->tipo == PDF_NUM ? o->u.numero : por_defecto;
}

int pdf_bool(const PdfObj *o, int por_defecto) {
    return o && o->tipo == PDF_BOOL ? o->u.booleano : por_defecto;
}

const char *pdf_nombre(const PdfObj *o) {
    return o && o->tipo == PDF_NOMBRE ? o->u.nombre.p : NULL;
}

const uint8_t *pdf_cadena(const PdfObj *o, size_t *n) {
    if (n) *n = 0;
    if (!o || o->tipo != PDF_CADENA) return NULL;
    if (n) *n = o->u.cadena.n;
    return o->u.cadena.p;
}

int pdf_array_len(const PdfObj *o) {
    if (!o || o->tipo != PDF_ARRAY) return 0;
    return o->u.array.n > (size_t)INT_MAX ? INT_MAX : (int)o->u.array.n;
}

const PdfObj *pdf_array_get(const PdfObj *o, int i) {
    if (!o) return NULL;
    o = pdf_resolver(o->doc, o);
    if (!o || o->tipo != PDF_ARRAY || i < 0 || (size_t)i >= o->u.array.n) return NULL;
    return pdf_resolver(o->doc, o->u.array.v[i]);
}

const PdfObj *pdf_dict_get(const PdfObj *o, const char *clave) {
    if (!o || !clave) return NULL;
    o = pdf_resolver(o->doc, o);
    if (!o) return NULL;
    if (o->tipo == PDF_STREAM) o = o->u.flujo.dic;
    if (!o || o->tipo != PDF_DIC) return NULL;
    const PdfObj *v = dict_buscar_texto(o, clave);
    return v ? pdf_resolver(o->doc, v) : NULL;
}

int pdf_dict_en(const PdfObj *o, int i, const char **clave, const PdfObj **valor) {
    if (clave) *clave = NULL;
    if (valor) *valor = NULL;
    if (!o || i < 0) return 0;
    o = pdf_resolver(o->doc, o);
    if (!o) return 0;
    if (o->tipo == PDF_STREAM) o = o->u.flujo.dic;
    if (!o || o->tipo != PDF_DIC || (size_t)i >= o->u.dic.n) return 0;
    if (clave) *clave = o->u.dic.v[i].clave;
    if (valor) *valor = o->u.dic.v[i].valor;
    return 1;
}

uint8_t *pdf_stream(const PdfObj *o, size_t *n) {
    if (n) *n = 0;
    if (!o) return NULL;
    o = pdf_resolver(o->doc, o);
    if (!o || o->tipo != PDF_STREAM) return NULL;
    return decodificar_flujo(o->doc, o, n);
}

const uint8_t *pdf_stream_crudo(const PdfObj *o, size_t *n) {
    if (n) *n = 0;
    if (!o) return NULL;
    o = pdf_resolver(o->doc, o);
    if (!o || o->tipo != PDF_STREAM || !o->doc) return NULL;
    if (o->u.flujo.inicio > o->doc->tam || o->u.flujo.largo > o->doc->tam - o->u.flujo.inicio)
        return NULL;
    if (n) *n = o->u.flujo.largo;
    return o->doc->datos + o->u.flujo.inicio;
}

// ------------------------------------------------------------------ documento

const PdfObj *pdf_catalogo(const PdfDoc *d) {
    return d ? d->catalogo : NULL;
}

const PdfObj *pdf_raiz_paginas(const PdfDoc *d) {
    return d ? d->raiz : NULL;
}

static void documento_liberar(PdfDoc *d) {
    if (d->datos) munmap((void *)d->datos, d->tam);
    if (d->fd >= 0) close(d->fd);
    free(d->xref);
    free(d->objetos);
    free(d->resolviendo);
    EntradaStm *e = d->lru_cabeza;
    while (e) {
        EntradaStm *siguiente = e->sig;
        free(e->datos);
        free(e);
        e = siguiente;
    }
    descenso_limpiar(d);
    indice_liberar(d);
    arena_liberar(&d->arena);
    d->datos = NULL;
    d->xref = NULL;
    d->objetos = NULL;
    d->resolviendo = NULL;
    d->lru_cabeza = d->lru_cola = NULL;
    d->catalogo = d->raiz = d->raiz_ref = NULL;
}

void pdf_cerrar(PdfDoc *d) {
    if (!d) return;
    documento_liberar(d);
    free(d);
}

static size_t buscar_cabecera(const PdfDoc *d) {
    size_t tope = d->tam < 1024 ? d->tam : 1024;
    const uint8_t *q = buscar_bytes(d->datos, tope, (const uint8_t *)"%PDF-", 5);
    return q ? (size_t)(q - d->datos) : 0;
}

AEstado pdf_abrir(const char *ruta, PdfDoc **doc) {
    if (doc) *doc = NULL;
    if (!ruta || !doc) return A_ERR_FORMATO;
    PdfDoc *d = a_calloc(1, sizeof *d);
    if (!d) return A_ERR_MEMORIA;
    d->paginas_total = -1;  // aún no se ha contado
    d->fd = open(ruta, O_RDONLY);
    if (d->fd < 0) {
        free(d);
        return A_ERR_IO;
    }
    struct stat st;
    if (fstat(d->fd, &st) != 0 || st.st_size <= 0 || (uintmax_t)st.st_size > (uintmax_t)SIZE_MAX) {
        close(d->fd);
        free(d);
        return A_ERR_IO;
    }
    d->tam = (size_t)st.st_size;
    void *mapa = mmap(NULL, d->tam, PROT_READ, MAP_PRIVATE, d->fd, 0);
    if (mapa == MAP_FAILED) {
        close(d->fd);
        free(d);
        return A_ERR_IO;
    }
    d->datos = mapa;
    d->cabecera_pdf = buscar_cabecera(d);

    size_t sx = buscar_startxref(d);
    if (sx != SIZE_MAX && sx < d->tam) leer_xref(d, sx);
    const PdfObj *catalogo = referencia_util(d, d->raiz_ref) ? pdf_resolver(d, d->raiz_ref) : NULL;
    if (!catalogo) {
        reparar(d);
        catalogo = referencia_util(d, d->raiz_ref) ? pdf_resolver(d, d->raiz_ref) : NULL;
    }
    if (!catalogo || pdf_tipo(catalogo) == PDF_NULL || d->cifrado) {
        documento_liberar(d);
        free(d);
        return A_ERR_FORMATO;
    }
    d->catalogo = (PdfObj *)catalogo;
    // No se materializa el árbol: solo el catálogo y su raíz /Pages. Se apunta
    // el número de la raíz si es indirecta (el índice plano la marca visitada).
    const PdfObj *pages_ref = dict_buscar_texto(catalogo, "Pages");
    if (pages_ref && pages_ref->tipo == PDF_REF && pages_ref->u.ref.num > 0)
        d->raiz_num = (uint32_t)pages_ref->u.ref.num;
    const PdfObj *pages = pdf_dict_get(catalogo, "Pages");
    d->raiz = pages && pdf_tipo(pages) != PDF_NULL ? (PdfObj *)pages : NULL;
    *doc = d;
    return A_OK;
}

#ifdef ANACLETO_PRUEBAS
// Introspección para las pruebas de pdf.c. No forma parte de pdf.h: solo
// existe en las compilaciones de prueba y las pruebas la declaran ellas mismas.

// Objetos materializados (entradas no nulas de la caché de la xref).
size_t pdf_pruebas_objetos(const PdfDoc *d) {
    size_t n = 0;
    if (!d) return 0;
    for (size_t i = 0; i < d->xref_n; i++)
        if (d->objetos[i]) n++;
    return n;
}

int pdf_pruebas_indice(const PdfDoc *d) {
    return d && d->indice_estado == 1;
}

// 1 si el índice guarda además la herencia efectiva por página.
int pdf_pruebas_herencia(const PdfDoc *d) {
    return d && d->indice_estados != NULL;
}

// Página del último descenso guardado, o -1 si no hay.
int pdf_pruebas_descenso(const PdfDoc *d) {
    return d && d->descenso_valido ? d->descenso_pagina : -1;
}

// Apaga el índice y la caché: obliga al recorrido normal desde la raíz.
void pdf_pruebas_sin_indice(PdfDoc *d) {
    if (!d) return;
    indice_liberar(d);
    d->indice_estado = 2;
    d->paginas_total = -1;
    descenso_limpiar(d);
}
#endif  // ANACLETO_PRUEBAS

