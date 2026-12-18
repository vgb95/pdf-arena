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

#define _POSIX_C_SOURCE 200809L

#include "pdf.h"

#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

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
#define PDF_OBJSTM_BYTES_MAX ((size_t)64 << 20)  // caché LRU de object streams
#define PDF_OBJSTM_ENTRADAS_MAX 8
#define PDF_SECCIONES_XREF_MAX 256
#define PDF_PASOS_RESOLVER_MAX 64
#define PDF_ANCESTROS_MAX ((size_t)4 << 20)
#define PDF_BUSQUEDA_ENDSTREAM ((size_t)64 << 20)
#define PDF_DECODIFICANDO_MAX 16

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
} EntradaStm;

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
    size_t lru_bytes;
    int lru_cuenta;

    // Object streams que se están decodificando: si /Length depende de un
    // objeto del mismo stream, la segunda decodificación se corta.
    uint32_t decodificando[PDF_DECODIFICANDO_MAX];
    int n_decodificando;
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

static int filtro_flate(const uint8_t *src, size_t n, Buffer *salida) {
    size_t cap;
    if (n > (SIZE_MAX - 1024) / 3) cap = PDF_DESCOMPRIMIDO_MAX;
    else cap = n * 3 + 1024;
    if (cap < 1024) cap = 1024;
    if (cap > PDF_DESCOMPRIMIDO_MAX) cap = PDF_DESCOMPRIMIDO_MAX;

    // Cabecera zlib válida (método 8, módulo 31 y sin diccionario): si no lo
    // es, no tiene sentido reintentar con búferes mayores.
    int cabecera_ok = 0;
    if (n >= 2) {
        unsigned cmf = src[0], flg = src[1];
        cabecera_ok = (cmf & 0x0Fu) == 8 && ((cmf << 8) | flg) % 31 == 0 && !(flg & 0x20);
    }
    for (int intento = 0; intento < 32; intento++) {
        uint8_t *dst = a_malloc(cap);
        if (!dst) return 0;
        ptrdiff_t r = inflar(src, n, dst, cap, 0);
        if (r >= 0) {
            salida->p = dst;
            salida->n = (size_t)r;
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
        for (size_t i = 0; i < fila; i++) {
            unsigned x = ent[i];
            unsigned a = i >= bpp ? dst[i - bpp] : 0;
            unsigned arriba = anterior ? anterior[i] : 0;
            unsigned c = (anterior && i >= bpp) ? anterior[i - bpp] : 0;
            switch (tipo) {
                case 0: break;
                case 1: x += a; break;
                case 2: x += arriba; break;
                case 3: x += (a + arriba) / 2; break;
                case 4: x += paeth(a, arriba, c); break;
                default:
                    free(salida);
                    return 0;
            }
            dst[i] = (uint8_t)x;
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
        d->lru_bytes -= victima->n;
        d->lru_cuenta--;
        free(victima->datos);
        free(victima);
    }
    return 1;
}

static uint8_t *lru_buscar(PdfDoc *d, uint32_t num, size_t *n) {
    for (EntradaStm *e = d->lru_cabeza; e; e = e->sig) {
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
    int ok = 1;
    if (ind && ind->tipo == PDF_ARRAY) {
        int pares = pdf_array_len(ind) / 2;
        for (int i = 0; i < pares && ok; i++) {
            const PdfObj *a = pdf_array_get(ind, 2 * i);
            const PdfObj *b = pdf_array_get(ind, 2 * i + 1);
            double inicio = pdf_num(a, -1), cuenta = pdf_num(b, -1);
            if (!(inicio >= 0 && inicio <= 9e18) || !(cuenta >= 0 && cuenta <= 9e18)) {
                ok = 0;
                break;
            }
            uint64_t base = (uint64_t)inicio;
            uint64_t total = (uint64_t)cuenta;
            for (uint64_t j = 0; j < total && k < filas; j++) {
                uint64_t num = base + j;
                if (num < base || num >= (uint64_t)PDF_OBJETOS_MAX) break;
                aplicar_entrada_xref(d, datos + k * fila, ancho, (size_t)num);
                k++;
            }
        }
    } else {
        long long tam = numero_directo(dic, "Size");
        if (tam < 0) {
            free(datos);
            return 0;
        }
        for (long long j = 0; j < tam && k < filas; j++) {
            if ((uint64_t)j >= (uint64_t)PDF_OBJETOS_MAX) break;
            aplicar_entrada_xref(d, datos + k * fila, ancho, (size_t)j);
            k++;
        }
    }
    free(datos);
    if (!ok) return 0;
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

// Conjunto de punteros con sondeo lineal: corta ciclos del árbol de páginas.
typedef struct {
    const PdfObj **claves;
    size_t capacidad;
    size_t ocupados;
} Conjunto;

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

// Recorre el árbol en orden de documento con pila propia. Devuelve la página
// `objetivo` (si es > 0) y deja en `total` las hojas contadas.
static const PdfObj *recorrer_paginas(PdfDoc *d, int objetivo, int *total) {
    if (total) *total = 0;
    if (!d || !d->raiz) return NULL;
    Recorrido r = {0};
    const PdfObj *encontrada = NULL;
    int cuenta = 0;
    if (!recorrido_empujar(&r, d->raiz)) return NULL;
    while (r.n > 0) {
        const PdfObj *nodo = r.pila[--r.n];
        if (!nodo || pdf_tipo(nodo) != PDF_DIC) continue;  // hueco roto o null
        int nuevo = conjunto_insertar(&r.vistos, nodo);
        if (nuevo < 0) break;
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
            if (!bien) break;
        } else {
            cuenta++;
            if (objetivo > 0 && cuenta == objetivo) {
                encontrada = nodo;
                break;
            }
            if (cuenta == INT_MAX) break;
        }
    }
    if (total) *total = cuenta;
    recorrido_liberar(&r);
    return encontrada;
}

int pdf_paginas(const PdfDoc *d) {
    int total = 0;
    recorrer_paginas((PdfDoc *)d, 0, &total);
    return total;
}

// ------------------------------------------------------------------ herencia de página

typedef struct {
    const PdfObj *media, *crop, *recursos;
    int rotacion, hay_rotacion;
    double userunit;
    int hay_userunit;
} Heredado;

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

// Recorre /Parent hacia arriba y se queda con la primera aparición de cada
// atributo heredable: la más cercana manda.
static void heredar(const PdfObj *pagina, Heredado *h) {
    memset(h, 0, sizeof *h);
    const PdfObj *nodo = pagina;
    for (size_t paso = 0; nodo && paso < PDF_ANCESTROS_MAX; paso++) {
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
        nodo = dict_get_util(nodo, "Parent");
    }
    if (!h->hay_userunit) h->userunit = 1;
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
    heredar(pagina, &h);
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

uint8_t *pdf_stream(const PdfObj *o, size_t *n) {
    if (n) *n = 0;
    if (!o) return NULL;
    o = pdf_resolver(o->doc, o);
    if (!o || o->tipo != PDF_STREAM) return NULL;
    return decodificar_flujo(o->doc, o, n);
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
    const PdfObj *pages = pdf_dict_get(catalogo, "Pages");
    d->raiz = pages && pdf_tipo(pages) != PDF_NULL ? (PdfObj *)pages : NULL;
    *doc = d;
    return A_OK;
}
