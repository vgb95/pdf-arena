// Módulo JIT de Anacleto: compila funciones PostScript tipo 4 (calculadoras de pila)
// a código máquina ARM64 (macOS) y x86-64 (Linux), con intérprete de respaldo.
//
// Ataca el oráculo, que evalúa una función tipo 4 de 410.000 operadores por píxel, y
// los sombreados del fractal, que también usan funciones tipo 4. El flujo se analiza
// una sola vez, en streaming; los tramos de operadores idénticos repetidos (el oráculo
// repite 10.000 veces el mismo paso) se compilan como un bucle nativo en vez de
// desenrollarse. La pila de valores vive en memoria y los dos valores de arriba en
// registros; las operaciones sencillas se emiten como instrucciones nativas y las
// transcendentales llaman a los ayudantes de este fichero, que son a la vez la
// definición del intérprete de respaldo para que los dos caminos coincidan.
//
// Nunca se reasocia ni se contrae a FMA: cada operador del flujo es una operación IEEE
// de doble precisión, en el mismo orden que en el intérprete. La detección de bucles es
// solo una optimización: si no encuentra nada, el código se desenrolla y sigue siendo
// correcto. Hay presupuestos de nodos, de pila y de tamaño de código; al agotarlos,
// jit_compilar() devuelve NULL y el llamador usa el intérprete.

#include "jit.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__aarch64__) || defined(__x86_64__)
#include <sys/mman.h>
#endif
#if defined(__APPLE__)
#include <libkern/OSCacheControl.h>
#include <pthread.h>
#endif

// ------------------------------------------------------------------ arquitectura

#if defined(__aarch64__)
#define JIT_ARM64 1
#elif defined(__x86_64__)
#define JIT_X86_64 1
#endif

#if defined(JIT_ARM64) || defined(JIT_X86_64)
#define JIT_NATIVO 1
#endif

// El intérprete hace falta con backend (para verificar) o para las pruebas.
#if defined(JIT_NATIVO) || defined(ANACLETO_PRUEBAS)
#define JIT_INTERPRETE 1
#endif

// ------------------------------------------------------------------ límites

#define JIT_PILA_MAX 256          // valores en la pila (la especificación exige 100)
#define JIT_CONTADORES 8          // contadores de bucle anidados como máximo
#define JIT_MAX_ITEMS 4000000     // nodos del árbol (el oráculo ronda el millón)
#define JIT_MAX_ANIDAMIENTO 64    // llaves anidadas
#define JIT_MAX_CODIGO (64u << 20)  // bytes de código generado

#if defined(JIT_NATIVO)
// ------------------------------------------------------------------ emisión

typedef struct {
    size_t pos;  // posición del campo que hay que parchear
    int tipo;
    int etiqueta;
} Parche;

typedef struct {
    uint8_t *datos;
    size_t n, cap;
    int error;
    int *pos_etiqueta;  // por etiqueta; -1 si aún no se ha colocado
    int netiquetas, capetiquetas;
    Parche *parches;
    int nparches, capparches;
} Codigo;

static void codigo_reservar(Codigo *c, size_t extra) {
    if (c->error) return;
    if (c->n + extra > JIT_MAX_CODIGO) {
        c->error = 1;
        return;
    }
    if (c->n + extra <= c->cap) return;
    size_t nuevo = c->cap ? c->cap : 4096;
    while (nuevo < c->n + extra) nuevo *= 2;
    uint8_t *p = a_realloc(c->datos, nuevo);
    if (!p) {
        c->error = 1;
        return;
    }
    c->datos = p;
    c->cap = nuevo;
}

static void codigo8(Codigo *c, uint8_t v) {
    if (c->error) return;
    codigo_reservar(c, 1);
    if (c->error) return;
    c->datos[c->n++] = v;
}

static void codigo32(Codigo *c, uint32_t v) {
    for (int i = 0; i < 4; i++) codigo8(c, (uint8_t)(v >> (8 * i)));
}

static void codigo64(Codigo *c, uint64_t v) {
    for (int i = 0; i < 8; i++) codigo8(c, (uint8_t)(v >> (8 * i)));
}

static void codigo_leer32(Codigo *c, size_t pos, uint32_t *v) {
    *v = (uint32_t)c->datos[pos] | ((uint32_t)c->datos[pos + 1] << 8) |
         ((uint32_t)c->datos[pos + 2] << 16) | ((uint32_t)c->datos[pos + 3] << 24);
}

static void codigo_escribir32(Codigo *c, size_t pos, uint32_t v) {
    for (int i = 0; i < 4; i++) c->datos[pos + i] = (uint8_t)(v >> (8 * i));
}

static int etiqueta_nueva(Codigo *c) {
    if (c->netiquetas == c->capetiquetas) {
        int nuevo = c->capetiquetas ? c->capetiquetas * 2 : 16;
        int *p = a_realloc(c->pos_etiqueta, (size_t)nuevo * sizeof *p);
        if (!p) {
            c->error = 1;
            return 0;
        }
        c->pos_etiqueta = p;
        c->capetiquetas = nuevo;
    }
    c->pos_etiqueta[c->netiquetas] = -1;
    return c->netiquetas++;
}

static void etiqueta_marca(Codigo *c, int id) {
    if (id >= 0 && id < c->netiquetas) c->pos_etiqueta[id] = (int)c->n;
}

static void parche_anota(Codigo *c, size_t pos, int tipo, int etiqueta) {
    if (c->nparches == c->capparches) {
        int nuevo = c->capparches ? c->capparches * 2 : 32;
        Parche *p = a_realloc(c->parches, (size_t)nuevo * sizeof *p);
        if (!p) {
            c->error = 1;
            return;
        }
        c->parches = p;
        c->capparches = nuevo;
    }
    c->parches[c->nparches++] = (Parche){pos, tipo, etiqueta};
}

// Tipos de parche de cada backend.
enum { PARCHE_ARM_B = 1, PARCHE_ARM_COND, PARCHE_ARM_CBNZ, PARCHE_X64_REL32 };

static void ar_parchear(Codigo *c, size_t pos, int tipo, int64_t desp);

static void parches_resolver(Codigo *c) {
    for (int i = 0; i < c->nparches; i++) {
        Parche *p = &c->parches[i];
        int objetivo = (p->etiqueta >= 0 && p->etiqueta < c->netiquetas) ? c->pos_etiqueta[p->etiqueta] : -1;
        if (objetivo < 0) {
            c->error = 1;
            continue;
        }
        ar_parchear(c, p->pos, p->tipo, (int64_t)objetivo - (int64_t)p->pos);
    }
}

static void codigo_libre(Codigo *c) {
    free(c->datos);
    free(c->pos_etiqueta);
    free(c->parches);
    memset(c, 0, sizeof *c);
}
#endif  // JIT_NATIVO

// ------------------------------------------------------------------ árbol

typedef struct Item Item;
typedef struct Bloque Bloque;

struct Item {
    uint8_t tipo;
    uint8_t op;
    uint8_t relleno[2];
    int repeticiones;  // solo en IT_BUCLE
    double num;        // solo en IT_NUM
    Bloque *a, *b;     // ramas de if/ifelse o cuerpo del bucle
};

struct Bloque {
    Item *items;
    int n, cap;
};

enum { IT_NUM = 1, IT_OP, IT_IF, IT_IFELSE, IT_BUCLE, IT_PROC };

// Operadores. Los estructurales (if/ifelse) no son IT_OP.
enum {
    OP_ADD = 1, OP_SUB, OP_MUL, OP_DIV, OP_IDIV, OP_MOD, OP_NEG, OP_ABS,
    OP_CEILING, OP_FLOOR, OP_ROUND, OP_TRUNCATE, OP_SQRT, OP_SIN, OP_COS,
    OP_ATAN, OP_EXP, OP_LN, OP_LOG, OP_CVI, OP_CVR,
    OP_AND, OP_OR, OP_XOR, OP_NOT, OP_BITSHIFT,
    OP_EQ, OP_NE, OP_GT, OP_GE, OP_LT, OP_LE,
    OP_TRUE, OP_FALSE,
    OP_DUP, OP_EXCH, OP_POP, OP_COPY, OP_INDEX, OP_ROLL
};

static void bloque_libre(Bloque *b) {
    if (!b) return;
    for (int i = 0; i < b->n; i++) {
        bloque_libre(b->items[i].a);
        bloque_libre(b->items[i].b);
    }
    free(b->items);
    free(b);
}

static Bloque *bloque_nuevo(void) {
    return a_calloc(1, sizeof(Bloque));
}

// Añade un elemento sin presupuesto de nodos (para reescribir bloques ya analizados).
static int bloque_anade_simple(Bloque *b, Item it) {
    if (b->n == b->cap) {
        int nuevo = b->cap ? b->cap * 2 : 8;
        Item *p = a_realloc(b->items, (size_t)nuevo * sizeof *p);
        if (!p) return -1;
        b->items = p;
        b->cap = nuevo;
    }
    b->items[b->n++] = it;
    return 0;
}

// ------------------------------------------------------------------ analizador sintáctico

typedef struct {
    const uint8_t *datos;
    size_t n, pos;
    int error;
    size_t items;
    int en_llave;  // el último token leído fue un cierre
} Analizador;

enum { TK_FIN, TK_ABRE, TK_CIERRA, TK_NUM, TK_NOMBRE, TK_ERROR };

typedef struct {
    int tipo;
    double num;
    char nombre[24];
} Token;

static int es_espacio(uint8_t c) {
    return c == 0 || c == 9 || c == 10 || c == 12 || c == 13 || c == 32;
}

static int es_separador(uint8_t c) {
    return es_espacio(c) || c == '{' || c == '}' || c == '(' || c == ')' || c == '<' ||
           c == '>' || c == '[' || c == ']' || c == '/' || c == '%';
}

static int es_car_numero(uint8_t c) {
    return (c >= '0' && c <= '9') || c == '.' || c == '+' || c == '-' || c == 'e' || c == 'E';
}

static Token leer_token(Analizador *a) {
    Token t;
    memset(&t, 0, sizeof t);
    t.tipo = TK_FIN;
    for (;;) {
        while (a->pos < a->n && es_espacio(a->datos[a->pos])) a->pos++;
        if (a->pos >= a->n) return t;
        if (a->datos[a->pos] != '%') break;
        while (a->pos < a->n && a->datos[a->pos] != '\n' && a->datos[a->pos] != '\r') a->pos++;
    }
    uint8_t ch = a->datos[a->pos];
    if (ch == '{') {
        a->pos++;
        t.tipo = TK_ABRE;
        return t;
    }
    if (ch == '}') {
        a->pos++;
        t.tipo = TK_CIERRA;
        return t;
    }
    size_t ini = a->pos;
    if ((ch >= '0' && ch <= '9') || ch == '.' || ch == '+' || ch == '-') {
        while (a->pos < a->n && es_car_numero(a->datos[a->pos])) a->pos++;
        size_t len = a->pos - ini;
        char tmp[64];
        if (len == 0 || len >= sizeof tmp) {
            t.tipo = TK_ERROR;
            return t;
        }
        memcpy(tmp, a->datos + ini, len);
        tmp[len] = 0;
        char *fin = NULL;
        double v = strtod(tmp, &fin);
        if (!fin || *fin != 0) {
            t.tipo = TK_ERROR;
            return t;
        }
        t.tipo = TK_NUM;
        t.num = v;
        return t;
    }
    while (a->pos < a->n && !es_separador(a->datos[a->pos])) a->pos++;
    size_t len = a->pos - ini;
    if (len == 0 || len >= sizeof t.nombre) {
        t.tipo = TK_ERROR;
        return t;
    }
    memcpy(t.nombre, a->datos + ini, len);
    t.nombre[len] = 0;
    t.tipo = TK_NOMBRE;
    return t;
}

typedef struct {
    const char *nombre;
    uint8_t op;
} OpNombre;

static const OpNombre TABLA_OPS[] = {
    {"abs", OP_ABS},       {"add", OP_ADD},         {"and", OP_AND},
    {"atan", OP_ATAN},     {"bitshift", OP_BITSHIFT}, {"ceiling", OP_CEILING},
    {"copy", OP_COPY},     {"cos", OP_COS},         {"cvi", OP_CVI},
    {"cvr", OP_CVR},       {"div", OP_DIV},         {"dup", OP_DUP},
    {"eq", OP_EQ},         {"exch", OP_EXCH},       {"exp", OP_EXP},
    {"floor", OP_FLOOR},   {"ge", OP_GE},           {"gt", OP_GT},
    {"idiv", OP_IDIV},     {"index", OP_INDEX},     {"le", OP_LE},
    {"ln", OP_LN},         {"log", OP_LOG},         {"lt", OP_LT},
    {"mod", OP_MOD},       {"mul", OP_MUL},         {"ne", OP_NE},
    {"neg", OP_NEG},       {"not", OP_NOT},         {"or", OP_OR},
    {"pop", OP_POP},       {"roll", OP_ROLL},       {"round", OP_ROUND},
    {"sin", OP_SIN},       {"sqrt", OP_SQRT},       {"sub", OP_SUB},
    {"truncate", OP_TRUNCATE}, {"xor", OP_XOR},
};

static int op_por_nombre(const char *nombre) {
    for (size_t i = 0; i < sizeof TABLA_OPS / sizeof TABLA_OPS[0]; i++)
        if (!strcmp(nombre, TABLA_OPS[i].nombre)) return TABLA_OPS[i].op;
    return -1;
}

static int bloque_anade(Analizador *a, Bloque *b, Item it) {
    if (a->items >= JIT_MAX_ITEMS) {
        a->error = 1;
        return -1;
    }
    a->items++;
    if (b->n == b->cap) {
        int nuevo = b->cap ? b->cap * 2 : 8;
        Item *p = a_realloc(b->items, (size_t)nuevo * sizeof *p);
        if (!p) {
            a->error = 1;
            return -1;
        }
        b->items = p;
        b->cap = nuevo;
    }
    b->items[b->n++] = it;
    return 0;
}

static Bloque *analizar_bloque(Analizador *a, int nivel) {
    if (nivel > JIT_MAX_ANIDAMIENTO) {
        a->error = 1;
        return NULL;
    }
    Bloque *b = bloque_nuevo();
    if (!b) {
        a->error = 1;
        return NULL;
    }
    for (;;) {
        Token t = leer_token(a);
        if (t.tipo == TK_FIN) break;
        if (t.tipo == TK_CIERRA) {
            a->en_llave = 1;
            break;
        }
        if (t.tipo == TK_ERROR) {
            a->error = 1;
            break;
        }
        if (t.tipo == TK_ABRE) {
            Bloque *hijo = analizar_bloque(a, nivel + 1);
            if (!hijo || !a->en_llave) {
                a->error = 1;
                bloque_libre(hijo);
                break;
            }
            a->en_llave = 0;
            Item it;
            memset(&it, 0, sizeof it);
            it.tipo = IT_PROC;
            it.a = hijo;
            if (bloque_anade(a, b, it)) {
                bloque_libre(hijo);
                break;
            }
            continue;
        }
        if (t.tipo == TK_NUM) {
            Item it;
            memset(&it, 0, sizeof it);
            it.tipo = IT_NUM;
            it.num = t.num;
            if (bloque_anade(a, b, it)) break;
            continue;
        }
        // Nombre: true/false, if/ifelse o un operador de la tabla.
        if (!strcmp(t.nombre, "true") || !strcmp(t.nombre, "false")) {
            Item it;
            memset(&it, 0, sizeof it);
            it.tipo = IT_OP;
            it.op = t.nombre[0] == 't' ? OP_TRUE : OP_FALSE;
            if (bloque_anade(a, b, it)) break;
            continue;
        }
        if (!strcmp(t.nombre, "if") || !strcmp(t.nombre, "ifelse")) {
            int necesario = t.nombre[2] == 0 ? 1 : 2;
            if (b->n < necesario) {
                a->error = 1;
                break;
            }
            Item *ult = &b->items[b->n - necesario];
            if (ult[0].tipo != IT_PROC || (necesario == 2 && ult[1].tipo != IT_PROC)) {
                a->error = 1;
                break;
            }
            Item it;
            memset(&it, 0, sizeof it);
            it.tipo = necesario == 1 ? IT_IF : IT_IFELSE;
            it.a = ult[0].a;
            it.b = necesario == 2 ? ult[1].a : NULL;
            b->n -= necesario;
            if (bloque_anade(a, b, it)) {
                bloque_libre(it.a);
                bloque_libre(it.b);
                break;
            }
            continue;
        }
        int op = op_por_nombre(t.nombre);
        if (op < 0) {
            a->error = 1;
            break;
        }
        Item it;
        memset(&it, 0, sizeof it);
        it.tipo = IT_OP;
        it.op = (uint8_t)op;
        if (bloque_anade(a, b, it)) break;
    }
    if (a->error) {
        bloque_libre(b);
        return NULL;
    }
    for (int i = 0; i < b->n; i++) {
        if (b->items[i].tipo == IT_PROC) {  // una llave suelta no es nada
            bloque_libre(b);
            return NULL;
        }
    }
    return b;
}

static Bloque *analizar(const uint8_t *codigo, size_t n) {
    if (!codigo || n == 0) return NULL;
    Analizador a;
    memset(&a, 0, sizeof a);
    a.datos = codigo;
    a.n = n;
    while (a.pos < a.n && es_espacio(a.datos[a.pos])) a.pos++;
    int con_llaves = a.pos < a.n && a.datos[a.pos] == '{';
    if (con_llaves) a.pos++;
    Bloque *raiz = analizar_bloque(&a, 0);
    if (!raiz) return NULL;
    if (con_llaves) {
        if (!a.en_llave) {
            bloque_libre(raiz);
            return NULL;
        }
        a.en_llave = 0;
    } else if (a.en_llave) {  // un cierre sin apertura
        bloque_libre(raiz);
        return NULL;
    }
    while (a.pos < a.n && es_espacio(a.datos[a.pos])) a.pos++;
    if (a.pos != a.n) {
        bloque_libre(raiz);
        return NULL;
    }
    return raiz;
}

// ------------------------------------------------------------------ detección de bucles
//
// El oráculo repite el mismo paso 10.000 veces y se desenrollaría en megabytes de
// código. Se buscan tramos de operadores idénticos repetidos y se sustituyen por un
// IT_BUCLE. Es una optimización pura: la igualdad es estructural y exacta, y si no se
// detecta nada el flujo se compila tal cual (desenrollado).

#define JIT_MAX_PERIODO 64
#define JIT_MIN_REPETICIONES 4
#define JIT_PRESUPUESTO_BUCLE 4000000

static int item_igual(const Item *a, const Item *b);

static int bloque_igual(const Bloque *a, const Bloque *b) {
    if (!a || !b) return a == b;
    if (a->n != b->n) return 0;
    for (int i = 0; i < a->n; i++)
        if (!item_igual(&a->items[i], &b->items[i])) return 0;
    return 1;
}

static int item_igual(const Item *a, const Item *b) {
    if (a->tipo != b->tipo) return 0;
    switch (a->tipo) {
    case IT_NUM:
        return memcmp(&a->num, &b->num, sizeof(double)) == 0;
    case IT_OP:
        return a->op == b->op;
    case IT_IF:
        return bloque_igual(a->a, b->a);
    case IT_IFELSE:
        return bloque_igual(a->a, b->a) && bloque_igual(a->b, b->b);
    case IT_BUCLE:
        return a->repeticiones == b->repeticiones && bloque_igual(a->a, b->a);
    default:
        return 0;
    }
}

static int tramo_igual(const Item *a, const Item *b, int n) {
    for (int i = 0; i < n; i++)
        if (!item_igual(&a[i], &b[i])) return 0;
    return 1;
}

static void buscar_repeticion(Item *it, int n, int *mejor_l, int *mejor_k, size_t *presupuesto) {
    for (int l = 1; l <= JIT_MAX_PERIODO && l * JIT_MIN_REPETICIONES <= n; l++) {
        if (!item_igual(&it[0], &it[l])) continue;
        int k = 1;
        while ((k + 1) * l <= n && tramo_igual(it, it + k * l, l)) {
            k++;
            *presupuesto = *presupuesto > (size_t)l ? *presupuesto - (size_t)l : 0;
            if (*presupuesto == 0) break;
        }
        if (k >= JIT_MIN_REPETICIONES && (int64_t)k * l > (int64_t)(*mejor_k) * (*mejor_l)) {
            *mejor_l = l;
            *mejor_k = k;
        }
    }
}

static void detectar_bucles(Bloque *b) {
    int lee = 0, escribe = 0;
    size_t presupuesto = JIT_PRESUPUESTO_BUCLE;
    while (lee < b->n) {
        int mejor_l = 0, mejor_k = 0;
        if (presupuesto > 0 && (int64_t)lee + JIT_MIN_REPETICIONES <= b->n)
            buscar_repeticion(b->items + lee, (int)(b->n - lee), &mejor_l, &mejor_k, &presupuesto);
        if (mejor_k >= JIT_MIN_REPETICIONES) {
            Bloque *cuerpo = bloque_nuevo();
            if (cuerpo) {
                for (int i = 0; i < mejor_l; i++) {
                    if (bloque_anade_simple(cuerpo, b->items[lee + i])) {
                        bloque_libre(cuerpo);
                        cuerpo = NULL;
                        break;
                    }
                }
            }
            if (!cuerpo) {
                b->items[escribe++] = b->items[lee++];
                continue;
            }
            detectar_bucles(cuerpo);
            Item it;
            memset(&it, 0, sizeof it);
            it.tipo = IT_BUCLE;
            it.a = cuerpo;
            it.repeticiones = mejor_k;
            b->items[escribe++] = it;
            lee += mejor_l * mejor_k;
        } else {
            Item it = b->items[lee++];
            if (it.tipo == IT_IF) detectar_bucles(it.a);
            else if (it.tipo == IT_IFELSE) {
                detectar_bucles(it.a);
                detectar_bucles(it.b);
            }
            b->items[escribe++] = it;
        }
    }
    b->n = escribe;
}

// ------------------------------------------------------------------ sombra de pila
//
// Pila simbólica: profundidad relativa a la entrada y qué valores de arriba son
// constantes conocidas. Exige que copy/index/roll lleven operandos constantes
// enteros, que las dos ramas de if/ifelse dejen las mismas ranuras y valores, y
// lleva el presupuesto de pila. Si algo no encaja, jit_compilar() devuelve NULL y el
// llamador usa el intérprete.

#define JIT_SOMBRA_MAX 64

typedef struct {
    int d;             // profundidad relativa respecto de la entrada
    int maximo, minimo;
    int conocida[JIT_SOMBRA_MAX];
    double valor[JIT_SOMBRA_MAX];
} Sombra;

static int sombra_slot(int r) { return ((r % JIT_SOMBRA_MAX) + JIT_SOMBRA_MAX) % JIT_SOMBRA_MAX; }

static void sombra_poner(Sombra *s, int r, int conocida, double valor) {
    if (r < 0) return;
    int k = sombra_slot(r);
    s->conocida[k] = conocida;
    s->valor[k] = valor;
}

static int sombra_leer(const Sombra *s, int r, double *valor) {
    if (r < 0 || r >= s->d || r < s->d - JIT_SOMBRA_MAX) return 0;
    int k = sombra_slot(r);
    if (!s->conocida[k]) return 0;
    if (valor) *valor = s->valor[k];
    return 1;
}

static void sombra_empujar(Sombra *s, int conocida, double valor) {
    if (s->d >= 0) sombra_poner(s, s->d, conocida, valor);
    s->d++;
    if (s->d > s->maximo) s->maximo = s->d;
}

static void sombra_sacar(Sombra *s) {
    s->d--;
    if (s->d < s->minimo) s->minimo = s->d;
}

static int sombra_igual(const Sombra *a, const Sombra *b) {
    if (a->d != b->d) return 0;
    int desde = a->d - JIT_SOMBRA_MAX;
    if (desde < 0) desde = 0;
    for (int r = desde; r < a->d; r++) {
        double va = 0, vb = 0;
        int ka = sombra_leer(a, r, &va);
        int kb = sombra_leer(b, r, &vb);
        if (ka != kb) return 0;
        if (ka && memcmp(&va, &vb, sizeof va) != 0) return 0;
    }
    return 1;
}

static int sombra_entero(const Sombra *s, int r, int64_t *v) {
    double x;
    if (!sombra_leer(s, r, &x)) return 0;
    if (!(x >= (double)INT64_MIN && x <= (double)INT64_MAX)) return 0;
    if (x != floor(x)) return 0;
    *v = (int64_t)x;
    return 1;
}

static void sombra_copy(Sombra *s, int64_t n) {
    if (n <= 0) return;
    if (n > JIT_SOMBRA_MAX / 2) {
        for (int64_t i = 0; i < n && i < JIT_SOMBRA_MAX; i++) sombra_empujar(s, 0, 0);
        return;
    }
    int kk[JIT_SOMBRA_MAX];
    double vv[JIT_SOMBRA_MAX];
    for (int i = 0; i < (int)n; i++) kk[i] = sombra_leer(s, s->d - (int)n + i, &vv[i]);
    for (int i = 0; i < (int)n; i++) sombra_empujar(s, kk[i], vv[i]);
}

static void sombra_roll(Sombra *s, int64_t n, int64_t j) {
    if (n <= 0) return;
    j %= n;
    if (j < 0) j += n;
    if (j == 0) return;
    int desde = (int)(s->d - n);
    if (desde < 0) desde = 0;
    if (desde < s->d - JIT_SOMBRA_MAX) desde = s->d - JIT_SOMBRA_MAX;
    int cuantos = s->d - desde;
    if (cuantos <= 0) return;
    int kk[JIT_SOMBRA_MAX];
    double vv[JIT_SOMBRA_MAX];
    for (int i = 0; i < cuantos; i++) kk[i] = sombra_leer(s, desde + i, &vv[i]);
    for (int r = desde; r < s->d; r++) sombra_poner(s, r, 0, 0);
    for (int i = 0; i < cuantos; i++) {
        int64_t destino = (int64_t)s->d - n + (int64_t)(((i + j) % n + n) % n);
        if (destino >= desde) sombra_poner(s, (int)destino, kk[i], vv[i]);
    }
}

static int sombra_bloque(const Bloque *b, Sombra *s);

static int sombra_op(const Item *it, Sombra *s) {
    switch (it->op) {
    // Binarias: se sacan dos y el resultado no se conoce.
    case OP_ADD: case OP_SUB: case OP_MUL: case OP_DIV: case OP_IDIV: case OP_MOD:
    case OP_AND: case OP_OR: case OP_XOR: case OP_BITSHIFT: case OP_ATAN: case OP_EXP:
    case OP_EQ: case OP_NE: case OP_GT: case OP_GE: case OP_LT: case OP_LE:
        sombra_sacar(s);
        sombra_sacar(s);
        sombra_empujar(s, 0, 0);
        return 1;
    // Unarias: el resultado no se conoce.
    case OP_NEG: case OP_ABS: case OP_SQRT: case OP_SIN: case OP_COS: case OP_LN:
    case OP_LOG: case OP_CEILING: case OP_FLOOR: case OP_ROUND: case OP_TRUNCATE:
    case OP_CVI: case OP_CVR: case OP_NOT:
        sombra_sacar(s);
        sombra_empujar(s, 0, 0);
        return 1;
    case OP_TRUE:
        sombra_empujar(s, 1, 1.0);
        return 1;
    case OP_FALSE:
        sombra_empujar(s, 1, 0.0);
        return 1;
    case OP_DUP: {
        double v;
        int k = sombra_leer(s, s->d - 1, &v);
        sombra_empujar(s, k, v);
        return 1;
    }
    case OP_EXCH: {
        double va = 0, vb = 0;
        int ka = sombra_leer(s, s->d - 1, &va);
        int kb = sombra_leer(s, s->d - 2, &vb);
        sombra_poner(s, s->d - 1, kb, vb);
        sombra_poner(s, s->d - 2, ka, va);
        return 1;
    }
    case OP_POP:
        sombra_sacar(s);
        return 1;
    case OP_COPY: {
        int64_t n;
        if (!sombra_entero(s, s->d - 1, &n) || n < 0 || n > JIT_PILA_MAX) return 0;
        sombra_sacar(s);
        sombra_copy(s, n);
        return 1;
    }
    case OP_INDEX: {
        int64_t n;
        if (!sombra_entero(s, s->d - 1, &n) || n < 0 || n > JIT_PILA_MAX) return 0;
        sombra_sacar(s);
        double v;
        int k = sombra_leer(s, s->d - 1 - (int)n, &v);
        sombra_empujar(s, k, v);
        return 1;
    }
    case OP_ROLL: {
        int64_t n, j;
        if (!sombra_entero(s, s->d - 1, &n) || n < 0 || n > JIT_PILA_MAX) return 0;
        if (!sombra_entero(s, s->d - 2, &j)) return 0;
        sombra_sacar(s);
        sombra_sacar(s);
        sombra_roll(s, n, j);
        return 1;
    }
    default:
        return 0;
    }
}

static int sombra_bloque(const Bloque *b, Sombra *s) {
    for (int i = 0; i < b->n; i++) {
        const Item *it = &b->items[i];
        switch (it->tipo) {
        case IT_NUM:
            sombra_empujar(s, 1, it->num);
            break;
        case IT_OP:
            if (!sombra_op(it, s)) return 0;
            break;
        case IT_IF: {
            sombra_sacar(s);  // la condición
            Sombra rama = *s;
            if (!sombra_bloque(it->a, &rama)) return 0;
            if (!sombra_igual(&rama, s)) return 0;
            break;
        }
        case IT_IFELSE: {
            sombra_sacar(s);
            Sombra si = *s, no = *s;
            if (!sombra_bloque(it->a, &si)) return 0;
            if (!sombra_bloque(it->b, &no)) return 0;
            if (!sombra_igual(&si, &no)) return 0;
            *s = si;
            break;
        }
        case IT_BUCLE: {
            Sombra antes = *s;
            if (!sombra_bloque(it->a, s)) return 0;
            if (!sombra_igual(s, &antes)) {
                int64_t k = it->repeticiones;
                int paso = s->d - antes.d;
                int64_t pico = (int64_t)s->maximo + (paso > 0 ? (k - 1) * paso : 0);
                int64_t valle = (int64_t)s->minimo + (paso < 0 ? (k - 1) * paso : 0);
                if (pico > JIT_PILA_MAX || valle < -JIT_PILA_MAX) return 0;
                if (pico > INT32_MAX || valle < INT32_MIN) return 0;
                s->maximo = (int)pico;
                s->minimo = (int)valle;
                s->d = antes.d + (int)(k * paso);
                for (int r = s->d - JIT_SOMBRA_MAX; r < s->d; r++)
                    if (r >= 0) sombra_poner(s, r, 0, 0);
            }
            break;
        }
        default:
            return 0;
        }
        if (s->maximo > JIT_PILA_MAX || s->minimo < -JIT_PILA_MAX) return 0;
    }
    return 1;
}

// ------------------------------------------------------------------ ayudantes
//
// Los usan el intérprete y el código generado, así los dos caminos coinciden.

#ifdef JIT_INTERPRETE

#define JIT_PI 3.14159265358979323846

// Convierte a entero solo si el valor es un número finito que cabe en int64.
static int valor_entero(double v, int64_t *r) {
    if (!(v >= -9.0e18 && v <= 9.0e18)) return 0;  // también descarta NaN
    *r = (int64_t)v;
    return 1;
}

static double ay_idiv(double a, double b) {
    int64_t x, y;
    if (!valor_entero(a, &x) || !valor_entero(b, &y) || y == 0) return 0.0;
    if (x == INT64_MIN && y == -1) return (double)x;
    return (double)(x / y);
}

static double ay_mod(double a, double b) {
    int64_t x, y;
    if (!valor_entero(a, &x) || !valor_entero(b, &y) || y == 0) return 0.0;
    if (x == INT64_MIN && y == -1) return 0.0;
    return (double)(x % y);
}

static double ay_bitshift(double a, double b) {
    int64_t x, s;
    if (!valor_entero(a, &x) || !valor_entero(b, &s)) return 0.0;
    if (s > 63) s = 63;
    if (s < -63) s = -63;
    if (s >= 0) return (double)(int64_t)((uint64_t)x << s);
    return (double)(x >> -s);
}

static double ay_and(double a, double b) {
    int64_t x, y;
    if (!valor_entero(a, &x) || !valor_entero(b, &y)) return 0.0;
    return (double)(x & y);
}

static double ay_or(double a, double b) {
    int64_t x, y;
    if (!valor_entero(a, &x) || !valor_entero(b, &y)) return 0.0;
    return (double)(x | y);
}

static double ay_xor(double a, double b) {
    int64_t x, y;
    if (!valor_entero(a, &x) || !valor_entero(b, &y)) return 0.0;
    return (double)(x ^ y);
}

// not sobre booleanos (0/1) es lógico; sobre otros enteros, complemento a nivel de bits.
static double ay_not(double a) {
    int64_t x;
    if (a == 0.0 || a == 1.0) return 1.0 - a;
    if (!valor_entero(a, &x)) return 0.0;
    return (double)(~x);
}

static double ay_seno(double a) { return sin(a * (JIT_PI / 180.0)); }
static double ay_coseno(double a) { return cos(a * (JIT_PI / 180.0)); }
static double ay_atan(double a, double b) { return atan2(a, b) * (180.0 / JIT_PI); }
static double ay_exp(double a, double b) { return pow(a, b); }
static double ay_ln(double a) { return log(a); }
static double ay_log(double a) { return log10(a); }
static double ay_techo(double a) { return ceil(a); }
static double ay_suelo(double a) { return floor(a); }
static double ay_redondeo(double a) { return round(a); }
static double ay_truncar(double a) { return trunc(a); }

// copy/index/roll trabajan sobre la pila en memoria y devuelven la nueva
// profundidad, o -1 si el operando no es válido.
static int64_t ay_copy(double *pila, int64_t m) {
    if (m < 1) return -1;
    int64_t n;
    if (!valor_entero(pila[m - 1], &n) || n < 0 || n > m - 1 || m - 1 + n > JIT_PILA_MAX) return -1;
    for (int64_t i = 0; i < n; i++) pila[m - 1 + i] = pila[m - 1 - n + i];
    return m - 1 + n;
}

static int64_t ay_index(double *pila, int64_t m) {
    if (m < 1) return -1;
    int64_t n;
    if (!valor_entero(pila[m - 1], &n) || n < 0 || n > m - 2) return -1;
    pila[m - 1] = pila[m - 2 - n];
    return m;
}

static void invertir(double *p, int64_t n) {
    for (int64_t i = 0, k = n - 1; i < k; i++, k--) {
        double t = p[i];
        p[i] = p[k];
        p[k] = t;
    }
}

static int64_t ay_roll(double *pila, int64_t m) {
    if (m < 2) return -1;
    int64_t n, j;
    if (!valor_entero(pila[m - 1], &n) || n < 0 || n > m - 2) return -1;
    if (!valor_entero(pila[m - 2], &j)) return -1;
    if (n > 0) {
        j %= n;
        if (j < 0) j += n;
        if (j != 0) {
            double *base = pila + m - 2 - n;
            invertir(base, n);
            invertir(base, j);
            invertir(base + j, n - j);
        }
    }
    return m - 2;
}

// ------------------------------------------------------------------ intérprete

static int verdadero(double v) { return v != 0.0 && v == v; }

static int ejecutar_bloque(const Bloque *b, double *pila, int *prof);

static int ejecutar_op(uint8_t op, double *pila, int *prof) {
    int p = *prof;
    switch (op) {
    case OP_ADD: if (p < 2) return -1; pila[p - 2] = pila[p - 2] + pila[p - 1]; p--; break;
    case OP_SUB: if (p < 2) return -1; pila[p - 2] = pila[p - 2] - pila[p - 1]; p--; break;
    case OP_MUL: if (p < 2) return -1; pila[p - 2] = pila[p - 2] * pila[p - 1]; p--; break;
    case OP_DIV: if (p < 2) return -1; pila[p - 2] = pila[p - 2] / pila[p - 1]; p--; break;
    case OP_IDIV: if (p < 2) return -1; pila[p - 2] = ay_idiv(pila[p - 2], pila[p - 1]); p--; break;
    case OP_MOD: if (p < 2) return -1; pila[p - 2] = ay_mod(pila[p - 2], pila[p - 1]); p--; break;
    case OP_NEG: if (p < 1) return -1; pila[p - 1] = -pila[p - 1]; break;
    case OP_ABS: if (p < 1) return -1; pila[p - 1] = fabs(pila[p - 1]); break;
    case OP_SQRT: if (p < 1) return -1; pila[p - 1] = sqrt(pila[p - 1]); break;
    case OP_CEILING: if (p < 1) return -1; pila[p - 1] = ay_techo(pila[p - 1]); break;
    case OP_FLOOR: if (p < 1) return -1; pila[p - 1] = ay_suelo(pila[p - 1]); break;
    case OP_ROUND: if (p < 1) return -1; pila[p - 1] = ay_redondeo(pila[p - 1]); break;
    case OP_TRUNCATE: if (p < 1) return -1; pila[p - 1] = ay_truncar(pila[p - 1]); break;
    case OP_SIN: if (p < 1) return -1; pila[p - 1] = ay_seno(pila[p - 1]); break;
    case OP_COS: if (p < 1) return -1; pila[p - 1] = ay_coseno(pila[p - 1]); break;
    case OP_LN: if (p < 1) return -1; pila[p - 1] = ay_ln(pila[p - 1]); break;
    case OP_LOG: if (p < 1) return -1; pila[p - 1] = ay_log(pila[p - 1]); break;
    case OP_CVI: if (p < 1) return -1; pila[p - 1] = ay_truncar(pila[p - 1]); break;
    case OP_CVR: if (p < 1) return -1; break;  // todo es doble: no hay nada que hacer
    case OP_ATAN: if (p < 2) return -1; pila[p - 2] = ay_atan(pila[p - 2], pila[p - 1]); p--; break;
    case OP_EXP: if (p < 2) return -1; pila[p - 2] = ay_exp(pila[p - 2], pila[p - 1]); p--; break;
    case OP_AND: if (p < 2) return -1; pila[p - 2] = ay_and(pila[p - 2], pila[p - 1]); p--; break;
    case OP_OR: if (p < 2) return -1; pila[p - 2] = ay_or(pila[p - 2], pila[p - 1]); p--; break;
    case OP_XOR: if (p < 2) return -1; pila[p - 2] = ay_xor(pila[p - 2], pila[p - 1]); p--; break;
    case OP_BITSHIFT: if (p < 2) return -1; pila[p - 2] = ay_bitshift(pila[p - 2], pila[p - 1]); p--; break;
    case OP_NOT: if (p < 1) return -1; pila[p - 1] = ay_not(pila[p - 1]); break;
    case OP_EQ: if (p < 2) return -1; pila[p - 2] = pila[p - 2] == pila[p - 1] ? 1.0 : 0.0; p--; break;
    case OP_NE: if (p < 2) return -1; pila[p - 2] = pila[p - 2] != pila[p - 1] ? 1.0 : 0.0; p--; break;
    case OP_GT: if (p < 2) return -1; pila[p - 2] = pila[p - 2] > pila[p - 1] ? 1.0 : 0.0; p--; break;
    case OP_GE: if (p < 2) return -1; pila[p - 2] = pila[p - 2] >= pila[p - 1] ? 1.0 : 0.0; p--; break;
    case OP_LT: if (p < 2) return -1; pila[p - 2] = pila[p - 2] < pila[p - 1] ? 1.0 : 0.0; p--; break;
    case OP_LE: if (p < 2) return -1; pila[p - 2] = pila[p - 2] <= pila[p - 1] ? 1.0 : 0.0; p--; break;
    case OP_TRUE: if (p >= JIT_PILA_MAX) return -1; pila[p++] = 1.0; break;
    case OP_FALSE: if (p >= JIT_PILA_MAX) return -1; pila[p++] = 0.0; break;
    case OP_DUP: if (p < 1 || p >= JIT_PILA_MAX) return -1; pila[p] = pila[p - 1]; p++; break;
    case OP_EXCH: if (p < 2) return -1; { double t = pila[p - 1]; pila[p - 1] = pila[p - 2]; pila[p - 2] = t; } break;
    case OP_POP: if (p < 1) return -1; p--; break;
    case OP_COPY: { int64_t r = ay_copy(pila, p); if (r < 0) return -1; p = (int)r; } break;
    case OP_INDEX: { int64_t r = ay_index(pila, p); if (r < 0) return -1; p = (int)r; } break;
    case OP_ROLL: { int64_t r = ay_roll(pila, p); if (r < 0) return -1; p = (int)r; } break;
    default: return -1;
    }
    *prof = p;
    return 0;
}

static int ejecutar_bloque(const Bloque *b, double *pila, int *prof) {
    for (int i = 0; i < b->n; i++) {
        const Item *it = &b->items[i];
        switch (it->tipo) {
        case IT_NUM:
            if (*prof >= JIT_PILA_MAX) return -1;
            pila[(*prof)++] = it->num;
            break;
        case IT_OP:
            if (ejecutar_op(it->op, pila, prof)) return -1;
            break;
        case IT_IF: {
            if (*prof < 1) return -1;
            double v = pila[--(*prof)];
            if (verdadero(v) && ejecutar_bloque(it->a, pila, prof)) return -1;
            break;
        }
        case IT_IFELSE: {
            if (*prof < 1) return -1;
            double v = pila[--(*prof)];
            if (ejecutar_bloque(verdadero(v) ? it->a : it->b, pila, prof)) return -1;
            break;
        }
        case IT_BUCLE:
            for (int r = 0; r < it->repeticiones; r++)
                if (ejecutar_bloque(it->a, pila, prof)) return -1;
            break;
        default:
            return -1;
        }
    }
    return 0;
}

static int ejecutar_arbol(const Bloque *raiz, const double *entrada, int nin, double *salida, int nout) {
    double pila[JIT_PILA_MAX + JIT_CONTADORES];
    if (nin < 0 || nin > JIT_PILA_MAX || nout < 0) return -1;
    for (int i = 0; i < nin; i++) pila[i] = entrada ? entrada[i] : 0.0;
    int prof = nin;
    if (ejecutar_bloque(raiz, pila, &prof)) return -1;
    if (prof < nout) return -1;
    for (int i = 0; i < nout; i++) salida[i] = pila[prof - nout + i];
    return 0;
}

#ifdef ANACLETO_PRUEBAS
int jit_interpretar(const uint8_t *codigo, size_t n, const double *entrada, int nin,
                    double *salida, int nout) {
    Bloque *raiz = analizar(codigo, n);
    if (!raiz) return -1;
    int r = ejecutar_arbol(raiz, entrada, nin, salida, nout);
    bloque_libre(raiz);
    return r;
}
#endif

#endif  // JIT_INTERPRETE

// [[CONTINUAR]]
